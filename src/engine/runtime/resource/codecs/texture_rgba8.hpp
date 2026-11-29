#pragma once

#include "runtime/resource/codecs/texture_chunks.hpp"
#include "runtime/resource/codecs/texture_resource_codec.hpp"

#include <algorithm>
#include <basisu/transcoder/basisu_transcoder.h>
#include <bimg/bimg.h>
#include <bx/allocator.h>
#include <vector>

namespace engine::texture_storage
{
// Decodes the first face of mip zero in the same format used by UI images.
[[nodiscard]] inline bool decode_rgba8(const schema::TextureDataT& data,
                                       std::vector<std::uint8_t>& pixels)
{
    if (data.width == 0 || data.height == 0 || data.width > 8192 || data.height > 8192)
    {
        return false;
    }
    pixels.resize(static_cast<std::size_t>(data.width) * data.height * 4);
    if (data.encoding == schema::TextureEncoding::native)
    {
        const auto part = std::find_if(data.subresources.begin(), data.subresources.end(),
                                       [](const auto& value)
                                       {
                                           ENGINE_PROFILE_FUNCTION_PROBE();
                                           return value.mip() == 0 && value.face() == 0;
                                       });
        if (part == data.subresources.end())
        {
            return false;
        }
        bimg::TextureFormat::Enum format;
        switch (data.format)
        {
        case schema::TextureFormat::rgba8:
            format = bimg::TextureFormat::RGBA8;
            break;
        case schema::TextureFormat::bc7:
            format = bimg::TextureFormat::BC7;
            break;
        case schema::TextureFormat::astc4x4:
            format = bimg::TextureFormat::ASTC4x4;
            break;
        case schema::TextureFormat::etc2_rgb:
            format = bimg::TextureFormat::ETC2;
            break;
        case schema::TextureFormat::etc2:
            format = bimg::TextureFormat::ETC2A;
            break;
        default:
            return false;
        }
        std::vector<std::uint8_t> scratch;
        const auto native = texture_storage::native_subresource(data, *part, scratch);
        if (native.empty())
        {
            return false;
        }
        bx::DefaultAllocator allocator;
        bimg::imageDecodeToRgba8(&allocator, pixels.data(), native.data(), data.width, data.height,
                                 data.width * 4, format);
    }
    else
    {
        TextureResourceCodec::initialize_transcoder();
        basist::basisu_transcoder decoder;
        const auto size = static_cast<std::uint32_t>(data.data.size());
        if (!decoder.start_transcoding(data.data.data(), size) ||
            !decoder.transcode_image_level(data.data.data(), size, 0, 0, pixels.data(),
                                           data.width * data.height,
                                           basist::transcoder_texture_format::cTFRGBA32))
        {
            return false;
        }
    }
    return true;
}
} // namespace engine::texture_storage
