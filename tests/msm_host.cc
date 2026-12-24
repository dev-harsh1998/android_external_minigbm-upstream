/*
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */
#include <aidl/android/hardware/graphics/common/BufferUsage.h>
#include <assert.h>
#include <dirent.h>
#include <fcntl.h>
#include <hardware/gralloc.h>
#include <msm_drm.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include <xf86drm.h>

#include <atomic>
#include <thread>

#include "cros_gralloc/cros_gralloc_buffer_metadata.h"
#include "cros_gralloc/cros_gralloc_driver.h"
#include "cros_gralloc/mapper_stablec/Metadata.h"
#include "gbm.h"
extern "C" {
#include "drv_helpers.h"
#include "drv_priv.h"

// Only MSM is linked in this test. Avoid pulling unrelated backend dependencies in.
extern const backend backend_msm;
extern const backend backend_msm_ubwc;
extern const backend backend_msm_cached;
#define UNUSED_BACKEND(name) extern const backend backend_##name = {}
UNUSED_BACKEND(dumb_generic);
UNUSED_BACKEND(evdi);
UNUSED_BACKEND(komeda);
UNUSED_BACKEND(marvell);
UNUSED_BACKEND(mediatek);
UNUSED_BACKEND(meson);
UNUSED_BACKEND(mock);
UNUSED_BACKEND(nouveau);
UNUSED_BACKEND(nvidia);
UNUSED_BACKEND(qxl);
UNUSED_BACKEND(radeon);
UNUSED_BACKEND(rockchip);
UNUSED_BACKEND(staging);
UNUSED_BACKEND(sun4i_drm);
UNUSED_BACKEND(synaptics);
UNUSED_BACKEND(tegra);
UNUSED_BACKEND(udl);
UNUSED_BACKEND(vboxvideo);
UNUSED_BACKEND(virtgpu);
UNUSED_BACKEND(vkms);

// Model a single GEM object per DRM file. Every exported plane is a dup of
// the same memfd and all imports must share the same live GEM handle.
static std::atomic<bool> live;
static std::atomic<int> closes;
static bool failExport, failInsert, failAppend, failTruncate, failMap;
static driver* active;
static constexpr off_t gemOffset = 1LL << 32;

struct CacheProbe {
    bool failNew, failPageSize, failInfo, zeroOffset, failUnmap;
    int queries, cleans, exports;
    uint32_t flags;
    void* ptr;
    size_t length;
};
static CacheProbe* cache;

long __real_sysconf(int);
long __wrap_sysconf(int name) {
    if (cache && cache->failPageSize && name == _SC_PAGESIZE) return -1;
    return __real_sysconf(name);
}

// Replace only dc civac and its barriers. The private mmap must already have
// faulted in the entire allocation, including a partially used last page.
void msm_cache_range(void* ptr, size_t length) {
    assert(cache && live && ptr == cache->ptr && length == cache->length);
    const size_t page = sysconf(_SC_PAGESIZE);
    std::vector<unsigned char> resident((length + page - 1) / page);
    assert(!mincore(ptr, length, resident.data()));
    for (auto entry : resident) assert(entry & 1);
    ++cache->cleans;
}

int sync_wait(int, int) {
    errno = EINVAL;
    return -1;
}

int __wrap_open64(const char*, int, ...) {
    errno = ENOENT;
    return -1;
}

driver* __real_drv_create(int, const backend*);
driver* __wrap_drv_create(int, const backend* requested) {
    int fd = memfd_create("mock-msm", MFD_CLOEXEC);
    assert(fd >= 0);
    active = __real_drv_create(fd, requested ? requested : &backend_msm);
    if (!active) close(fd);
    return active;
}

int __wrap_drmIoctl(int fd, unsigned long cmd, void* data) {
    switch (cmd) {
        case DRM_IOCTL_MSM_GEM_NEW: {
            auto* req = static_cast<drm_msm_gem_new*>(data);
            if (cache) {
                if (cache->failNew) {
                    errno = ENOMEM;
                    return -1;
                }
                cache->flags = req->flags;
                cache->length = req->size;
                assert(!ftruncate(fd, 0));
            }
            assert(!live.exchange(true));
            assert(ftruncate(fd, req->size) == 0);
            req->handle = 1;
            return 0;
        }
        case DRM_IOCTL_PRIME_FD_TO_HANDLE:
            live = true;
            static_cast<drm_prime_handle*>(data)->handle = 1;
            return 0;
        case DRM_IOCTL_MSM_GEM_INFO: {
            auto* req = static_cast<drm_msm_gem_info*>(data);
            assert(live && req->handle == 1);
            if (cache) {
                ++cache->queries;
                if (cache->failInfo) {
                    errno = EACCES;
                    return -1;
                }
            }
            req->offset = cache && cache->zeroOffset ? 0 : gemOffset;
            return 0;
        }
        case DRM_IOCTL_GEM_CLOSE:
            assert(live.exchange(false));
            ++closes;
            return 0;
        default:
            abort();
    }
}

int __wrap_drmPrimeHandleToFD(int fd, uint32_t, uint32_t, int* result) {
    assert(live);
    if (cache) {
        assert(!cache->ptr);
        if (cache->flags == MSM_BO_CACHED) assert(cache->cleans > 0);
        ++cache->exports;
    }
    if (failExport) {
        errno = EMFILE;
        return -1;
    }
    *result = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    return *result < 0 ? -1 : 0;
}

int __real_drmHashInsert(void*, unsigned long, void*);
int __wrap_drmHashInsert(void* table, unsigned long key, void* value) {
    return failInsert ? -1 : __real_drmHashInsert(table, key, value);
}

void* __real_drv_array_append(drv_array*, void*);
void* __wrap_drv_array_append(drv_array* array, void* item) {
    return failAppend ? nullptr : __real_drv_array_append(array, item);
}

int __real_ftruncate64(int, off_t);
int __wrap_ftruncate64(int fd, off_t size) {
    if (failTruncate && fd != active->fd) {
        errno = ENOSPC;
        return -1;
    }
    return __real_ftruncate64(fd, size);
}

void* __real_mmap64(void*, size_t, int, int, int, off_t);
void* __wrap_mmap64(void* p, size_t len, int prot, int flags, int fd, off_t off) {
    if (failMap) {
        errno = ENOMEM;
        return MAP_FAILED;
    }
    if (off != gemOffset) return __real_mmap64(p, len, prot, flags, fd, off);
    void* ptr = __real_mmap64(p, len, prot, flags, fd, 0);
    if (cache) {
        assert(!cache->ptr && ptr != MAP_FAILED && len == cache->length);
        assert(prot == PROT_READ && flags == MAP_SHARED);
        cache->ptr = ptr;
    }
    return ptr;
}

int __real_munmap(void*, size_t);
int __wrap_munmap(void* ptr, size_t len) {
    if (cache && ptr == cache->ptr) {
        assert(len == cache->length && cache->cleans);
        if (cache->failUnmap) {
            errno = ENOMEM;
            return -1;
        }
        cache->ptr = nullptr;
    }
    return __real_munmap(ptr, len);
}
} // extern "C"

static int fdCount() {
    auto* dir = opendir("/proc/self/fd");
    assert(dir);
    int count = 0;
    while (readdir(dir)) ++count;
    closedir(dir);
    return count;
}

static void finish(driver* drv) {
    assert(!live && !drv_array_size(drv->mappings));
    int fd = drv_get_fd(drv);
    drv_destroy(drv);
    close(fd);
}

static void cachedBuffers() {
    driver* drv = drv_create(-1, &backend_msm_cached);
    assert(drv);
    const int before = fdCount();
    CacheProbe probe{};
    cache = &probe;
    const auto capture = cros_gralloc_convert_usage(
            GRALLOC_USAGE_HW_COMPOSER | GRALLOC_USAGE_HW_RENDER | GRALLOC_USAGE_HW_TEXTURE |
            GRALLOC_USAGE_SW_READ_OFTEN | GRALLOC_USAGE_SW_WRITE_OFTEN);
    auto allocate = [&] { return drv_bo_create(drv, 256, 256, DRM_FORMAT_ABGR8888, capture); };
    assert(drv_is_size_supported(drv, 256, 256, DRM_FORMAT_ABGR8888, capture));
    assert(!probe.flags && !probe.queries && !probe.cleans && !live);
    auto failure = [&](bool& inject, int error, int expectedCloses) {
        probe = {};
        const int start = closes;
        inject = true;
        assert(!allocate() && errno == error && !live);
        inject = false;
        assert(closes == start + expectedCloses && !probe.exports);
        assert(!drv_array_size(drv->mappings) && fdCount() == before);
        if (probe.ptr) {
            // The forced munmap failure leaves a real test mapping to release.
            assert(&inject == &probe.failUnmap && !munmap(probe.ptr, probe.length));
        }
    };
    failure(probe.failNew, ENOMEM, 0);
    failure(probe.failPageSize, EINVAL, 1);
    failure(probe.failInfo, EACCES, 1);
    failure(probe.zeroOffset, EIO, 1);
    failure(failMap, ENOMEM, 1);
    failure(probe.failUnmap, ENOMEM, 1);

    probe = {};
    auto* b = allocate();
    assert(b && drv_bo_cached(b) && probe.flags == MSM_BO_CACHED);
    assert(probe.length == 256 * 256 * 4 && probe.queries == 1 && probe.cleans == 1);
    assert(!probe.ptr && probe.exports && !drv_array_size(drv->mappings));
    drv_import_fd_data data{};
    data.width = data.height = 256;
    data.format = DRM_FORMAT_ABGR8888;
    data.use_flags = capture;
    data.strides[0] = b->meta.strides[0];
    data.fds[0] = drv_bo_get_plane_fd(b, 0);
    auto* imported = drv_bo_import(drv, &data);
    assert(imported && drv_bo_cached(imported) && probe.queries == 1 && probe.cleans == 1);
    drv_bo_destroy(b);
    rectangle rect{0, 0, 256, 256};
    mapping* map = nullptr;
    assert(drv_bo_map(imported, &rect, BO_MAP_READ, &map, 0) != MAP_FAILED);
    assert(probe.cleans == 2 && probe.ptr);
    assert(!drv_bo_flush_or_unmap(imported, map) && probe.cleans == 3 && !probe.ptr);
    drv_bo_destroy(imported);
    close(data.fds[0]);

    probe = {};
    const auto bytes = 2 * sysconf(_SC_PAGESIZE) + 1;
    b = drv_bo_create(drv, bytes, 1, DRM_FORMAT_R8,
                      BO_USE_GPU_DATA_BUFFER | BO_USE_SW_READ_OFTEN | BO_USE_SW_WRITE_OFTEN);
    assert(b && probe.length == static_cast<size_t>(bytes + 63) && probe.cleans == 1);
    drv_bo_destroy(b);
    probe = {};
    b = drv_bo_create(drv, 640, 384, DRM_FORMAT_P010, cros_gralloc_convert_usage(0x400900));
    assert(b && !drv_bo_cached(b) && (probe.flags & MSM_BO_WC));
    assert(!probe.queries && !probe.cleans && !probe.ptr);
    drv_bo_destroy(b);
    cache = nullptr;
    assert(fdCount() == before);
    finish(drv);
    puts("PASS: initial cached clean before export, partial page, failures, imports and WC playback");
}

static void layouts() {
    constexpr uint64_t playback = BO_USE_HW_VIDEO_DECODER | BO_USE_SCANOUT | BO_USE_TEXTURE;
    failAppend = true;
    assert(!drv_create(-1, nullptr));
    failAppend = false;
    setenv("MINIGBM_P010", "0", 1);
    driver* drv = drv_create(-1, nullptr);
    assert(!drv_get_combination(drv, DRM_FORMAT_P010, playback));
    finish(drv);
    setenv("MINIGBM_P010", "1", 1);
    drv = drv_create(-1, nullptr);
    assert(drv_get_max_texture_2d_size(drv) == 16384);
    assert(drv_is_size_supported(drv, 16384, 16384, DRM_FORMAT_P010, playback));
    assert(!drv_is_size_supported(drv, 16385, 1, DRM_FORMAT_P010, playback));
    assert(!drv_is_size_supported(drv, 1, 16385, DRM_FORMAT_NV12, playback));
    assert(drv_is_size_supported(drv, 65536, 1, DRM_FORMAT_R8, BO_USE_SW_READ_OFTEN));
    assert(!drv_is_size_supported(drv, INT32_MAX, 1, DRM_FORMAT_R8, BO_USE_SW_READ_OFTEN));
    assert(!drv_get_combination(drv, DRM_FORMAT_P010, playback | BO_USE_PROTECTED));
    assert(!drv_is_size_supported(drv, 0, 100, DRM_FORMAT_P010, playback));
    assert(!drv_is_size_supported(drv, INT32_MAX, 1, DRM_FORMAT_P010, playback));
    assert(!drv_is_size_supported(drv, 65536, 16384, DRM_FORMAT_ABGR8888, BO_USE_TEXTURE));
    uint64_t compressed = DRM_FORMAT_MOD_QCOM_COMPRESSED;
    assert(!drv_bo_create_with_modifiers(drv, 64, 64, DRM_FORMAT_P010, &compressed, 1));
    uint64_t linear = DRM_FORMAT_MOD_LINEAR;
    assert(!drv_bo_create_with_modifiers(drv, 16385, 1, DRM_FORMAT_ABGR8888, &linear, 1));
    auto* rgb = drv_bo_create(drv, 2560, 1600, DRM_FORMAT_ABGR8888,
                              BO_USE_RENDERING | BO_USE_SCANOUT | BO_USE_TEST_ALLOC);
    assert(rgb && rgb->meta.format_modifier == compressed);
    drv_bo_destroy(rgb);
    for (auto format : {DRM_FORMAT_P010, DRM_FORMAT_NV12, DRM_FORMAT_NV21}) {
        const auto flags = format == DRM_FORMAT_NV21 ? BO_USE_CAMERA_WRITE : playback;
        for (unsigned width : {1, 127, 128, 129, 640, 641, 3840}) {
            for (unsigned height : {1, 31, 32, 33, 384, 480, 2160}) {
                auto* b = drv_bo_create(drv, width, height, format, flags | BO_USE_TEST_ALLOC);
                assert(b && !live && b->meta.num_planes == 2 && !b->meta.format_modifier);
                const unsigned bytes = format == DRM_FORMAT_P010 ? 2 : 1;
                assert(b->meta.strides[0] == ((width + 127) & ~127u) * bytes);
                assert(b->meta.strides[1] == b->meta.strides[0]);
                assert(b->meta.offsets[1] == b->meta.strides[0] * ((height + 31) & ~31u));
                assert(b->meta.sizes[1] >= b->meta.strides[1] * ((height + 1) / 2));
                if (format == DRM_FORMAT_P010 && width == 640 && height == 384) {
                    assert(drv_bo_get_pixel_stride(b) == 640);
                    assert(b->meta.offsets[1] == 491520 && b->meta.total_size == 749568);
                }
                drv_bo_destroy(b);
            }
        }
    }
    finish(drv);
    drv = drv_create(-1, &backend_msm_ubwc);
    // Both dimensions cross a UBWC metadata tile boundary by one pixel.
    auto* odd = drv_bo_create(drv, 2049, 513, DRM_FORMAT_NV12, playback | BO_USE_TEST_ALLOC);
    assert(odd && odd->meta.format_modifier == compressed);
    assert(odd->meta.offsets[1] == 1196032 && odd->meta.total_size == 1937408);
    drv_bo_destroy(odd);
    finish(drv);
    puts("PASS: 147 YUV layouts, P010 toggle, overflow, protected, UBWC and modifiers");
}

static void driverLifetime() {
    backend mock = backend_msm;
    driver* drv = drv_create(-1, &mock);
    auto allocate = [&] {
        return drv_bo_create(drv, 640, 384, DRM_FORMAT_P010, BO_USE_SW_WRITE_OFTEN);
    };
    failExport = true;
    assert(!allocate() && errno == EMFILE && !live);
    failExport = false;
    failInsert = true;
    assert(!allocate() && errno == ENOMEM && !live);
    failInsert = false;
    auto* b = allocate();
    assert(b);
    rectangle rect{0, 0, 640, 384};
    mapping* first = nullptr;
    failAppend = true;
    assert(drv_bo_map(b, &rect, BO_MAP_WRITE, &first, 0) == MAP_FAILED && !first);
    failAppend = false;
    auto* bytes = static_cast<uint8_t*>(drv_bo_map(b, &rect, BO_MAP_WRITE, &first, 0));
    assert(bytes != MAP_FAILED && first);
    mapping* second = nullptr;
    mock.bo_invalidate = [](bo*, mapping*) { return -EIO; };
    assert(drv_bo_map(b, &rect, BO_MAP_WRITE, &second, 0) == MAP_FAILED && !second);
    assert(first->refcount == 1);
    mock.bo_invalidate = backend_msm.bo_invalidate;
    rectangle partial{1, 1, 2, 2};
    assert(drv_bo_map(b, &partial, BO_MAP_WRITE, &second, 0) == bytes);
    assert(first != second && first->vma == second->vma);
    assert(!drv_bo_flush_or_unmap(b, second));
    assert(!drv_bo_flush(b, first));
    bytes[0] = 37;
    mock.bo_flush = [](bo*, mapping*) { return -EIO; };
    assert(drv_bo_flush_or_unmap(b, first) == -EIO && !drv_array_size(drv->mappings));
    mock.bo_flush = backend_msm.bo_flush;
    drv_import_fd_data data{};
    data.format = b->meta.format;
    data.width = b->meta.width;
    data.height = b->meta.height;
    data.use_flags = b->meta.use_flags;
    data.pixel_stride = drv_bo_get_pixel_stride(b);
    data.total_size = b->meta.total_size;
    uint32_t sizes[DRV_MAX_PLANES]{};
    data.plane_sizes = sizes;
    for (int p = 0; p < 2; ++p) {
        data.fds[p] = drv_bo_get_plane_fd(b, p);
        data.strides[p] = b->meta.strides[p];
        data.offsets[p] = b->meta.offsets[p];
        sizes[p] = b->meta.sizes[p];
    }
    int other = memfd_create("other", MFD_CLOEXEC);
    std::swap(other, data.fds[1]);
    assert(!drv_bo_import(drv, &data) && live);
    std::swap(other, data.fds[1]);
    close(other);
    ++data.offsets[1];
    assert(!drv_bo_import(drv, &data) && live);
    --data.offsets[1];
    data.width = 16385;
    assert(!drv_bo_import(drv, &data) && live);
    data.width = 640;
    // Reproduce a backend failure *after* obtaining a shared handle via PRIME.
    mock.bo_import = [](bo* obj, drv_import_fd_data* input) {
        assert(!drv_prime_bo_import(obj, input));
        drv_bo_rollback_locked(obj);
        return -EIO;
    };
    assert(!drv_bo_import(drv, &data) && live);
    drv_bo_destroy(b);
    assert(!live);
    assert(!drv_bo_import(drv, &data) && !live);
    mock.bo_import = backend_msm.bo_import;
    failInsert = true;
    assert(!drv_bo_import(drv, &data) && !live);
    failInsert = false;
    auto worker = [&] {
        for (int i = 0; i < 500; ++i) {
            auto* imported = drv_bo_import(drv, &data);
            assert(imported && live);
            mapping* map;
            auto* ptr = static_cast<uint8_t*>(drv_bo_map(imported, &rect, BO_MAP_WRITE, &map, 0));
            assert(ptr != MAP_FAILED && ptr[0] == 37);
            assert(!drv_bo_flush_or_unmap(imported, map));
            drv_bo_destroy(imported);
        }
    };
    std::thread t1(worker), t2(worker), t3(worker);
    worker();
    t1.join();
    t2.join();
    t3.join();
    close(data.fds[0]);
    close(data.fds[1]);
    finish(drv);
    puts("PASS: export, table, map, invalidate, flush and partial-import errors; 2000 concurrent imports");
}

static void gbmImports() {
    auto* gbm = gbm_create_device(-1);
    assert(gbm);
    const int fd = gbm_device_get_fd(gbm);
    auto planes = [&](uint32_t format, uint64_t modifier) {
        return gbm_device_get_format_modifier_plane_count(gbm, format, modifier);
    };
    assert(planes(DRM_FORMAT_P010, DRM_FORMAT_MOD_LINEAR) == 2);
    assert(planes(DRM_FORMAT_P010, DRM_FORMAT_MOD_QCOM_COMPRESSED) == -1);
    assert(planes(DRM_FORMAT_NV12, DRM_FORMAT_MOD_QCOM_COMPRESSED) == -1);
    assert(planes(DRM_FORMAT_ABGR8888, DRM_FORMAT_MOD_QCOM_COMPRESSED) == 1);
    auto* rgb = gbm_bo_create(gbm, 64, 64, DRM_FORMAT_ABGR8888, GBM_BO_USE_LINEAR);
    assert(rgb && gbm_bo_get_bpp(rgb) == 32);
    gbm_bo_destroy(rgb);
    gbm_import_fd_modifier_data d{};
    d.width = 640;
    d.height = 384;
    d.format = DRM_FORMAT_P010;
    d.num_fds = 1;
    d.fds[0] = fd;
    d.strides[0] = d.strides[1] = 1280;
    d.offsets[0] = 4096;
    d.offsets[1] = 4096 + 491520;
    const int end = 4096 + 737280;
    auto import = [&] {
        return gbm_bo_import(gbm, GBM_BO_IMPORT_FD_MODIFIER, &d, GBM_BO_USE_LINEAR);
    };
    assert(!ftruncate(fd, end - 1) && !import() && !live);
    assert(!ftruncate(fd, end));
    --d.offsets[1];
    assert(!import() && !live);
    ++d.offsets[1];
    --d.strides[1];
    assert(!import() && !live);
    ++d.strides[1];
    auto* buffer = import();
    assert(buffer && live);
    assert(gbm_bo_get_plane_count(buffer) == 2);
    assert(gbm_bo_get_bpp(buffer) == 0);
    for (int p : {-1, 2, INT32_MAX}) {
        assert(gbm_bo_get_plane_size(buffer, p) == 0 && errno == EINVAL);
        assert(gbm_bo_get_offset(buffer, p) == 0 && errno == EINVAL);
        assert(gbm_bo_get_stride_for_plane(buffer, p) == 0 && errno == EINVAL);
        assert(gbm_bo_get_handle_for_plane(buffer, p).s32 == -1 && errno == EINVAL);
        assert(gbm_bo_get_fd_for_plane(buffer, p) == -1 && errno == EINVAL);
        assert(gbm_bo_get_plane_fd(buffer, p) == -1 && errno == EINVAL);
    }
    failExport = true;
    assert(gbm_bo_get_fd(buffer) == -1 && errno == EMFILE);
    failExport = false;
    uint32_t stride;
    void* map;
    assert(gbm_bo_map2(buffer, 319, 191, 2, 1, GBM_BO_TRANSFER_WRITE, &stride, &map, 1) ==
           MAP_FAILED && !map);
    auto* last = static_cast<uint8_t*>(
            gbm_bo_map2(buffer, 319, 191, 1, 1, GBM_BO_TRANSFER_WRITE, &stride, &map, 1));
    assert(last != MAP_FAILED && map && stride == 1280);
    last[3] = 42;
    gbm_bo_unmap(buffer, map);
    uint8_t value;
    assert(pread(fd, &value, 1, end - 1) == 1 && value == 42);
    gbm_bo_destroy(buffer);
    assert(!live);
    // The pitch and total allocation have room for more samples than the odd crop.
    d.width = 637;
    d.height = 381;
    buffer = import();
    assert(buffer);
    assert(gbm_bo_map2(buffer, 319, 190, 1, 1, GBM_BO_TRANSFER_WRITE, &stride, &map, 1) ==
           MAP_FAILED && !map);
    assert(gbm_bo_map2(buffer, 318, 191, 1, 1, GBM_BO_TRANSFER_WRITE, &stride, &map, 1) ==
           MAP_FAILED && !map);
    assert(gbm_bo_map2(buffer, 318, 190, 1, 1, GBM_BO_TRANSFER_WRITE, &stride, &map, 1) !=
           MAP_FAILED && map);
    gbm_bo_unmap(buffer, map);
    gbm_bo_destroy(buffer);
    assert(!live);
    gbm_device_destroy(gbm);
    close(fd);
    puts("PASS: GBM plane indices, export errors, import bounds and padded P010 chroma edges");
}

static void freeHandle(cros_gralloc_driver& drv, const native_handle_t* handle) {
    assert(!drv.release(handle));
    native_handle_close(handle);
    native_handle_delete(const_cast<native_handle_t*>(handle));
}

static void metadataCodec(cros_gralloc_buffer* b) {
    using namespace aidl::android::hardware::graphics::common;
    using android::hardware::graphics::mapper::StandardMetadata;
    using Type = StandardMetadataType;
    auto write = [&]<Type T>(const typename StandardMetadata<T>::value_type& input) {
        using Codec = typename StandardMetadata<T>::value;
        constexpr int64_t type = static_cast<int64_t>(T);
        int32_t size = Codec::encode(input, nullptr, 0);
        assert(size > 0);
        std::vector<uint8_t> bytes(size + 1);
        assert(Codec::encode(input, bytes.data(), size) == size);
        auto set = [&](size_t n) { return cros_gralloc::setMetadataValue(b, type, bytes.data(), n); };
        assert(set(size) == AIMAPPER_ERROR_NONE);
        assert(set(size - 1) == AIMAPPER_ERROR_UNSUPPORTED);
        assert(set(size + 1) == AIMAPPER_ERROR_UNSUPPORTED);
        assert(set(SIZE_MAX) == AIMAPPER_ERROR_UNSUPPORTED);
        bytes[8] ^= 1;
        assert(set(size) == AIMAPPER_ERROR_UNSUPPORTED);
        bytes[8] ^= 1;
        int64_t invalid = INT64_MAX;
        if constexpr (T == Type::SMPTE2094_50) {
            memcpy(bytes.data() + size - input->size() - sizeof(invalid), &invalid, sizeof(invalid));
            assert(set(size) == AIMAPPER_ERROR_UNSUPPORTED);
        }
        memcpy(bytes.data(), &invalid, sizeof(invalid));
        assert(set(size) == AIMAPPER_ERROR_UNSUPPORTED);
    };
    for (int32_t value : {281083904, 146866176, 298188800}) {
        auto ds = static_cast<Dataspace>(value);
        write.operator()<Type::DATASPACE>(ds);
        // A bare integer has no standard metadata name or type.
        assert(cros_gralloc::setMetadataValue(b, static_cast<int64_t>(Type::DATASPACE),
                                              &value, sizeof(value)) == AIMAPPER_ERROR_UNSUPPORTED);
        std::optional<Dataspace> result;
        assert(!b->get_dataspace(&result) && result == ds);
    }
    write.operator()<Type::BLEND_MODE>(BlendMode::PREMULTIPLIED);
    std::optional<BlendMode> blend;
    assert(!b->get_blend_mode(&blend) && blend == BlendMode::PREMULTIPLIED);
    Smpte2086 mastering{};
    mastering.maxLuminance = 1000;
    Cta861_3 light{};
    light.maxContentLightLevel = 750;
    write.operator()<Type::SMPTE2086>(mastering);
    write.operator()<Type::CTA861_3>(light);
    std::optional<Smpte2086> smpte;
    std::optional<Cta861_3> cta;
    assert(!b->get_smpte2086(&smpte) && smpte && smpte->maxLuminance == 1000);
    assert(!b->get_cta861_3(&cta) && cta && cta->maxContentLightLevel == 750);
    std::vector<uint8_t> dynamic(10280, 42);
    write.operator()<Type::SMPTE2094_50>(dynamic);
    std::optional<std::vector<uint8_t>> payload;
    assert(!b->get_smpte2094_50(&payload) && payload == dynamic);
    for (auto type : {Type::SMPTE2086, Type::CTA861_3, Type::SMPTE2094_50}) {
        assert(cros_gralloc::setMetadataValue(b, static_cast<int64_t>(type), nullptr, 0) ==
               AIMAPPER_ERROR_NONE);
    }
    assert(!b->get_smpte2086(&smpte) && !smpte);
    assert(!b->get_cta861_3(&cta) && !cta);
    assert(!b->get_smpte2094_50(&payload) && !payload);
    puts("PASS: Stable-C platform codec, BT.709 limited/full, BT.2020 PQ, HDR, clears and bad lengths");
}

static void gralloc() {
    auto& driver = *cros_gralloc_driver::get_instance();
    int badFence = dup(active->fd);
    assert(badFence >= 0 && cros_gralloc_sync_wait(badFence, true) == -EINVAL);
    assert(fcntl(badFence, F_GETFD) == -1 && errno == EBADF);
    cros_gralloc_buffer_descriptor d{};
    d.width = 640;
    d.height = 384;
    d.droid_format = HAL_PIXEL_FORMAT_YCBCR_P010;
    d.drm_format = cros_gralloc_convert_format(d.droid_format);
    d.droid_usage = GRALLOC_USAGE_SW_WRITE_OFTEN | GRALLOC_USAGE_SW_READ_RARELY;
    d.use_flags = cros_gralloc_convert_usage(d.droid_usage);
    d.enable_metadata_fd = true;
    for (uint64_t usage : {0x400900, 0x932, 0x933, 0x10132, 0x404900}) {
        auto probe = d;
        probe.droid_usage = usage;
        probe.use_flags = cros_gralloc_convert_usage(usage);
        assert(driver.is_supported(&probe) == (usage != 0x404900));
    }
    d.client_metadata_size = UINT64_MAX;
    assert(!driver.is_supported(&d));
    d.client_metadata_size = 73;
    assert(driver.is_supported(&d));
    int before = fdCount();
    native_handle_t* handle = nullptr;
    failTruncate = true;
    assert(driver.allocate(&d, &handle) && !handle && !live);
    failTruncate = false;
    assert(fdCount() == before);
    assert(!driver.allocate(&d, &handle));
    auto* h = reinterpret_cast<cros_gralloc_handle*>(handle);
    assert(h->numFds == 3 && h->pixel_stride == 640 && h->offsets[1] == 491520);
    assert(ftruncate(h->fds[2], 1) < 0);
    auto* copy = reinterpret_cast<cros_gralloc_handle*>(native_handle_clone(handle));
    assert(copy && !cros_gralloc_convert_handle(nullptr));
    int old = copy->numInts;
    copy->numInts = INT_MAX;
    assert(!cros_gralloc_convert_handle(copy));
    copy->numInts = old;
    ++copy->strides[0];
    assert(driver.retain(copy) < 0);
    --copy->strides[0];
    ++copy->num_planes;
    assert(driver.retain(copy) < 0);
    --copy->num_planes;
    int badMetadata = memfd_create("unsealed", MFD_CLOEXEC);
    assert(!ftruncate(badMetadata, copy->reserved_region_size));
    std::swap(badMetadata, copy->fds[2]);
    assert(driver.retain(copy) < 0);
    std::swap(badMetadata, copy->fds[2]);
    close(badMetadata);
    assert(!driver.retain(copy) && driver.retain(copy) < 0);
    using namespace aidl::android::hardware::graphics::common;
    const auto bt709 = static_cast<Dataspace>(281083904);
    std::vector<uint8_t> payload(cros_gralloc_buffer_metadata::MAX_SMPTE2094_50_SIZE, 23);
    void* region;
    uint64_t size;
    driver.with_buffer(handle, [&](auto* b) {
        assert(!b->get_client_reserved_region(&region, &size));
        assert(region && size == 73 && !(reinterpret_cast<uintptr_t>(region) % 8));
        memset(region, 42, size);
        metadataCodec(b);
        assert(!b->set_dataspace(bt709) && !b->set_smpte2094_50(payload));
    });
    driver.with_buffer(copy, [&](auto* b) {
        void* p;
        uint64_t n;
        failMap = true;
        assert(b->get_client_reserved_region(&p, &n) && !p && !n);
        failMap = false;
        assert(!b->get_client_reserved_region(&p, &n) && n == size && !memcmp(p, region, n));
        std::optional<Dataspace> ds;
        std::optional<std::vector<uint8_t>> hdr;
        assert(!b->get_dataspace(&ds) && ds == bt709);
        assert(!b->get_smpte2094_50(&hdr) && hdr == payload);
        auto* metadata = reinterpret_cast<cros_gralloc_buffer_metadata*>(
                static_cast<uint8_t*>(p) - sizeof(cros_gralloc_buffer_metadata));
        metadata->smpte2094_50_size = INT_MAX;
        assert(b->get_smpte2094_50(&hdr) < 0);
        metadata->hdr_lock = 1;
        assert(b->set_smpte2094_50(std::nullopt) == -EAGAIN);
        metadata->hdr_lock = 0;
        assert(!b->set_smpte2094_50(std::nullopt));
        assert(!b->get_smpte2094_50(&hdr) && !hdr);
        pid_t child = fork();
        assert(child >= 0);
        if (!child) {
            static_cast<uint8_t*>(p)[72] = 51;
            _exit(b->set_dataspace(static_cast<Dataspace>(298188800)) ? 1 : 0);
        }
        int status;
        assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    });
    driver.with_buffer(handle, [&](auto* b) {
        std::optional<Dataspace> ds;
        assert(!b->get_dataspace(&ds) && ds == static_cast<Dataspace>(298188800));
        assert(static_cast<uint8_t*>(region)[72] == 51);
    });
    uint8_t* addr[DRV_MAX_PLANES];
    rectangle all{};
    auto lock = [&](buffer_handle_t buf, uint32_t flags) {
        return driver.lock(buf, -1, false, &all, flags, addr);
    };
    int fence;
    assert(!lock(handle, BO_MAP_READ) && !lock(handle, BO_MAP_READ));
    rectangle outside{639, 383, 2, 2};
    assert(driver.lock(handle, -1, false, &outside, BO_MAP_READ, addr) == -EINVAL);
    assert(lock(handle, BO_MAP_WRITE) == -EINVAL);
    assert(!driver.unlock(handle, &fence) && !driver.unlock(handle, &fence));
    assert(driver.unlock(handle, &fence) < 0);
    assert(!lock(handle, BO_MAP_WRITE) && !driver.flush(handle));
    addr[0][0] = 99;
    assert(addr[1] == addr[0] + 491520);
    assert(!lock(copy, BO_MAP_WRITE));
    freeHandle(driver, handle);
    assert(live && addr[0][0] == 99);
    assert(!driver.unlock(copy, &fence) && !drv_array_size(active->mappings));
    assert(!lock(copy, BO_MAP_READ) && addr[0][0] == 99);
    assert(!driver.unlock(copy, &fence));
    freeHandle(driver, copy);
    assert(!live && fdCount() == before);
    d.droid_format = HAL_PIXEL_FORMAT_BLOB;
    d.drm_format = cros_gralloc_convert_format(d.droid_format);
    assert(d.drm_format == DRM_FORMAT_R8);
    // Mesa's vk_alloc_ahardware_buffer exports VkBuffer memory as a one-row
    // BLOB. Exercise both the GPU-only request and Mesa's CPU-visible variant.
    constexpr uint64_t gpuData = static_cast<uint64_t>(BufferUsage::GPU_DATA_BUFFER);
    constexpr uint64_t cpu = GRALLOC_USAGE_SW_READ_OFTEN | GRALLOC_USAGE_SW_WRITE_OFTEN;
    d.width = 65537;
    d.height = 1;
    for (uint64_t usage : {gpuData, gpuData | cpu}) {
        d.droid_usage = usage;
        d.use_flags = cros_gralloc_convert_usage(usage);
        assert((d.use_flags & BO_USE_GPU_DATA_BUFFER) && driver.is_supported(&d));
        auto invalid = d;
        invalid.height = 2;
        assert(!driver.is_supported(&invalid));
        assert(!driver.allocate(&d, &handle));
        auto* blob = cros_gralloc_convert_handle(handle);
        assert(blob && blob->num_planes == 1 && blob->numFds == 2);
        assert(blob->format == DRM_FORMAT_R8 && blob->format_modifier == DRM_FORMAT_MOD_LINEAR);
        assert(blob->strides[0] == 65600 && blob->sizes[0] == 65600);
        assert(blob->use_flags & BO_USE_GPU_DATA_BUFFER);
        auto* imported = native_handle_clone(handle);
        assert(imported && !driver.retain(imported));
        freeHandle(driver, handle);
        if (usage == gpuData) {
            assert(lock(imported, BO_MAP_READ) == -EINVAL);
        } else {
            assert(!lock(imported, BO_MAP_WRITE));
            addr[0][d.width - 1] = 0xa5;
            assert(!driver.unlock(imported, &fence));
            assert(!lock(imported, BO_MAP_READ) && addr[0][d.width - 1] == 0xa5);
            assert(!driver.unlock(imported, &fence));
        }
        freeHandle(driver, imported);
        assert(!live && fdCount() == before);
    }
    puts("PASS: linear R8 BLOB allocation and reimport for GPU_DATA_BUFFER and Mesa Vulkan usages");
    d.width = 65536;
    d.droid_usage = cpu;
    d.use_flags = cros_gralloc_convert_usage(d.droid_usage);
    assert(!driver.allocate(&d, &handle));
    for (int i = 0; i < 50; ++i) {
        assert(!lock(handle, BO_MAP_READ));
        auto* read = addr[0];
        assert(!lock(handle, BO_MAP_WRITE));
        addr[0][65535] = i;
        assert(!driver.flush(handle) && !driver.unlock(handle, &fence));
        assert(!driver.invalidate(handle) && read[65535] == i);
        assert(!driver.unlock(handle, &fence) && !drv_array_size(active->mappings));
    }
    freeHandle(driver, handle);
    assert(!live && fdCount() == before);
    puts("PASS: nabu playback and Codec2 usages, protected rejection, 50 overlapping BLOB locks");
    puts("PASS: malformed handles, sealed regions, mapping retry, shared HDR/color, nested locks and FD balance");
}

int main() {
    int before = fdCount();
    layouts();
    cachedBuffers();
    driverLifetime();
    gbmImports();
    assert(fdCount() == before);
    gralloc();
    printf("PASS: mock MSM lifetime checks (%d GEM closes)\n", closes.load());
}
