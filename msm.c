/*
 * Copyright 2018 The Chromium OS Authors. All rights reserved.
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */

#ifdef DRV_MSM

#include <assert.h>
#include <dlfcn.h>
#include <drm_fourcc.h>
#include <errno.h>
#include <inttypes.h>
#include <msm_drm.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <xf86drm.h>

#include "drv_helpers.h"
#include "drv_priv.h"
#include "util.h"

/* Alignment values are based on SDM845 Gfx IP */
#define DEFAULT_ALIGNMENT 64
#define BUFFER_SIZE_ALIGN 4096
#define MAX_TEXTURE_2D_SIZE 16384

#define VENUS_STRIDE_ALIGN 128
#define VENUS_SCANLINE_ALIGN 16
#define NV12_LINEAR_PADDING (12 * 1024)
#define NV12_UBWC_PADDING(y_stride) (MAX(16 * 1024, y_stride * 48))
#define MACROTILE_WIDTH_ALIGN 64
#define MACROTILE_HEIGHT_ALIGN 16
#define PLANE_SIZE_ALIGN 4096

#define MSM_UBWC_TILING 1

static const uint32_t render_target_formats[] = { DRM_FORMAT_ABGR8888,	   DRM_FORMAT_ARGB8888,
						  DRM_FORMAT_RGB565,	   DRM_FORMAT_XBGR8888,
						  DRM_FORMAT_XRGB8888,	   DRM_FORMAT_ABGR2101010,
						  DRM_FORMAT_ABGR16161616F };

static const uint32_t texture_source_formats[] = { DRM_FORMAT_NV12, DRM_FORMAT_R8,
						   DRM_FORMAT_YVU420, DRM_FORMAT_YVU420_ANDROID,
						   DRM_FORMAT_P010 };

/*
 * Each macrotile consists of m x n (mostly 4 x 4) tiles.
 * Pixel data pitch/stride is aligned with macrotile width.
 * Pixel data height is aligned with macrotile height.
 * Entire pixel data buffer is aligned with 4k(bytes).
 */
static uint32_t get_ubwc_meta_size(uint32_t width, uint32_t height, uint32_t tile_width,
				   uint32_t tile_height)
{
	uint32_t macrotile_width, macrotile_height;

	macrotile_width = DIV_ROUND_UP(width, tile_width);
	macrotile_height = DIV_ROUND_UP(height, tile_height);

	// Align meta buffer width to 64 blocks
	macrotile_width = ALIGN(macrotile_width, MACROTILE_WIDTH_ALIGN);

	// Align meta buffer height to 16 blocks
	macrotile_height = ALIGN(macrotile_height, MACROTILE_HEIGHT_ALIGN);

	return ALIGN(macrotile_width * macrotile_height, PLANE_SIZE_ALIGN);
}

static unsigned get_pitch_alignment(struct bo *bo)
{
	switch (bo->meta.format) {
	case DRM_FORMAT_NV12:
	case DRM_FORMAT_NV21:
		return VENUS_STRIDE_ALIGN;
	case DRM_FORMAT_P010:
		return VENUS_STRIDE_ALIGN * 2;
	case DRM_FORMAT_YVU420:
	case DRM_FORMAT_YVU420_ANDROID:
		/* TODO other YUV formats? */
		/* Something (in the video stack?) assumes the U/V planes can use
		 * half the pitch as the Y plane.. to componsate, double the
		 * alignment:
		 */
		return 2 * DEFAULT_ALIGNMENT;
	default:
		return DEFAULT_ALIGNMENT;
	}
}

static uint32_t msm_get_max_texture_2d_size(struct driver *drv)
{
	return MAX_TEXTURE_2D_SIZE;
}

static bool msm_dimensions_valid(const struct bo *bo)
{
	uint32_t width = bo->meta.width, height = bo->meta.height;
	/* Android BLOB buffers are byte arrays; the aligned stride must fit in int32_t. */
	if (bo->meta.format == DRM_FORMAT_R8 && height == 1)
		return width && width <= (INT32_MAX & ~(DEFAULT_ALIGNMENT - 1));
	return width && height && width <= MAX_TEXTURE_2D_SIZE && height <= MAX_TEXTURE_2D_SIZE;
}

static int msm_calculate_layout(struct bo *bo)
{
	uint32_t width, height;

	width = bo->meta.width;
	height = bo->meta.height;
	if (!msm_dimensions_valid(bo))
		return -EINVAL;

	/* NV12 format requires extra padding with platform
	 * specific alignments for venus driver
	 */
	if (bo->meta.format == DRM_FORMAT_NV12 || bo->meta.format == DRM_FORMAT_NV21 ||
	    bo->meta.format == DRM_FORMAT_P010) {
		uint32_t y_stride, uv_stride, y_scanline, uv_scanline, extra_padding;
		uint64_t y_plane, uv_plane, size;

		// P010 has the same layout as NV12.  The difference is that each
		// pixel in P010 takes 2 bytes, while in NV12 each pixel takes 1 byte.
		if (bo->meta.format == DRM_FORMAT_P010) {
			if (width > UINT32_MAX / 2 - (get_pitch_alignment(bo) - 1) / 2)
				return -EOVERFLOW;
			width *= 2;
		}

		y_stride = ALIGN(width, get_pitch_alignment(bo));
		uv_stride = ALIGN(width, get_pitch_alignment(bo));
		y_scanline = ALIGN(height, VENUS_SCANLINE_ALIGN * 2);
		uv_scanline = ALIGN(DIV_ROUND_UP(height, 2),
				    VENUS_SCANLINE_ALIGN * (bo->meta.tiling ? 2 : 1));
		y_plane = (uint64_t)y_stride * y_scanline;
		uv_plane = (uint64_t)uv_stride * uv_scanline;
		if (y_plane + uv_plane > UINT32_MAX)
			return -EOVERFLOW;

		if (bo->meta.tiling == MSM_UBWC_TILING) {
			y_plane = ALIGN(y_plane, (uint64_t)PLANE_SIZE_ALIGN);
			uv_plane = ALIGN(uv_plane, (uint64_t)PLANE_SIZE_ALIGN);
			y_plane += get_ubwc_meta_size(width, height, 32, 8);
			uv_plane += get_ubwc_meta_size(DIV_ROUND_UP(width, 2),
						       DIV_ROUND_UP(height, 2), 16, 8);
			extra_padding = NV12_UBWC_PADDING(y_stride);
		} else {
			extra_padding = NV12_LINEAR_PADDING;
		}

		size = ALIGN(y_plane + uv_plane + extra_padding, (uint64_t)BUFFER_SIZE_ALIGN);
		if (size > UINT32_MAX)
			return -EOVERFLOW;
		bo->meta.strides[0] = y_stride;
		bo->meta.sizes[0] = y_plane;
		bo->meta.offsets[1] = y_plane;
		bo->meta.strides[1] = uv_stride;
		bo->meta.total_size = size;
		bo->meta.sizes[1] = bo->meta.total_size - bo->meta.sizes[0];
	} else {
		uint32_t stride, alignw, alignh;

		alignw = ALIGN(width, get_pitch_alignment(bo));
		/* HAL_PIXEL_FORMAT_YV12 requires that the buffer's height not be aligned.
			DRM_FORMAT_R8 of height one is used for JPEG camera output, so don't
			height align that. */
		if (bo->meta.format == DRM_FORMAT_YVU420_ANDROID ||
		    bo->meta.format == DRM_FORMAT_YVU420 ||
		    (bo->meta.format == DRM_FORMAT_R8 && height == 1)) {
			assert(bo->meta.tiling != MSM_UBWC_TILING);
			alignh = height;
		} else {
			alignh = ALIGN(height, DEFAULT_ALIGNMENT);
		}

		if (alignw > INT32_MAX ||
		    alignw > UINT32_MAX / drv_bytes_per_pixel_from_format(bo->meta.format, 0))
			return -EOVERFLOW;
		stride = drv_stride_from_format(bo->meta.format, alignw, 0);
		uint64_t rows = alignh;
		if (bo->meta.num_planes == 3)
			rows += DIV_ROUND_UP(alignh, 2);
		if (rows * stride > UINT32_MAX)
			return -EOVERFLOW;

		/* Calculate size and assign stride, size, offset to each plane based on format */
		drv_bo_from_format(bo, stride, 1, alignh, bo->meta.format);
		if (bo->meta.format == DRM_FORMAT_YVU420_ANDROID ||
		    bo->meta.format == DRM_FORMAT_YVU420) {
			const uint32_t u_size =
			    drv_size_from_format(bo->meta.format, bo->meta.strides[2], alignh, 2);
			const uint32_t padding = ALIGN(u_size, PLANE_SIZE_ALIGN) - u_size;
			if (bo->meta.total_size > UINT32_MAX - padding)
				return -EOVERFLOW;
			bo->meta.total_size += padding;
		}

		/* For all RGB UBWC formats */
		if (bo->meta.tiling == MSM_UBWC_TILING) {
			uint32_t meta_size = get_ubwc_meta_size(width, height, 16, 4);
			if (bo->meta.sizes[0] > UINT32_MAX - meta_size)
				return -EOVERFLOW;
			bo->meta.sizes[0] += meta_size;
			bo->meta.total_size = bo->meta.sizes[0];
			assert(IS_ALIGNED(bo->meta.total_size, BUFFER_SIZE_ALIGN));
		}
	}
	return 0;
}

static bool is_ubwc_fmt(uint32_t format)
{
	switch (format) {
	case DRM_FORMAT_XBGR8888:
	case DRM_FORMAT_ABGR8888:
	case DRM_FORMAT_XRGB8888:
	case DRM_FORMAT_ARGB8888:
#ifndef QCOM_DISABLE_COMPRESSED_NV12
	case DRM_FORMAT_NV12:
#endif
		return 1;
	default:
		return 0;
	}
}

static void msm_add_ubwc_combinations(struct driver *drv, const uint32_t *formats,
				      uint32_t num_formats, struct format_metadata *metadata,
				      uint64_t use_flags)
{
	for (uint32_t i = 0; i < num_formats; i++) {
		if (is_ubwc_fmt(formats[i]))
			drv_add_combination(drv, formats[i], metadata, use_flags);
	}
}

/**
 * Check for buggy apps that are known to not support modifiers, to avoid surprising them
 * with a UBWC buffer.
 */
static bool should_avoid_ubwc(void)
{
#ifdef __ANDROID__
	return drv_get_os_option_bool("vendor.minigbm.avoid_ubwc", false);
#endif
#ifndef __ANDROID__
	/* waffle is buggy and, requests a renderable buffer (which on qcom platforms, we
	 * want to use UBWC), and then passes it to the kernel discarding the modifier.
	 * So mesa ends up correctly rendering to as tiled+compressed, but kernel tries
	 * to display as linear.  Other platforms do not see this issue, simply because
	 * they only use compressed (ex, AFBC) with the BO_USE_SCANOUT flag.
	 *
	 * See b/163137550
	 */
	if (dlsym(RTLD_DEFAULT, "waffle_display_connect")) {
		drv_logi("WARNING: waffle detected, disabling UBWC\n");
		return true;
	}
#endif
	return false;
}

static int msm_init(struct driver *drv)
{
	struct format_metadata metadata;
	uint64_t render_use_flags = BO_USE_RENDER_MASK | BO_USE_SCANOUT;
	uint64_t texture_use_flags = BO_USE_TEXTURE_MASK | BO_USE_HW_VIDEO_DECODER;
	/*
	 * NOTE: we actually could use tiled in the BO_USE_FRONT_RENDERING case,
	 * if we had a modifier for tiled-but-not-compressed.  But we *cannot* use
	 * compressed in this case because the UBWC flags/meta data can be out of
	 * sync with pixel data while the GPU is writing a frame out to memory.
	 */
	uint64_t sw_flags =
	    (BO_USE_RENDERSCRIPT | BO_USE_SW_MASK | BO_USE_LINEAR | BO_USE_FRONT_RENDERING);

	drv_add_combinations(drv, render_target_formats, ARRAY_SIZE(render_target_formats),
			     &LINEAR_METADATA, render_use_flags | BO_USE_GPU_DATA_BUFFER);

	drv_add_combinations(drv, texture_source_formats, ARRAY_SIZE(texture_source_formats),
			     &LINEAR_METADATA, texture_use_flags);

	/* The camera stack standardizes on NV12 for YUV buffers. */
	/* YVU420 and NV12 formats for camera, display and encoding. */
	drv_modify_combination(drv, DRM_FORMAT_NV12, &LINEAR_METADATA,
			       BO_USE_CAMERA_READ | BO_USE_CAMERA_WRITE | BO_USE_SCANOUT |
				   BO_USE_HW_VIDEO_ENCODER);
	/* Explicit YCrCb_420_SP uses the same linear pitches, with V before U. */
	drv_add_combination(drv, DRM_FORMAT_NV21, &LINEAR_METADATA,
			    BO_USE_TEXTURE_MASK | BO_USE_CAMERA_READ | BO_USE_CAMERA_WRITE |
				BO_USE_SCANOUT);

	/*
	 * R8 format is used for Android's HAL_PIXEL_FORMAT_BLOB and is used for JPEG snapshots
	 * from camera and input/output from hardware decoder/encoder.
	 */
	drv_modify_combination(drv, DRM_FORMAT_R8, &LINEAR_METADATA,
			       BO_USE_CAMERA_READ | BO_USE_CAMERA_WRITE | BO_USE_HW_VIDEO_DECODER |
				   BO_USE_HW_VIDEO_ENCODER | BO_USE_GPU_DATA_BUFFER |
				   BO_USE_SENSOR_DIRECT_DATA);

	/*
	 * Android also frequently requests YV12 formats for some camera implementations
	 * (including the external provider implmenetation).
	 */
	drv_modify_combination(drv, DRM_FORMAT_YVU420_ANDROID, &LINEAR_METADATA,
			       BO_USE_CAMERA_READ | BO_USE_CAMERA_WRITE);
	drv_modify_combination(drv, DRM_FORMAT_YVU420, &LINEAR_METADATA,
			       BO_USE_CAMERA_READ | BO_USE_CAMERA_WRITE);

	/* Android CTS tests require this. */
	drv_add_combination(drv, DRM_FORMAT_BGR888, &LINEAR_METADATA, BO_USE_SW_MASK);

#ifdef SC_7280
	drv_modify_combination(drv, DRM_FORMAT_P010, &LINEAR_METADATA,
			       BO_USE_SCANOUT | BO_USE_HW_VIDEO_ENCODER);
#endif

	drv_modify_linear_combinations(drv);

	if (should_avoid_ubwc() || !drv->compression)
		return 0;

	metadata.tiling = MSM_UBWC_TILING;
	metadata.priority = 2;
	metadata.modifier = DRM_FORMAT_MOD_QCOM_COMPRESSED;

	render_use_flags &= ~sw_flags;
	texture_use_flags &= ~sw_flags;

	msm_add_ubwc_combinations(drv, render_target_formats, ARRAY_SIZE(render_target_formats),
				  &metadata, render_use_flags);

	msm_add_ubwc_combinations(drv, texture_source_formats, ARRAY_SIZE(texture_source_formats),
				  &metadata, texture_use_flags);

	drv_modify_combination(drv, DRM_FORMAT_NV12, &metadata,
			       BO_USE_SCANOUT | BO_USE_HW_VIDEO_ENCODER);

	return 0;
}

/*
 * Buffers that the CPU reads often (e.g. software video encoders reading the
 * output of SurfaceFlinger) must be cached: reads from write-combined
 * mappings are uncached and several orders of magnitude slower.  The msm
 * kernel only syncs new WC pages. Plain MSM_BO_CACHED mappings need both
 * an initial clean before export and cache maintenance at CPU access time.
 */
static bool msm_use_cached(uint64_t use_flags)
{
#if defined(__aarch64__) || defined(MSM_MOCK_CACHE)
	return !!(use_flags & BO_USE_SW_READ_OFTEN);
#else
	return false;
#endif
}

#if defined(MSM_MOCK_CACHE)
/* The host test substitutes only the architecture-specific operation. */
extern void msm_cache_range(void *ptr, size_t length);
#elif defined(__aarch64__)
static void msm_cache_range(void *ptr, size_t length)
{
	uint64_t ctr, line;
	uintptr_t addr, end;

	__asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
	line = 4ull << ((ctr >> 16) & 0xf);

	addr = (uintptr_t)ptr & ~(uintptr_t)(line - 1);
	end = (uintptr_t)ptr + length;

	/* Clean and invalidate to the point of coherency. */
	__asm__ volatile("dsb ish" ::: "memory");
	for (; addr < end; addr += line)
		__asm__ volatile("dc civac, %0" ::"r"(addr) : "memory");
	/* Complete the clean before handing memory to a non-coherent device. */
	__asm__ volatile("dsb sy" ::: "memory");
}
#else
static void msm_cache_range(void *ptr, size_t length)
{
}
#endif

static void *msm_bo_map(struct bo *bo, struct vma *vma, uint32_t map_flags)
{
	struct drm_msm_gem_info req = { 0 };

	if (bo->meta.format_modifier || !bo->meta.total_size) {
		errno = EINVAL;
		return MAP_FAILED;
	}

	req.handle = bo->handle.u32;
	if (drmIoctl(bo->drv->fd, DRM_IOCTL_MSM_GEM_INFO, &req)) {
		int error = errno ? errno : EIO;
		drv_loge("DRM_IOCTL_MSM_GEM_INFO failed with %s\n", strerror(error));
		errno = error;
		return MAP_FAILED;
	}
	/* MSM can return zero when creation of the GEM mmap offset failed. */
	if (!req.offset) {
		errno = EIO;
		return MAP_FAILED;
	}

	vma->length = bo->meta.total_size;
	return mmap(NULL, vma->length, drv_get_prot(map_flags), MAP_SHARED, bo->drv->fd, req.offset);
}

static int msm_clean_new_bo(struct bo *bo)
{
	struct vma vma = { 0 };
	long page_size = sysconf(_SC_PAGESIZE);

	if (page_size <= 0)
		return -EINVAL;

	/* The BO is still private. Avoid the mapping cache and its CPU lock hooks.
	 * Fault in every page before the clean: shmem zeroes new pages through the
	 * cached linear map and those dirty lines could overwrite the first GPU draw. */
	vma.addr = msm_bo_map(bo, &vma, BO_MAP_READ);
	if (vma.addr == MAP_FAILED)
		return errno ? -errno : -EIO;

	const volatile uint8_t *ptr = vma.addr;
	for (size_t off = 0; off < vma.length; off += (size_t)page_size)
		(void)ptr[off];
	msm_cache_range(vma.addr, vma.length);
	if (drv_bo_munmap(bo, &vma))
		return errno ? -errno : -EIO;

	return 0;
}

static int msm_bo_invalidate(struct bo *bo, struct mapping *mapping)
{
	if (bo->meta.cached)
		msm_cache_range(mapping->vma->addr, mapping->vma->length);
	return 0;
}

static int msm_bo_flush(struct bo *bo, struct mapping *mapping)
{
	if (bo->meta.cached)
		msm_cache_range(mapping->vma->addr, mapping->vma->length);
	else
		/* Order write-combined stores without invalidating the locked pointer. */
		__atomic_thread_fence(__ATOMIC_SEQ_CST);

	return 0;
}

static int msm_compute_metadata(struct bo *bo, uint32_t width, uint32_t height, uint32_t format,
				uint64_t flags, const uint64_t *modifiers, uint32_t count)
{
	struct combination *combo = count
	    ? drv_get_modifier_combination(bo->drv, format, modifiers, count)
	    : drv_get_combination(bo->drv, format, flags);
	if (!combo)
		return -EINVAL;

	bo->meta.tiling = combo->metadata.tiling;
	bo->meta.format_modifier = combo->metadata.modifier;
	bo->meta.cached = msm_use_cached(flags);
	return msm_calculate_layout(bo);
}

static int msm_create_from_metadata(struct bo *bo)
{
	struct drm_msm_gem_new req = { 0 };
	int ret;

	req.flags = bo->meta.cached ? MSM_BO_CACHED : (MSM_BO_WC | MSM_BO_SCANOUT);
	req.size = bo->meta.total_size;

	ret = drmIoctl(bo->drv->fd, DRM_IOCTL_MSM_GEM_NEW, &req);
	if (ret) {
		int error = errno ? errno : EIO;
		drv_loge("DRM_IOCTL_MSM_GEM_NEW failed with %s\n", strerror(error));
		return -error;
	}

	bo->handle.u32 = req.handle;

	if (bo->meta.cached) {
		ret = msm_clean_new_bo(bo);
		if (ret) {
			/* Creation failed before registration, so the backend owns the handle. */
			drv_loge("Failed to clean new cached MSM buffer: %s\n", strerror(-ret));
			drv_gem_bo_destroy(bo);
			return ret;
		}
	}

	return 0;
}

static int msm_bo_import(struct bo *bo, struct drv_import_fd_data *data)
{
	if (!msm_dimensions_valid(bo))
		return -EINVAL;
	if (data->plane_sizes) {
		struct bo expected = *bo;
		struct stat st;
		if (msm_compute_metadata(&expected, data->width, data->height, data->format,
					 data->use_flags, NULL, 0) ||
		    expected.meta.format_modifier != data->format_modifier ||
		    expected.meta.tiling != data->tiling ||
		    expected.meta.total_size != data->total_size ||
		    drv_bo_get_pixel_stride(&expected) != data->pixel_stride ||
		    fstat(data->fds[0], &st) || st.st_size < 0 ||
		    (uint64_t)st.st_size < expected.meta.total_size)
			return -EINVAL;
		for (size_t p = 0; p < expected.meta.num_planes; p++) {
			if (expected.meta.strides[p] != data->strides[p] ||
			    expected.meta.offsets[p] != data->offsets[p] ||
			    expected.meta.sizes[p] != data->plane_sizes[p])
				return -EINVAL;
		}
		/* Preserve allocator padding, even if the kernel rounded to a larger page. */
		bo->meta = expected.meta;
	} else if (data->format_modifier == DRM_FORMAT_MOD_LINEAR) {
		/* GBM can import another allocator's linear layout. Its alignment and
		 * first offset may differ, but each plane must contain all its samples.
		 * Map from byte zero, including any prefix before the first plane. */
		struct stat st;
		if (fstat(data->fds[0], &st) || st.st_size <= 0 || (uint64_t)st.st_size > SIZE_MAX)
			return -EINVAL;
		for (size_t p = 0; p < bo->meta.num_planes; ++p) {
			uint64_t end = p + 1 < bo->meta.num_planes ? (uint64_t)data->offsets[p + 1]
								   : (uint64_t)st.st_size;
			uint32_t row = drv_stride_from_format(data->format, data->width, p);
			uint32_t rows = drv_height_from_format(data->format, data->height, p);
			uint64_t required = (uint64_t)(rows - 1) * data->strides[p] + row;
			if (data->strides[p] < row || end > (uint64_t)st.st_size ||
			    end <= data->offsets[p] || end - data->offsets[p] > UINT32_MAX ||
			    end - data->offsets[p] < required)
				return -EINVAL;
			bo->meta.offsets[p] = data->offsets[p];
			bo->meta.strides[p] = data->strides[p];
			bo->meta.sizes[p] = end - data->offsets[p];
		}
		bo->meta.total_size = st.st_size;
	}
	bo->meta.cached = msm_use_cached(data->use_flags);
	return drv_prime_bo_import(bo, data);
}

const struct backend backend_msm = {
	.name = "msm",
	.init = msm_init,
	.bo_compute_metadata = msm_compute_metadata,
	.bo_create_from_metadata = msm_create_from_metadata,
	.bo_destroy = drv_gem_bo_destroy,
	.bo_import = msm_bo_import,
	.bo_export = drv_prime_bo_export,
	.bo_map = msm_bo_map,
	.bo_unmap = drv_bo_munmap,
	.bo_invalidate = msm_bo_invalidate,
	.bo_flush = msm_bo_flush,
	.unmap_after_flush = true,
	/* Independent imports of an inode can describe different lengths and modifiers. */
	.private_mappings = true,
	.resolve_format_and_use_flags = drv_resolve_format_and_use_flags_helper,
	.get_max_texture_2d_size = msm_get_max_texture_2d_size,
};
#endif /* DRV_MSM */
