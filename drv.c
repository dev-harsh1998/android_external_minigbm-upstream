/*
 * Copyright 2016 The Chromium OS Authors. All rights reserved.
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <unistd.h>
#include <xf86drm.h>

#ifdef __ANDROID__
#include <cutils/log.h>
#include <libgen.h>
#define MINIGBM_DEBUG "vendor.minigbm.debug"
#define PROP_GRALLOC_P010 "vendor.minigbm.p010"
#define PROP_GRALLOC_P210 "vendor.minigbm.p210"
#else
#define MINIGBM_DEBUG "MINIGBM_DEBUG"
#define PROP_GRALLOC_P010 "MINIGBM_P010"
#define PROP_GRALLOC_P210 "MINIGBM_P210"
#endif

#include "drv_helpers.h"
#include "drv_priv.h"
#include "util.h"

#ifdef DRV_AMDGPU
extern const struct backend backend_amdgpu;
#endif
#ifdef DRV_GBM_MESA
extern const struct backend backend_gbm_mesa;
#endif
#ifdef DRV_I915
extern const struct backend backend_i915;
#endif
#ifdef DRV_XE
extern const struct backend backend_xe;
#endif
#ifdef DRV_MSM
extern const struct backend backend_msm;
#endif
#ifdef DRV_VC4
extern const struct backend backend_vc4;
#endif
#ifdef DRV_VMWGFX
extern const struct backend backend_vmwgfx;
#endif

// Dumb / generic drivers
extern const struct backend backend_dumb_generic;
extern const struct backend backend_evdi;
extern const struct backend backend_marvell;
extern const struct backend backend_mediatek;
extern const struct backend backend_meson;
extern const struct backend backend_nouveau;
extern const struct backend backend_nvidia;
extern const struct backend backend_komeda;
extern const struct backend backend_radeon;
extern const struct backend backend_rockchip;
extern const struct backend backend_sun4i_drm;
extern const struct backend backend_synaptics;
extern const struct backend backend_tegra;
extern const struct backend backend_virtgpu;
extern const struct backend backend_udl;
extern const struct backend backend_vkms;
extern const struct backend backend_qxl;
extern const struct backend backend_staging;
extern const struct backend backend_vboxvideo;

extern const struct backend backend_mock;

static const struct backend *drv_backend_list[] = {
#ifdef DRV_AMDGPU
	&backend_amdgpu,
#endif
#ifdef DRV_I915
	&backend_i915,
#endif
#ifdef DRV_MSM
	&backend_msm,
#endif
#ifdef DRV_VC4
	&backend_vc4,
#endif
#ifdef DRV_XE
	&backend_xe,
#endif
#ifdef DRV_VMWGFX
	&backend_vmwgfx,
#endif
	&backend_evdi,	    &backend_komeda,	&backend_marvell,   &backend_mediatek,
	&backend_meson,	    &backend_nouveau,	&backend_nvidia,    &backend_radeon,
	&backend_rockchip,  &backend_sun4i_drm, &backend_synaptics, &backend_tegra,
	&backend_udl,       &backend_virtgpu,   &backend_vkms,
	&backend_qxl,       &backend_vboxvideo, &backend_mock
};

void drv_preload(bool load)
{
#ifndef DRV_GBM_MESA
	unsigned int i;
	for (i = 0; i < ARRAY_SIZE(drv_backend_list); i++) {
		const struct backend *b = drv_backend_list[i];
		if (b->preload)
			b->preload(load);
	}
#endif
}

#ifdef DRV_GBM_MESA
static bool drv_device_has_render_node(int fd)
{
	drmDevicePtr dev = NULL;
	bool has_render = false;

	if (!drmGetDevice2(fd, 0, &dev)) {
		has_render = dev->available_nodes & (1 << DRM_NODE_RENDER);
		drmFreeDevice(&dev);
	}

	return has_render;
}
#endif

static const struct backend *drv_get_backend(int fd)
{
#ifdef DRV_GBM_MESA
	bool graphics_is_mesa = false;
#endif
	const char *propval;
	drmVersionPtr drm_version;
	unsigned int i;

	propval = drv_get_os_option("vendor.minigbm.generic_backend");
	if (propval != NULL) {
		if (!strcmp(propval, "dumb_generic")) {
			return &backend_dumb_generic;
		}
		if (!strcmp(propval, "staging")) {
			return &backend_staging;
		}
		if (!strcmp(propval, "gbm_mesa")) {
#ifdef DRV_GBM_MESA
			return &backend_gbm_mesa;
#else
			drv_loge("gbm_mesa backend is not compiled in\n");
#endif
		}
		drv_loge("Invalid generic backend specified\n");
	}

	// Try hardware-specific backends first
	if (fd >= 0) {
		drm_version = drmGetVersion(fd);

		if (!drm_version)
			return NULL;

		for (i = 0; i < ARRAY_SIZE(drv_backend_list); i++) {
			const struct backend *b = drv_backend_list[i];
			if (!strcmp(drm_version->name, b->name) &&
				!b->is_generic_backend) {
				drmFreeVersion(drm_version);
				return b;
			}
		}

		drmFreeVersion(drm_version);
	}

#ifdef DRV_GBM_MESA
	// Fallback to gbm_mesa backend if mesa graphics is used, and the device has a GPU to use
	propval = drv_get_os_option("ro.hardware.egl");
	graphics_is_mesa |= propval && !strcmp(propval, "mesa");
	propval = drv_get_os_option("ro.hardware.vulkan");
	graphics_is_mesa |= propval && strcmp(propval, "pastel");
	if (graphics_is_mesa && fd >= 0 && !drv_device_has_render_node(fd)) {
		/* A display only device, the rendering is in software and the dumb buffers do */
		graphics_is_mesa = false;
	}
	if (graphics_is_mesa) {
		drv_loge("no matching backend, using gbm_mesa backend as fallback\n");
		return &backend_gbm_mesa;
	}
#endif

	// Fallback to dumb backend if DRM device is opened
	if (fd >= 0) {
		drv_loge("no matching backend, using dumb backend as fallback\n");
		return &backend_dumb_generic;
	}

	return NULL;
}

struct driver *drv_create(int fd, const struct backend *backend)
{
	struct driver *drv;
	int ret;

	drv = (struct driver *)calloc(1, sizeof(*drv));

	if (!drv)
		return NULL;

	const char *minigbm_debug;
	minigbm_debug = drv_get_os_option(MINIGBM_DEBUG);
	drv->compression =
	    (minigbm_debug == NULL) || (strstr(minigbm_debug, "nocompression") == NULL);
	drv->log_bos = (minigbm_debug && strstr(minigbm_debug, "log_bos") != NULL);
	drv->p010_enabled = drv_get_os_option_bool(PROP_GRALLOC_P010, true);
	drv->p210_enabled = drv_get_os_option_bool(PROP_GRALLOC_P210, false);

	drv->fd = fd;
	drv->backend = backend ? backend : drv_get_backend(fd);

	if (!drv->backend)
		goto free_driver;

	if (pthread_mutex_init(&drv->buffer_table_lock, NULL))
		goto free_driver;

	drv->buffer_table = drmHashCreate();
	if (!drv->buffer_table)
		goto free_buffer_table_lock;

	if (pthread_mutex_init(&drv->mappings_lock, NULL))
		goto free_buffer_table;

	drv->mappings = drv_array_init(sizeof(struct mapping));
	if (!drv->mappings)
		goto free_mappings_lock;

	drv->combos = drv_array_init(sizeof(struct combination));
	if (!drv->combos)
		goto free_mappings;

	if (drv->backend->init) {
		/* this might update drv->backend to point to another sub-backend */
		ret = drv->backend->init(drv);
		if (ret || drv->combination_error) {
			if (!ret && drv->backend->close)
				drv->backend->close(drv);
			drv_array_destroy(drv->combos);
			goto free_mappings;
		}
	}

	return drv;

free_mappings:
	drv_array_destroy(drv->mappings);
free_mappings_lock:
	pthread_mutex_destroy(&drv->mappings_lock);
free_buffer_table:
	drmHashDestroy(drv->buffer_table);
free_buffer_table_lock:
	pthread_mutex_destroy(&drv->buffer_table_lock);
free_driver:
	free(drv);
	return NULL;
}

void drv_destroy(struct driver *drv)
{
	if (drv->backend->close)
		drv->backend->close(drv);

	drv_array_destroy(drv->combos);

	drv_array_destroy(drv->mappings);
	pthread_mutex_destroy(&drv->mappings_lock);

	drmHashDestroy(drv->buffer_table);
	pthread_mutex_destroy(&drv->buffer_table_lock);

	free(drv);
}

int drv_get_fd(struct driver *drv)
{
	return drv->fd;
}

const char *drv_get_name(struct driver *drv)
{
	return drv->backend->name;
}

struct combination *drv_get_combination(struct driver *drv, uint32_t format, uint64_t use_flags)
{
	struct combination *curr, *best;

	if (format == DRM_FORMAT_NONE || use_flags == BO_USE_NONE)
		return 0;

	best = NULL;
	uint32_t i;
	for (i = 0; i < drv_array_size(drv->combos); i++) {
		curr = drv_array_at_idx(drv->combos, i);
		if ((format == curr->format) && use_flags == (curr->use_flags & use_flags))
			if (!best || best->metadata.priority < curr->metadata.priority)
				best = curr;
	}

	return best;
}

struct combination *drv_get_modifier_combination(struct driver *drv, uint32_t format,
						 const uint64_t *modifiers, uint32_t count)
{
	struct combination *best = NULL;
	for (uint32_t i = 0; i < drv_array_size(drv->combos); i++) {
		struct combination *candidate = drv_array_at_idx(drv->combos, i);
		if (candidate->format == format &&
		    drv_has_modifier(modifiers, count, candidate->metadata.modifier) &&
		    (!best || candidate->metadata.priority > best->metadata.priority))
			best = candidate;
	}
	return best;
}

struct bo *drv_bo_new(struct driver *drv, uint32_t width, uint32_t height, uint32_t format,
		      uint64_t use_flags, bool is_test_buffer)
{
	struct bo *bo;
	if (!width || !height || width > INT32_MAX || height > INT32_MAX) {
		errno = EINVAL;
		return NULL;
	}
	bo = (struct bo *)calloc(1, sizeof(*bo));

	if (!bo)
		return NULL;

	bo->drv = drv;
	bo->meta.width = width;
	bo->meta.height = height;
	bo->meta.format = format;
	bo->meta.use_flags = use_flags;
	bo->meta.num_planes = drv_num_planes_from_format(format);
	bo->is_test_buffer = is_test_buffer;

	if (!bo->meta.num_planes) {
		free(bo);
		errno = EINVAL;
		return NULL;
	}

	return bo;
}

bool drv_is_size_supported(struct driver *drv, uint32_t width, uint32_t height, uint32_t format,
			   uint64_t use_flags)
{
	if (!width || !height || width > INT32_MAX || height > INT32_MAX ||
	    (uint64_t)width * height > UINT32_MAX)
		return false;
	if (!drv->backend->bo_compute_metadata)
		return true;

	/* Exercise the same padding and overflow checks without allocating a GEM object. */
	struct bo *bo = drv_bo_create(drv, width, height, format, use_flags | BO_USE_TEST_ALLOC);
	if (!bo)
		return false;
	drv_bo_destroy(bo);
	return true;
}

static void drv_bo_mapping_destroy(struct bo *bo)
{
	struct driver *drv = bo->drv;
	uint32_t idx = 0;

	/*
	 * This function is called right before the buffer is destroyed. It will free any mappings
	 * associated with the buffer.
	 */
	pthread_mutex_lock(&drv->mappings_lock);
	while (idx < drv_array_size(drv->mappings)) {
		struct mapping *mapping = drv_array_at_idx(drv->mappings, idx);
		if (mapping->vma->inode != bo->inode ||
		    (mapping->vma->owner && mapping->vma->owner != bo)) {
			idx++;
			continue;
		}
		if (!--mapping->vma->refcount) {
			if (drv->backend->bo_unmap(bo, mapping->vma))
				drv_loge("munmap failed\n");
			free(mapping->vma);
		}
		drv_array_remove(drv->mappings, idx);
	}
	pthread_mutex_unlock(&drv->mappings_lock);
}

/* All planes share a single BO. Count imports, not planes. Never remove and
 * reinsert a live entry: insertion can fail under memory pressure. */
static int drv_bo_acquire_locked(struct bo *bo)
{
	struct driver *drv = bo->drv;
	void *value;
	if (!bo->inode)
		return -EINVAL;
	if (!drmHashLookup(drv->buffer_table, bo->inode, &value)) {
		size_t *refs = value;
		if (*refs == SIZE_MAX)
			return -EOVERFLOW;
		++*refs;
		return 0;
	}

	size_t *refs = malloc(sizeof(*refs));
	if (!refs)
		return -ENOMEM;
	*refs = 1;
	if (drmHashInsert(drv->buffer_table, bo->inode, refs)) {
		free(refs);
		return -ENOMEM;
	}
	return 0;
}

static void drv_bo_discard(struct bo *bo)
{
	if (bo->drv->backend->bo_release)
		bo->drv->backend->bo_release(bo);
	if (bo->drv->backend->bo_destroy)
		bo->drv->backend->bo_destroy(bo);
}

void drv_bo_rollback_locked(struct bo *bo)
{
	/* PRIME may have returned a handle already owned by a live BO. The caller
	 * holds buffer_table_lock across the import, including backend callbacks. */
	void *refs;
	if (bo->inode && !drmHashLookup(bo->drv->buffer_table, bo->inode, &refs)) {
		if (bo->drv->backend->bo_release)
			bo->drv->backend->bo_release(bo);
		return;
	}
	drv_bo_discard(bo);
}

static int drv_bo_register_new(struct bo *bo)
{
	struct driver *drv = bo->drv;
	int ret = 0;
	if (!bo->inode) {
		int fd = drv_bo_get_plane_fd(bo, 0);
		if (fd < 0) {
			ret = fd;
		} else {
			bo->inode = drv_get_inode(fd);
			close(fd);
		}
	}
	pthread_mutex_lock(&drv->buffer_table_lock);
	if (!ret)
		ret = drv_bo_acquire_locked(bo);
	if (ret)
		drv_bo_rollback_locked(bo);
	pthread_mutex_unlock(&drv->buffer_table_lock);
	return ret;
}

struct bo *drv_bo_create(struct driver *drv, uint32_t width, uint32_t height, uint32_t format,
			 uint64_t use_flags)
{
	int ret;
	struct bo *bo;
	bool is_test_alloc;

	is_test_alloc = use_flags & BO_USE_TEST_ALLOC;
	use_flags &= ~BO_USE_TEST_ALLOC;

	bo = drv_bo_new(drv, width, height, format, use_flags, is_test_alloc);

	if (!bo)
		return NULL;

	ret = -EINVAL;
	if (drv->backend->bo_compute_metadata) {
		ret = drv->backend->bo_compute_metadata(bo, width, height, format, use_flags, NULL,
							0);
		if (!is_test_alloc && ret == 0)
			ret = drv->backend->bo_create_from_metadata(bo);
	} else if (!is_test_alloc) {
		/* this might update bo->drv to point to another sub-driver */
		ret = drv->backend->bo_create(bo, width, height, format, use_flags);
	}

	if (!ret && !is_test_alloc)
		ret = drv_bo_register_new(bo);
	if (ret) {
		free(bo);
		errno = ret < 0 ? -ret : EIO;
		return NULL;
	}

	if (!is_test_alloc && drv->log_bos)
		drv_bo_log_info(bo, "legacy created");

	return bo;
}

struct bo *drv_bo_create_with_modifiers(struct driver *drv, uint32_t width, uint32_t height,
					uint32_t format, const uint64_t *modifiers, uint32_t count)
{
	int ret;
	struct bo *bo;

	if (!modifiers || !count) {
		errno = EINVAL;
		return NULL;
	}
	if (!drv->backend->bo_create_with_modifiers && !drv->backend->bo_compute_metadata) {
		errno = ENOENT;
		return NULL;
	}

	bo = drv_bo_new(drv, width, height, format, BO_USE_NONE, false);

	if (!bo)
		return NULL;

	ret = -EINVAL;
	if (drv->backend->bo_compute_metadata) {
		ret = drv->backend->bo_compute_metadata(bo, width, height, format, BO_USE_NONE,
							modifiers, count);
		if (ret == 0)
			ret = drv->backend->bo_create_from_metadata(bo);
	} else {
		/* this might update bo->drv to point to another sub-driver */
		ret = drv->backend->bo_create_with_modifiers(bo, width, height, format, modifiers,
							     count);
	}

	if (!ret)
		ret = drv_bo_register_new(bo);
	if (ret) {
		free(bo);
		errno = ret < 0 ? -ret : EIO;
		return NULL;
	}

	if (drv->log_bos)
		drv_bo_log_info(bo, "created");

	return bo;
}

void drv_bo_destroy(struct bo *bo)
{
	if (!bo->is_test_buffer) {
		struct driver *drv = bo->drv;
		void *value;
		/* Serialize the last GEM_CLOSE with PRIME_FD_TO_HANDLE on another thread. */
		pthread_mutex_lock(&drv->buffer_table_lock);
		if (!drmHashLookup(drv->buffer_table, bo->inode, &value)) {
			size_t *refs = value;
			if (!--*refs) {
				drmHashDelete(drv->buffer_table, bo->inode);
				free(refs);
				drv_bo_mapping_destroy(bo);
				drv_bo_discard(bo);
			} else {
				if (drv->backend->private_mappings)
					drv_bo_mapping_destroy(bo);
				if (drv->backend->bo_release)
					drv->backend->bo_release(bo);
			}
		}
		pthread_mutex_unlock(&drv->buffer_table_lock);
	}

	free(bo);
}

struct bo *drv_bo_import(struct driver *drv, struct drv_import_fd_data *data)
{
	int ret;
	size_t plane;
	struct bo *bo;
	off_t seek_end;

	bo = drv_bo_new(drv, data->width, data->height, data->format, data->use_flags, false);

	if (!bo)
		return NULL;

	bo->inode = drv_get_inode(data->fds[0]);
	if (!bo->inode) {
		free(bo);
		errno = EINVAL;
		return NULL;
	}
	pthread_mutex_lock(&drv->buffer_table_lock);
	ret = drv->backend->bo_import(bo, data);
	if (!ret) {
		/* MediaTek may forward to its DMA heap subdriver. */
		if (bo->drv != drv) {
			pthread_mutex_unlock(&drv->buffer_table_lock);
			drv = bo->drv;
			pthread_mutex_lock(&drv->buffer_table_lock);
		}
		ret = drv_bo_acquire_locked(bo);
		if (ret)
			drv_bo_rollback_locked(bo);
	}
	pthread_mutex_unlock(&drv->buffer_table_lock);
	if (ret) {
		free(bo);
		errno = ret < 0 ? -ret : EIO;
		return NULL;
	}

	bo->meta.format_modifier = data->format_modifier;
	/* Some backends validated and populated the complete imported layout. */
	if (bo->meta.total_size)
		goto done;
	for (plane = 0; plane < bo->meta.num_planes; plane++) {
		bo->meta.strides[plane] = data->strides[plane];
		bo->meta.offsets[plane] = data->offsets[plane];

		seek_end = lseek(data->fds[plane], 0, SEEK_END);
		if (seek_end == (off_t)(-1)) {
			drv_loge("lseek() failed with %s\n", strerror(errno));
			goto destroy_bo;
		}

		lseek(data->fds[plane], 0, SEEK_SET);
		uint64_t end = seek_end;
		if (plane + 1 < bo->meta.num_planes && data->offsets[plane + 1])
			end = data->offsets[plane + 1];
		if (!data->strides[plane] || end <= data->offsets[plane] ||
		    end > (uint64_t)seek_end ||
		    end - data->offsets[plane] > UINT32_MAX ||
		    end - data->offsets[plane] > SIZE_MAX - bo->meta.total_size) {
			drv_loge("Invalid plane extent.\n");
			goto destroy_bo;
		}
		bo->meta.sizes[plane] = end - data->offsets[plane];
		if (data->plane_sizes && data->plane_sizes[plane] > bo->meta.sizes[plane])
			goto destroy_bo;
		bo->meta.total_size += bo->meta.sizes[plane];
	}

done:
	if (drv->log_bos)
		drv_bo_log_info(bo, "imported");

	return bo;

destroy_bo:
	drv_bo_destroy(bo);
	errno = EINVAL;
	return NULL;
}

static int drv_bo_unmap_locked(struct bo *bo, struct mapping *mapping);

void *drv_bo_map(struct bo *bo, const struct rectangle *rect, uint32_t map_flags,
		 struct mapping **map_data, size_t plane)
{
	struct driver *drv = bo->drv;
	uint32_t i;
	uint8_t *addr;
	struct mapping mapping = { 0 };

	if (!map_data)
		return MAP_FAILED;
	*map_data = NULL;
	if (!drv_plane_rect_valid(bo, rect, plane) ||
	    !(BO_MAP_READ_WRITE & map_flags) || (bo->meta.use_flags & BO_USE_PROTECTED) ||
	    bo->is_test_buffer)
		return MAP_FAILED;

	mapping.rect = *rect;
	mapping.refcount = 1;

	pthread_mutex_lock(&drv->mappings_lock);

	for (i = 0; i < drv_array_size(drv->mappings); i++) {
		struct mapping *prior = (struct mapping *)drv_array_at_idx(drv->mappings, i);
		if (prior->vma->inode != bo->inode || prior->vma->map_flags != map_flags ||
		    (prior->vma->owner && prior->vma->owner != bo) ||
		    prior->refcount == UINT32_MAX)
			continue;

		if (rect->x != prior->rect.x || rect->y != prior->rect.y ||
		    rect->width != prior->rect.width || rect->height != prior->rect.height)
			continue;

		prior->refcount++;
		*map_data = prior;
		goto exact_match;
	}

	for (i = 0; i < drv_array_size(drv->mappings); i++) {
		struct mapping *prior = (struct mapping *)drv_array_at_idx(drv->mappings, i);
		if (prior->vma->inode != bo->inode || prior->vma->map_flags != map_flags ||
		    (prior->vma->owner && prior->vma->owner != bo) ||
		    prior->vma->refcount == INT32_MAX)
			continue;

		prior->vma->refcount++;
		mapping.vma = prior->vma;
		goto success;
	}

	mapping.vma = calloc(1, sizeof(*mapping.vma));
	if (!mapping.vma) {
		*map_data = NULL;
		pthread_mutex_unlock(&drv->mappings_lock);
		return MAP_FAILED;
	}

	memcpy(mapping.vma->map_strides, bo->meta.strides, sizeof(mapping.vma->map_strides));
	addr = drv->backend->bo_map(bo, mapping.vma, map_flags);
	if (addr == MAP_FAILED) {
		*map_data = NULL;
		free(mapping.vma);
		pthread_mutex_unlock(&drv->mappings_lock);
		return MAP_FAILED;
	}

	mapping.vma->refcount = 1;
	mapping.vma->addr = addr;
	mapping.vma->inode = bo->inode;
	mapping.vma->owner = drv->backend->private_mappings ? bo : NULL;
	mapping.vma->map_flags = map_flags;

success:
	*map_data = drv_array_append(drv->mappings, &mapping);
	if (!*map_data) {
		if (!--mapping.vma->refcount) {
			drv->backend->bo_unmap(bo, mapping.vma);
			free(mapping.vma);
		}
		pthread_mutex_unlock(&drv->mappings_lock);
		return MAP_FAILED;
	}
exact_match:
	if (drv_bo_invalidate(bo, *map_data)) {
		drv_bo_unmap_locked(bo, *map_data);
		*map_data = NULL;
		pthread_mutex_unlock(&drv->mappings_lock);
		return MAP_FAILED;
	}
	addr = (uint8_t *)((*map_data)->vma->addr);
	addr += drv_bo_get_plane_offset(bo, plane);
	pthread_mutex_unlock(&drv->mappings_lock);
	return (void *)addr;
}

static int drv_bo_unmap_locked(struct bo *bo, struct mapping *mapping)
{
	struct driver *drv = bo->drv;
	uint32_t i;
	int ret = 0;

	if (--mapping->refcount)
		return 0;

	if (!--mapping->vma->refcount) {
		ret = drv->backend->bo_unmap(bo, mapping->vma);
		free(mapping->vma);
	}

	for (i = 0; i < drv_array_size(drv->mappings); i++) {
		if (mapping == (struct mapping *)drv_array_at_idx(drv->mappings, i)) {
			drv_array_remove(drv->mappings, i);
			break;
		}
	}

	return ret;
}

int drv_bo_unmap(struct bo *bo, struct mapping *mapping)
{
	pthread_mutex_lock(&bo->drv->mappings_lock);
	int ret = drv_bo_unmap_locked(bo, mapping);
	pthread_mutex_unlock(&bo->drv->mappings_lock);
	return ret;
}

bool drv_bo_cached(struct bo *bo)
{
	return bo->meta.cached;
}

int drv_bo_invalidate(struct bo *bo, struct mapping *mapping)
{
	int ret = 0;

	assert(mapping);
	assert(mapping->vma);

	if (bo->drv->backend->bo_invalidate)
		ret = bo->drv->backend->bo_invalidate(bo, mapping);

	return ret;
}

int drv_bo_flush(struct bo *bo, struct mapping *mapping)
{
	int ret = 0;

	assert(mapping);
	assert(mapping->vma);

	if (bo->drv->backend->bo_flush)
		ret = bo->drv->backend->bo_flush(bo, mapping);

	return ret;
}

int drv_bo_flush_or_unmap(struct bo *bo, struct mapping *mapping)
{
	const struct backend *backend = bo->drv->backend;
	int ret = drv_bo_flush(bo, mapping);
	/* Some backends retain their mapping until the last BO is destroyed. */
	if (backend->bo_flush && !backend->unmap_after_flush)
		return ret;
	int unmap_ret = drv_bo_unmap(bo, mapping);
	return ret ? ret : unmap_ret;
}

uint32_t drv_bo_get_width(struct bo *bo)
{
	return bo->meta.width;
}

uint32_t drv_bo_get_height(struct bo *bo)
{
	return bo->meta.height;
}

size_t drv_bo_get_num_planes(struct bo *bo)
{
	return bo->meta.num_planes;
}

union bo_handle drv_bo_get_plane_handle(struct bo *bo, size_t plane)
{
	return bo->handle;
}

#ifndef DRM_RDWR
#define DRM_RDWR O_RDWR
#endif

int drv_bo_get_plane_fd(struct bo *bo, size_t plane)
{
	assert(plane < bo->meta.num_planes);

	if (bo->is_test_buffer)
		return -EINVAL;

	if (bo->drv->backend->bo_get_plane_fd) {
		return bo->drv->backend->bo_get_plane_fd(bo, plane);
	}

	return bo->drv->backend->bo_export(bo, plane);
}

uint32_t drv_bo_get_plane_offset(struct bo *bo, size_t plane)
{
	assert(plane < bo->meta.num_planes);
	return bo->meta.offsets[plane];
}

uint32_t drv_bo_get_plane_size(struct bo *bo, size_t plane)
{
	assert(plane < bo->meta.num_planes);
	return bo->meta.sizes[plane];
}

uint32_t drv_bo_get_plane_stride(struct bo *bo, size_t plane)
{
	assert(plane < bo->meta.num_planes);
	return bo->meta.strides[plane];
}

uint64_t drv_bo_get_format_modifier(struct bo *bo)
{
	return bo->meta.format_modifier;
}

uint32_t drv_bo_get_format(struct bo *bo)
{
	return bo->meta.format;
}

uint32_t drv_bo_get_tiling(struct bo *bo)
{
	return bo->meta.tiling;
}

uint64_t drv_bo_get_use_flags(struct bo *bo)
{
	return bo->meta.use_flags;
}

size_t drv_bo_get_total_size(struct bo *bo)
{
	return bo->meta.total_size;
}

void drv_bo_log_info(const struct bo *bo, const char *prefix)
{
	const struct bo_metadata *meta = &bo->meta;

	drv_logd("%s %s bo %p: %dx%d '%c%c%c%c' tiling %d plane %zu mod 0x%" PRIx64
		 " use 0x%" PRIx64 " size %zu\n",
		 prefix, bo->drv->backend->name, bo, meta->width, meta->height, meta->format & 0xff,
		 (meta->format >> 8) & 0xff, (meta->format >> 16) & 0xff,
		 (meta->format >> 24) & 0xff, meta->tiling, meta->num_planes, meta->format_modifier,
		 meta->use_flags, meta->total_size);
	for (uint32_t i = 0; i < meta->num_planes; i++) {
		drv_logd("  bo %p plane %d: offset %d size %d stride %d\n", bo, i, meta->offsets[i],
			 meta->sizes[i], meta->strides[i]);
	}
}

uint32_t drv_bo_get_pixel_stride(struct bo *bo)
{
	struct driver *drv = bo->drv;
	uint32_t bytes_per_pixel = 0;
	uint32_t map_stride = 0;

	bytes_per_pixel = drv_bytes_per_pixel_from_format(bo->meta.format, 0);

	if ((bo->meta.use_flags & BO_USE_SW_MASK) && drv->backend->bo_get_map_stride)
		map_stride = drv->backend->bo_get_map_stride(bo);

	if (!map_stride)
		map_stride = bo->meta.strides[0];

	return DIV_ROUND_UP(map_stride, bytes_per_pixel);
}

/*
 * Map internal fourcc codes back to standard fourcc codes.
 */
uint32_t drv_get_standard_fourcc(uint32_t fourcc_internal)
{
	return (fourcc_internal == DRM_FORMAT_YVU420_ANDROID) ? DRM_FORMAT_YVU420 : fourcc_internal;
}

void drv_resolve_format_and_use_flags(struct driver *drv, uint32_t format, uint64_t use_flags,
				      uint32_t *out_format, uint64_t *out_use_flags)
{
	assert(drv->backend->resolve_format_and_use_flags);

	drv->backend->resolve_format_and_use_flags(drv, format, use_flags, out_format,
						   out_use_flags);
}

void drv_log_prefix(enum drv_log_level level, const char *prefix, const char *func, int line,
		    const char *format, ...)
{
	char buf[50];
	snprintf(buf, sizeof(buf), "[%s:%s(%d)]", prefix, func, line);

	va_list args;
	va_start(args, format);
#ifdef __ANDROID__
	int prio = ANDROID_LOG_ERROR;
	switch (level) {
	case DRV_LOGV:
		prio = ANDROID_LOG_VERBOSE;
		break;
	case DRV_LOGD:
		prio = ANDROID_LOG_DEBUG;
		break;
	case DRV_LOGI:
		prio = ANDROID_LOG_INFO;
		break;
	case DRV_LOGE:
	default:
		break;
	};
	__android_log_vprint(prio, buf, format, args);
#else
	fprintf(stderr, "%s ", buf);
	vfprintf(stderr, format, args);
#endif
	va_end(args);
}

int drv_resource_info(struct bo *bo, uint32_t strides[DRV_MAX_PLANES],
		      uint32_t offsets[DRV_MAX_PLANES], uint64_t *format_modifier)
{
	for (uint32_t plane = 0; plane < bo->meta.num_planes; plane++) {
		strides[plane] = bo->meta.strides[plane];
		offsets[plane] = bo->meta.offsets[plane];
	}
	*format_modifier = bo->meta.format_modifier;

	if (bo->drv->backend->resource_info)
		return bo->drv->backend->resource_info(bo, strides, offsets, format_modifier);

	return 0;
}

uint32_t drv_get_max_texture_2d_size(struct driver *drv)
{
	if (drv->backend->get_max_texture_2d_size)
		return drv->backend->get_max_texture_2d_size(drv);

	return UINT32_MAX;
}
