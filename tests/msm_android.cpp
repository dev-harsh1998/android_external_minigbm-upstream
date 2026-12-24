/*
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */
#include <aidl/android/hardware/graphics/allocator/AllocationError.h>
#include <aidl/android/hardware/graphics/allocator/IAllocator.h>
#include <aidlcommonsupport/NativeHandle.h>
#include <android/binder_manager.h>
#include <android/hardware/graphics/mapper/IMapper.h>
#include <android/hardware/graphics/mapper/utils/IMapperMetadataTypes.h>
#include <dlfcn.h>
#include <drm_fourcc.h>
#include <fcntl.h>
#include <gtest/gtest.h>
#include <unistd.h>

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
        allocator = IAllocator::fromBinder(ndk::SpAIBinder(AServiceManager_checkService(name.c_str())));
        ASSERT_NE(allocator, nullptr);
        std::string suffix;
        ASSERT_TRUE(allocator->getIMapperLibrarySuffix(&suffix).isOk());
        ASSERT_EQ(suffix, "minigbm_upstream");
        void* so = AServiceManager_openDeclaredPassthroughHal("mapper", suffix.c_str(), RTLD_NOW);
        ASSERT_NE(so, nullptr);
        auto load = reinterpret_cast<decltype(&AIMapper_loadIMapper)>(
                dlsym(so, "AIMapper_loadIMapper"));
        ASSERT_NE(load, nullptr);
        ASSERT_EQ(load(&mapper), AIMAPPER_ERROR_NONE);
        ASSERT_NE(mapper, nullptr);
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
}  // namespace
