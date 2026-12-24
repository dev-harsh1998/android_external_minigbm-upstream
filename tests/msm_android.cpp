/*
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */
#define EGL_EGLEXT_PROTOTYPES 1
#define GL_GLEXT_PROTOTYPES 1
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <aidl/android/hardware/graphics/allocator/AllocationError.h>
#include <aidl/android/hardware/graphics/allocator/IAllocator.h>
#include <aidlcommonsupport/NativeHandle.h>
#include <android-base/scopeguard.h>
#include <android/binder_manager.h>
#include <android/hardware_buffer.h>
#include <android/hardware/graphics/mapper/IMapper.h>
#include <android/hardware/graphics/mapper/utils/IMapperMetadataTypes.h>
#include <dlfcn.h>
#include <drm_fourcc.h>
#include <fcntl.h>
#include <gtest/gtest.h>
#include <string.h>
#include <ui/GraphicBufferMapper.h>
#include <unistd.h>
#include <vndk/hardware_buffer.h>

namespace {
using namespace aidl::android::hardware::graphics::allocator;
using namespace aidl::android::hardware::graphics::common;
using android::hardware::graphics::mapper::StandardMetadata;
using Type = StandardMetadataType;

constexpr auto kPlayback = static_cast<BufferUsage>(0x400900);
constexpr int32_t kBt709Limited = 281083904;
constexpr int32_t kBt709Full = 146866176;
constexpr int32_t kBt2020Pq = 298188800;

class MsmMapper : public testing::Test {
  protected:
    static inline AIMapper* mapper = nullptr;
    static inline std::shared_ptr<IAllocator> allocator;
    native_handle_t* raw = nullptr;
    buffer_handle_t first = nullptr;
    buffer_handle_t second = nullptr;
    BufferDescriptorInfo info{
            .name = {"minigbm-msm-test"},
            .width = 640,
            .height = 384,
            .layerCount = 1,
            .format = PixelFormat::YCBCR_P010,
            .usage = kPlayback,
            .reservedSize = 73,
    };

    static void SetUpTestSuite() {
        const std::string name = std::string(IAllocator::descriptor) + "/default";
        ASSERT_TRUE(AServiceManager_isDeclared(name.c_str()));
        allocator = IAllocator::fromBinder(ndk::SpAIBinder(AServiceManager_checkService(name.c_str())));
        ASSERT_NE(allocator, nullptr);
        int32_t version = 0;
        ASSERT_TRUE(allocator->getInterfaceVersion(&version).isOk());
        ASSERT_GE(version, 3);
        std::string suffix;
        ASSERT_TRUE(allocator->getIMapperLibrarySuffix(&suffix).isOk());
        ASSERT_EQ(suffix, "minigbm_upstream");
        ASSERT_TRUE(AServiceManager_isDeclared("mapper/minigbm_upstream"));
        void* so = AServiceManager_openDeclaredPassthroughHal("mapper", suffix.c_str(), RTLD_NOW);
        ASSERT_NE(so, nullptr);
        auto load = reinterpret_cast<decltype(&AIMapper_loadIMapper)>(
                dlsym(so, "AIMapper_loadIMapper"));
        ASSERT_NE(load, nullptr);
        ASSERT_EQ(load(&mapper), AIMAPPER_ERROR_NONE);
        ASSERT_NE(mapper, nullptr);
        ASSERT_EQ(android::GraphicBufferMapper::get().getMapperVersion(),
                  android::GraphicBufferMapper::GRALLOC_5);
    }

    void allocateAndImport() {
        AllocationResult result;
        ASSERT_TRUE(allocator->allocate2(info, 1, &result).isOk());
        ASSERT_EQ(result.buffers.size(), 1u);
        ASSERT_EQ(result.stride, info.width);
        raw = android::dupFromAidl(result.buffers[0]);
        ASSERT_NE(raw, nullptr);
        ASSERT_EQ(mapper->v5.importBuffer(raw, &first), AIMAPPER_ERROR_NONE);
        ASSERT_EQ(mapper->v5.importBuffer(raw, &second), AIMAPPER_ERROR_NONE);
        ASSERT_NE(first, second);
        uint32_t fds, ints;
        ASSERT_EQ(mapper->v5.getTransportSize(first, &fds, &ints), AIMAPPER_ERROR_NONE);
        EXPECT_EQ(fds, static_cast<uint32_t>(raw->numFds));
        EXPECT_EQ(ints, static_cast<uint32_t>(raw->numInts));
        EXPECT_EQ(mapper->v5.getTransportSize(raw, &fds, &ints), AIMAPPER_ERROR_BAD_BUFFER);
        EXPECT_EQ(fds, 0u);
        EXPECT_EQ(ints, 0u);
    }

    void TearDown() override {
        if (first) EXPECT_EQ(mapper->v5.freeBuffer(first), AIMAPPER_ERROR_NONE);
        if (second) EXPECT_EQ(mapper->v5.freeBuffer(second), AIMAPPER_ERROR_NONE);
        if (raw) {
            native_handle_close(raw);
            native_handle_delete(raw);
        }
    }

    template <Type T>
    static auto get(buffer_handle_t buffer) {
        using Codec = typename StandardMetadata<T>::value;
        constexpr int64_t type = static_cast<int64_t>(T);
        auto read = mapper->v5.getStandardMetadata;
        const int32_t size = read(buffer, type, nullptr, 0);
        EXPECT_GE(size, 0);
        std::vector<uint8_t> bytes(size > 0 ? size : 1);
        EXPECT_EQ(read(buffer, type, bytes.data(), bytes.size()), size);
        return Codec::decode(bytes.data(), size > 0 ? size : 0);
    }

    template <Type T>
    static void set(buffer_handle_t buffer, const typename StandardMetadata<T>::value_type& value) {
        using Codec = typename StandardMetadata<T>::value;
        const int32_t size = Codec::encode(value, nullptr, 0);
        ASSERT_GE(size, 0);
        std::vector<uint8_t> bytes(size + 1);
        ASSERT_EQ(Codec::encode(value, bytes.data(), size), size);
        auto write = mapper->v5.setStandardMetadata;
        constexpr int64_t type = static_cast<int64_t>(T);
        ASSERT_EQ(write(buffer, type, bytes.data(), size), AIMAPPER_ERROR_NONE);
        EXPECT_EQ(write(buffer, type, bytes.data(), size + 1), AIMAPPER_ERROR_UNSUPPORTED);
        if (size) EXPECT_EQ(write(buffer, type, bytes.data(), size - 1), AIMAPPER_ERROR_UNSUPPORTED);
    }
};

TEST_F(MsmMapper, SupportAndAllocationErrors) {
    bool supported = false;
    for (auto usage : {0x400900, 0x932, 0x933, 0x10132, 0x404900}) {
        info.usage = static_cast<BufferUsage>(usage);
        ASSERT_TRUE(allocator->isSupported(info, &supported).isOk());
        EXPECT_EQ(supported, usage != 0x404900) << usage;
    }
    info.usage = kPlayback;
    info.width = 16385;
    ASSERT_TRUE(allocator->isSupported(info, &supported).isOk());
    EXPECT_FALSE(supported);
    info.width = 640;
    AllocationResult result;
    for (auto count : {-1, 0, 257}) {
        auto status = allocator->allocate2(info, count, &result);
        EXPECT_EQ(status.getServiceSpecificError(),
                  static_cast<int32_t>(count > 0 ? AllocationError::NO_RESOURCES
                                                : AllocationError::BAD_DESCRIPTOR));
        EXPECT_TRUE(result.buffers.empty());
    }
    info.reservedSize = -1;
    ASSERT_TRUE(allocator->isSupported(info, &supported).isOk());
    EXPECT_FALSE(supported);
    EXPECT_FALSE(allocator->allocate2(info, 1, &result).isOk());
}

TEST_F(MsmMapper, P010LayoutAndSharedMetadata) {
    info.additionalOptions.push_back(
            {.name = "android.hardware.graphics.common.Dataspace", .value = kBt709Limited});
    ASSERT_NO_FATAL_FAILURE(allocateAndImport());
    EXPECT_EQ(get<Type::STRIDE>(first), 640u);
    EXPECT_EQ(get<Type::PIXEL_FORMAT_FOURCC>(first), DRM_FORMAT_P010);
    EXPECT_EQ(get<Type::PIXEL_FORMAT_MODIFIER>(first), DRM_FORMAT_MOD_LINEAR);
    const auto planes = get<Type::PLANE_LAYOUTS>(first);
    ASSERT_TRUE(planes);
    ASSERT_EQ(planes->size(), 2u);
    const auto& y = planes->at(0);
    const auto& uv = planes->at(1);
    EXPECT_EQ(y.strideInBytes, 1280);
    EXPECT_EQ(uv.strideInBytes, 1280);
    EXPECT_EQ(uv.offsetInBytes, 491520);
    EXPECT_EQ(uv.offsetInBytes + uv.totalSizeInBytes, 749568);
    ASSERT_EQ(y.components.size(), 1u);
    ASSERT_EQ(uv.components.size(), 2u);
    EXPECT_EQ(y.components[0].offsetInBits, 6);
    EXPECT_EQ(uv.components[0].offsetInBits, 6);
    EXPECT_EQ(uv.components[1].offsetInBits, 22);
    const auto crops = get<Type::CROP>(first);
    ASSERT_TRUE(crops);
    ASSERT_EQ(crops->size(), 2u);
    EXPECT_EQ(crops->at(1).right, 320);
    EXPECT_EQ(crops->at(1).bottom, 192);
    EXPECT_EQ(get<Type::DATASPACE>(second), static_cast<Dataspace>(kBt709Limited));
    for (int32_t ds : {kBt709Full, kBt2020Pq, kBt709Limited}) {
        ASSERT_NO_FATAL_FAILURE(set<Type::DATASPACE>(first, static_cast<Dataspace>(ds)));
        EXPECT_EQ(get<Type::DATASPACE>(second), static_cast<Dataspace>(ds));
    }
    std::vector<uint8_t> hdr(10 * 1028, 42);
    ASSERT_NO_FATAL_FAILURE(set<Type::SMPTE2094_50>(first, hdr));
    const auto payload = get<Type::SMPTE2094_50>(second);
    ASSERT_TRUE(payload);
    EXPECT_EQ(*payload, hdr);
    // Re-enter getMetadata during a dump and check the exact wire size, including large HDR.
    bool sawHdr = false;
    auto callback = [](void* ctx, AIMapper_MetadataType type, const void*, size_t size) {
        auto* state = static_cast<std::pair<buffer_handle_t, bool*>*>(ctx);
        EXPECT_EQ(mapper->v5.getMetadata(state->first, type, nullptr, 0), static_cast<int32_t>(size));
        if (type.value == static_cast<int64_t>(Type::SMPTE2094_50)) *state->second = true;
    };
    std::pair<buffer_handle_t, bool*> state{second, &sawHdr};
    ASSERT_EQ(mapper->v5.dumpBuffer(second, callback, &state), AIMAPPER_ERROR_NONE);
    EXPECT_TRUE(sawHdr);
    ASSERT_NO_FATAL_FAILURE(set<Type::SMPTE2094_50>(first, std::nullopt));
    const auto cleared = get<Type::SMPTE2094_50>(second);
    ASSERT_TRUE(cleared);
    EXPECT_FALSE(*cleared);
    void *a, *b;
    uint64_t length;
    ASSERT_EQ(mapper->v5.getReservedRegion(first, &a, &length), AIMAPPER_ERROR_NONE);
    ASSERT_EQ(length, 73u);
    ASSERT_NE(a, nullptr);
    static_cast<uint8_t*>(a)[72] = 37;
    ASSERT_EQ(mapper->v5.getReservedRegion(second, &b, &length), AIMAPPER_ERROR_NONE);
    ASSERT_EQ(length, 73u);
    ASSERT_NE(b, nullptr);
    ASSERT_EQ(mapper->v5.freeBuffer(first), AIMAPPER_ERROR_NONE);
    first = nullptr;
    EXPECT_EQ(static_cast<uint8_t*>(b)[72], 37);
}

TEST_F(MsmMapper, FlushWriteUnlockRelock) {
    info.usage = static_cast<BufferUsage>(0x32);  // write often, read rarely (WC)
    ASSERT_NO_FATAL_FAILURE(allocateAndImport());
    void* data = nullptr;
    int fence = dup(raw->data[0]);
    ASSERT_GE(fence, 0);
    ASSERT_EQ(mapper->v5.lock(first, 0, {}, fence, &data), AIMAPPER_ERROR_BAD_VALUE);
    EXPECT_EQ(fcntl(fence, F_GETFD), -1);
    EXPECT_EQ(errno, EBADF);
    ASSERT_EQ(mapper->v5.lock(first, 0x30, {}, -1, &data), AIMAPPER_ERROR_NONE);
    ASSERT_NE(data, nullptr);
    ASSERT_EQ(mapper->v5.flushLockedBuffer(first), AIMAPPER_ERROR_NONE);
    static_cast<uint8_t*>(data)[491520] = 71;
    ASSERT_EQ(mapper->v5.unlock(first, &fence), AIMAPPER_ERROR_NONE);
    ASSERT_EQ(mapper->v5.lock(second, 2, {}, fence, &data), AIMAPPER_ERROR_NONE);
    EXPECT_EQ(static_cast<uint8_t*>(data)[491520], 71);
    ASSERT_EQ(mapper->v5.unlock(second, &fence), AIMAPPER_ERROR_NONE);
    if (fence >= 0) close(fence);
}

TEST_F(MsmMapper, VulkanBufferExportUsage) {
    // Use the same framework entry point and one-row BLOB as vk_alloc_ahardware_buffer.
    constexpr uint64_t gpu = AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER;
    constexpr uint64_t cpu =
            AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN;
    for (uint64_t usage : {gpu, gpu | cpu}) {
        SCOPED_TRACE(usage);
        AHardwareBuffer_Desc desc{};
        desc.width = 65536;
        desc.height = desc.layers = 1;
        desc.format = AHARDWAREBUFFER_FORMAT_BLOB;
        desc.usage = usage;
        ASSERT_TRUE(AHardwareBuffer_isSupported(&desc));
        AHardwareBuffer* buffer = nullptr;
        ASSERT_EQ(AHardwareBuffer_allocate(&desc, &buffer), 0);
        auto release = android::base::make_scope_guard([&] { AHardwareBuffer_release(buffer); });
        const auto* handle = AHardwareBuffer_getNativeHandle(buffer);
        ASSERT_NE(handle, nullptr);
        buffer_handle_t imported = nullptr;
        ASSERT_EQ(mapper->v5.importBuffer(handle, &imported), AIMAPPER_ERROR_NONE);
        EXPECT_EQ(get<Type::PIXEL_FORMAT_FOURCC>(imported), DRM_FORMAT_R8);
        EXPECT_EQ(get<Type::PIXEL_FORMAT_MODIFIER>(imported), DRM_FORMAT_MOD_LINEAR);
        EXPECT_EQ(get<Type::STRIDE>(imported), desc.width);
        EXPECT_EQ(mapper->v5.freeBuffer(imported), AIMAPPER_ERROR_NONE);
    }
}

TEST_F(MsmMapper, CachedBlobOverlappingLocks) {
    info.width = 65536;
    info.height = 1;
    info.format = PixelFormat::BLOB;
    info.usage = static_cast<BufferUsage>(0x33);
    ASSERT_NO_FATAL_FAILURE(allocateAndImport());
    for (int i = 0; i < 50; ++i) {
        void *read, *write;
        int fence = -1;
        ASSERT_EQ(mapper->v5.lock(first, 3, {}, -1, &read), AIMAPPER_ERROR_NONE);
        ASSERT_EQ(mapper->v5.lock(first, 0x30, {}, -1, &write), AIMAPPER_ERROR_NONE);
        static_cast<uint8_t*>(write)[65535] = i;
        ASSERT_EQ(mapper->v5.flushLockedBuffer(first), AIMAPPER_ERROR_NONE);
        ASSERT_EQ(mapper->v5.unlock(first, &fence), AIMAPPER_ERROR_NONE);
        ASSERT_EQ(fence, -1);
        ASSERT_EQ(mapper->v5.rereadLockedBuffer(first), AIMAPPER_ERROR_NONE);
        EXPECT_EQ(static_cast<uint8_t*>(read)[65535], i);
        ASSERT_EQ(mapper->v5.unlock(first, &fence), AIMAPPER_ERROR_NONE);
        ASSERT_EQ(fence, -1);
    }
}

// Use the framework's allocator and the same usage bits as a non-protected
// SurfaceFlinger screenshot. A CPU lock before the clear would hide the bug.
static void gpuFirstWrite(EGLDisplay display, uint32_t width, uint32_t height) {
    using android::base::make_scope_guard;
    AHardwareBuffer_Desc desc{};
    desc.width = width;
    desc.height = height;
    desc.layers = 1;
    desc.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
    desc.usage = AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN |
            AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
            AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY;
    AHardwareBuffer* buffer = nullptr;
    ASSERT_EQ(AHardwareBuffer_allocate(&desc, &buffer), 0);
    auto release = make_scope_guard([&] { AHardwareBuffer_release(buffer); });
    AHardwareBuffer_describe(buffer, &desc);
    ASSERT_GE(desc.stride, width);
    EGLClientBuffer client = eglGetNativeClientBufferANDROID(buffer);
    ASSERT_NE(client, nullptr);
    EGLImageKHR image = eglCreateImageKHR(display, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID,
                                          client, nullptr);
    ASSERT_NE(image, EGL_NO_IMAGE_KHR) << eglGetError();
    auto destroy = make_scope_guard([&] { eglDestroyImageKHR(display, image); });

    GLuint target = 0, fbo = 0;
    glGenRenderbuffers(1, &target);
    glGenFramebuffers(1, &fbo);
    auto cleanup = make_scope_guard([&] {
        glDeleteFramebuffers(1, &fbo);
        glDeleteRenderbuffers(1, &target);
    });
    glBindRenderbuffer(GL_RENDERBUFFER, target);
    glEGLImageTargetRenderbufferStorageOES(GL_RENDERBUFFER, image);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, target);
    ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
    glClearColor(1, 1, 1, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glFinish();
    ASSERT_EQ(glGetError(), GL_NO_ERROR);

    void* data = nullptr;
    ASSERT_EQ(AHardwareBuffer_lock(buffer, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, nullptr,
                                   &data), 0);
    auto unlock = make_scope_guard([&] { EXPECT_EQ(AHardwareBuffer_unlock(buffer, nullptr), 0); });
    ASSERT_NE(data, nullptr);
    const auto* pixels = static_cast<const uint32_t*>(data);
    size_t mismatches = 0;
    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            mismatches += pixels[y * desc.stride + x] != UINT32_MAX;
        }
    }
    EXPECT_EQ(mismatches, 0u) << width << "x" << height << " first GPU fill";
}

TEST_F(MsmMapper, FirstGpuWriteToCachedScreenshot) {
    using android::base::make_scope_guard;
    EGLDisplay display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    ASSERT_NE(display, EGL_NO_DISPLAY);
    ASSERT_TRUE(eglInitialize(display, nullptr, nullptr)) << eglGetError();
    auto terminate = make_scope_guard([&] { eglTerminate(display); });
    const EGLint attrs[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                            EGL_OPENGL_ES2_BIT, EGL_NONE};
    EGLConfig config;
    EGLint count;
    ASSERT_TRUE(eglChooseConfig(display, attrs, &config, 1, &count));
    ASSERT_EQ(count, 1);
    const EGLint size[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
    EGLSurface surface = eglCreatePbufferSurface(display, config, size);
    ASSERT_NE(surface, EGL_NO_SURFACE);
    auto destroySurface = make_scope_guard([&] { eglDestroySurface(display, surface); });
    const EGLint version[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    EGLContext context = eglCreateContext(display, config, EGL_NO_CONTEXT, version);
    ASSERT_NE(context, EGL_NO_CONTEXT);
    auto destroyContext = make_scope_guard([&] {
        eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroyContext(display, context);
    });
    ASSERT_TRUE(eglMakeCurrent(display, surface, surface, context));
    const char* renderer = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
    ASSERT_NE(renderer, nullptr);
    RecordProperty("renderer", renderer);
    ASSERT_EQ(strstr(renderer, "llvmpipe"), nullptr);
    ASSERT_EQ(strstr(renderer, "softpipe"), nullptr);
    ASSERT_EQ(strstr(renderer, "SwiftShader"), nullptr);
    for (int i = 0; i < 8; ++i) {
        SCOPED_TRACE(i);
        ASSERT_NO_FATAL_FAILURE(gpuFirstWrite(display, 256, 256));
    }
    ASSERT_NO_FATAL_FAILURE(gpuFirstWrite(display, 2560, 1600));
}
}  // namespace
