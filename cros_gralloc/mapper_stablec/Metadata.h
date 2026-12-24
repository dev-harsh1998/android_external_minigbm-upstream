/*
 * Use of this source code is governed by a BSD-style license that can be
 * found in the LICENSE file.
 */
#pragma once

#include <cstring>
#include <string_view>
#include <utility>

#include <android/hardware/graphics/mapper/utils/IMapperMetadataTypes.h>

#include "cros_gralloc/cros_gralloc_buffer.h"
#include "cros_gralloc/cros_gralloc_buffer_metadata.h"

namespace cros_gralloc {

// Decode the full platform envelope. Dataspace and blend mode in particular are
// not bare 32-bit values. Check the 64-bit lengths before any conversion to size_t.
inline AIMapper_Error setMetadataValue(cros_gralloc_buffer* buffer, int64_t type, const void* data,
                                       size_t size) {
    using android::hardware::graphics::mapper::StandardMetadata;
    using Type = aidl::android::hardware::graphics::common::StandardMetadataType;
    auto apply = [&]<Type T>(auto setter) {
        using Field = StandardMetadata<T>;
        using Codec = typename Field::value;
        constexpr size_t nameLength = std::string_view(Field::Header::name).size();
        constexpr size_t header = nameLength + 2 * sizeof(int64_t);
        constexpr size_t maxPayload = cros_gralloc_buffer_metadata::MAX_SMPTE2094_50_SIZE;
        if (size) {
            if (!data || size < header || size > header + sizeof(int64_t) + maxPayload)
                return AIMAPPER_ERROR_UNSUPPORTED;
            int64_t length;
            memcpy(&length, data, sizeof(length));
            if (length != static_cast<int64_t>(nameLength)) return AIMAPPER_ERROR_UNSUPPORTED;
            if constexpr (T == Type::SMPTE2094_50) {
                if (size < header + sizeof(length)) return AIMAPPER_ERROR_UNSUPPORTED;
                memcpy(&length, static_cast<const uint8_t*>(data) + header, sizeof(length));
                if (length != static_cast<int64_t>(size - header - sizeof(length)))
                    return AIMAPPER_ERROR_UNSUPPORTED;
            }
        }
        // An empty byte stream clears optional HDR fields.
        constexpr uint8_t empty = 0;
        auto value = Codec::decode(size ? data : &empty, size);
        if (!value || Codec::encode(*value, nullptr, 0) != static_cast<int32_t>(size))
            return AIMAPPER_ERROR_UNSUPPORTED;
        return (buffer->*setter)(std::move(*value)) ? AIMAPPER_ERROR_NO_RESOURCES
                                                    : AIMAPPER_ERROR_NONE;
    };

    switch (static_cast<Type>(type)) {
        case Type::BUFFER_ID:
        case Type::NAME:
        case Type::WIDTH:
        case Type::HEIGHT:
        case Type::LAYER_COUNT:
        case Type::PIXEL_FORMAT_REQUESTED:
        case Type::USAGE:
            return AIMAPPER_ERROR_BAD_VALUE;
        case Type::BLEND_MODE:
            return apply.operator()<Type::BLEND_MODE>(&cros_gralloc_buffer::set_blend_mode);
        case Type::DATASPACE:
            return apply.operator()<Type::DATASPACE>(&cros_gralloc_buffer::set_dataspace);
        case Type::CTA861_3:
            return apply.operator()<Type::CTA861_3>(&cros_gralloc_buffer::set_cta861_3);
        case Type::SMPTE2086:
            return apply.operator()<Type::SMPTE2086>(&cros_gralloc_buffer::set_smpte2086);
        case Type::SMPTE2094_50:
            return apply.operator()<Type::SMPTE2094_50>(&cros_gralloc_buffer::set_smpte2094_50);
        default:
            return AIMAPPER_ERROR_UNSUPPORTED;
    }
}

}  // namespace cros_gralloc
