#include "runtime/render/resources/gpu_texture.hpp"
#include "runtime/render/texture_upload.hpp"

#include "runtime/performance/function_profile.hpp"
#include "runtime/performance/profiling.hpp"
#include "runtime/resource/codecs/texture_resource_codec.hpp"
#include "runtime/resource/codecs/texture_chunks.hpp"
#include "runtime/resource/resource.hpp"

#include <basisu/transcoder/basisu_transcoder.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>
#include <utility>
#include <vector>

namespace engine::render_detail
{

TextureStagingPixels& TextureStagingPixels::operator=(TextureStagingPixels&& other) noexcept
{
    ENGINE_PROFILE_FUNCTION();
    if (this != &other)
    {
        // Release the old record before the vector move frees the old allocation.
        allocation_ = std::move(other.allocation_);
        bytes = std::move(other.bytes);
    }
    return *this;
}

void TextureStagingPixels::resize(std::size_t size)
{
    ENGINE_PROFILE_FUNCTION();
#if defined(ENGINE_ENABLE_MEMORY_PROFILING)
    if (size > bytes.capacity())
    {
        allocation_.reset();
        bytes.resize(size);
        allocation_.track(memory_profile::Pool::texture_prepare, bytes.data(), bytes.capacity());
        return;
    }
#endif
    bytes.resize(size);
}

GpuTexture::~GpuTexture() noexcept
{
    ENGINE_PROFILE_FUNCTION();
    release();
}

GpuTexture::GpuTexture(GpuTexture&& other) noexcept
    : resource(std::move(other.resource)),
      handle(std::exchange(other.handle, bgfx::TextureHandle{bgfx::kInvalidHandle})),
      sampler_flags(std::exchange(other.sampler_flags, 0)), memory(std::move(other.memory))
{
    ENGINE_PROFILE_FUNCTION();
}

GpuTexture& GpuTexture::operator=(GpuTexture&& other) noexcept
{
    ENGINE_PROFILE_FUNCTION();
    if (this != &other)
    {
        release();
        resource = std::move(other.resource);
        handle = std::exchange(other.handle, bgfx::TextureHandle{bgfx::kInvalidHandle});
        sampler_flags = std::exchange(other.sampler_flags, 0);
        memory = std::move(other.memory);
    }
    return *this;
}

namespace
{
bool block_format(bgfx::TextureFormat::Enum format) noexcept
{
    ENGINE_PROFILE_FUNCTION();
    return format == bgfx::TextureFormat::BC7 || format == bgfx::TextureFormat::ASTC4x4 ||
           format == bgfx::TextureFormat::ETC2A || format == bgfx::TextureFormat::ETC2;
}
std::size_t unit_bytes(bgfx::TextureFormat::Enum format) noexcept
{
    ENGINE_PROFILE_FUNCTION();
    if (format == bgfx::TextureFormat::ETC2 || format == bgfx::TextureFormat::RGBA16F)
    {
        return 8;
    }
    return block_format(format) ? 16 : 4;
}
basist::transcoder_texture_format transcode_format(bgfx::TextureFormat::Enum format)
{
    ENGINE_PROFILE_FUNCTION();
    using Target = basist::transcoder_texture_format;
    switch (format)
    {
    case bgfx::TextureFormat::BC7:
        return Target::cTFBC7_RGBA;
    case bgfx::TextureFormat::ASTC4x4:
        return Target::cTFASTC_4x4_RGBA;
    case bgfx::TextureFormat::ETC2A:
        return Target::cTFETC2_RGBA;
    case bgfx::TextureFormat::RGBA16F:
        return Target::cTFRGBA_HALF;
    default:
        return Target::cTFRGBA32;
    }
}
} // namespace

std::size_t texture_region_bytes(const TextureRegion& part, std::uint64_t offset,
                                 std::size_t maximum) noexcept
{
    ENGINE_PROFILE_FUNCTION();
    if (!part.data || part.mip >= part.data->mip_count)
    {
        return 0;
    }
    const auto block = block_format(part.format) ? 4U : 1U;
    const auto width = std::max(1U, part.data->width >> part.mip);
    const auto height = std::max(1U, part.data->height >> part.mip);
    const auto unit = unit_bytes(part.format);
    const std::size_t row = ((width + block - 1) / block) * unit;
    const std::size_t total = row * ((height + block - 1) / block);
    if (offset >= total || offset % unit != 0)
    {
        return 0;
    }
    const auto available = std::min<std::size_t>(maximum, total - offset);
    const auto column = static_cast<std::size_t>(offset % row);
    if (column != 0 || available < row)
    {
        return std::min(available, row - column) / unit * unit;
    }
    return available / row * row;
}

void TextureRegion::advance() noexcept
{
    byte_offset += bytes;
    bytes = texture_region_bytes(*this, byte_offset, SIZE_MAX);
    if (bytes != 0)
    {
        return;
    }
    byte_offset = 0;
    if (++face == (data->cube_map ? 6U : data->array_layers))
    {
        face = 0;
        ++mip;
    }
    bytes = texture_region_bytes(*this, 0, SIZE_MAX);
}

bool PreparedTexture::describe(ResourceLoader* loader, ResourceHandle source,
                               const bgfx::Caps& caps, std::size_t max_bytes)
{
    ENGINE_PROFILE_FUNCTION();
    PreparedTexture candidate;
    candidate.mip = mip;
    candidate.face = face;
    candidate.byte_offset = byte_offset;
    if (!candidate.resource.retain(loader, source))
    {
        return false;
    }
    candidate.data = candidate.resource.data<TextureResource>();
    const auto* data = candidate.data;
    if (!data || data->width == 0 || data->height == 0 || mip >= data->mip_count ||
        face >= (data->cube_map ? 6U : data->array_layers) ||
        data->width > caps.limits.maxTextureSize || data->height > caps.limits.maxTextureSize ||
        data->width > UINT16_MAX || data->height > UINT16_MAX || data->data.size() > UINT32_MAX)
    {
        return false;
    }
    const bool basis = data->encoding == schema::TextureEncoding::basis;
    if (!basis && data->encoding != schema::TextureEncoding::native)
    {
        return false;
    }
    using Format = bgfx::TextureFormat;
    basist::basisu_transcoder decoder;
    const auto encoded_size = static_cast<std::uint32_t>(data->data.size());
    const auto supported = [&](Format::Enum format)
    {
        ENGINE_PROFILE_FUNCTION_PROBE();
        const auto required =
            data->cube_map
                ? (data->srgb ? BGFX_CAPS_FORMAT_TEXTURE_CUBE_SRGB : BGFX_CAPS_FORMAT_TEXTURE_CUBE)
                : (data->srgb ? BGFX_CAPS_FORMAT_TEXTURE_2D_SRGB : BGFX_CAPS_FORMAT_TEXTURE_2D);
        return (caps.formats[format] & required) != 0 &&
               (!basis || basist::basis_is_format_supported(
                              transcode_format(format),
                              decoder.get_basis_tex_format(data->data.data(), encoded_size)));
    };
    auto requested = data->format;
    if (requested == schema::TextureFormat::auto_format)
    {
        if (!basis)
        {
            return false;
        }
        requested = supported(Format::BC7)       ? schema::TextureFormat::bc7
                    : supported(Format::ASTC4x4) ? schema::TextureFormat::astc4x4
                    : supported(Format::ETC2A)   ? schema::TextureFormat::etc2
                                                 : schema::TextureFormat::rgba8;
    }
    switch (requested)
    {
    case schema::TextureFormat::rgba8:
        candidate.format = Format::RGBA8;
        break;
    case schema::TextureFormat::bc7:
        candidate.format = Format::BC7;
        break;
    case schema::TextureFormat::astc4x4:
        candidate.format = Format::ASTC4x4;
        break;
    case schema::TextureFormat::etc2_rgb:
        candidate.format = Format::ETC2;
        break;
    case schema::TextureFormat::etc2:
        candidate.format = Format::ETC2A;
        break;
    case schema::TextureFormat::rgba16f:
        candidate.format = Format::RGBA16F;
        break;
    case schema::TextureFormat::rg16f:
        candidate.format = Format::RG16F;
        break;
    default:
        return false;
    }
    if (!supported(candidate.format))
    {
        return false;
    }
    candidate.flags = data->srgb ? BGFX_TEXTURE_SRGB : BGFX_TEXTURE_NONE;
    if (data->cube_map || candidate.format == Format::RGBA16F || candidate.format == Format::RG16F)
    {
        candidate.flags |= BGFX_SAMPLER_U_CLAMP | BGFX_SAMPLER_V_CLAMP | BGFX_SAMPLER_W_CLAMP;
    }
    if (basis)
    {
        if (face != 0 || byte_offset != 0)
        {
            return false;
        }
        candidate.bytes =
            texture_region_bytes(candidate, 0, std::numeric_limits<std::size_t>::max());
        if (candidate.bytes > max_bytes)
        {
            return false;
        }
    }
    else
    {
        candidate.bytes = texture_region_bytes(candidate, byte_offset, max_bytes);
    }
    if (candidate.bytes == 0 || candidate.bytes > UINT32_MAX)
    {
        return false;
    }
    *this = std::move(candidate);
    return true;
}

std::size_t PreparedTexture::batch_size(std::size_t available) noexcept
{
    initial_image = false;
    if (mip == 0 && face == 0 && byte_offset == 0 && !data->cube_map && data->array_layers == 1 &&
        data->encoding == schema::TextureEncoding::native)
    {
        // bgfx's raw single-layer 2D initializer takes one tightly packed, mip-major chain.
        std::size_t total = 0;
        for (std::size_t mip_index = 0; mip_index < data->subresources.size(); ++mip_index)
        {
            const auto& level = data->subresources[mip_index];
            if (level.mip() != mip_index || level.offset() != total ||
                level.size() > available - total)
            {
                break;
            }
            total += level.size();
            if (level.mip() + 1 == data->mip_count)
            {
                initial_image = true;
                return total;
            }
        }
    }

    constexpr std::size_t max_batch_bytes = 64 * 1024;
    const auto limit = std::min(available, max_batch_bytes);
    if (data->encoding != schema::TextureEncoding::native || byte_offset != 0 || bytes >= limit ||
        bytes != texture_region_bytes(*this, 0, SIZE_MAX))
    {
        return bytes;
    }
    std::size_t total = bytes;
    TextureRegion next = *this;
    next.advance();
    // Also bound descriptor visits for deep arrays of one-block levels.
    constexpr unsigned max_subresources = 64;
    for (unsigned count = 1; count < max_subresources && next.bytes && next.bytes <= limit - total;
         ++count)
    {
        total += next.bytes;
        next.advance();
    }
    return total;
}

bool PreparedTexture::prepare(std::size_t total_bytes)
{
    ENGINE_PROFILE_ZONE("Render.texturePrepare");
    auto& data_bytes = pixels.bytes;
    data_bytes.clear();
    view = {};
    if (!data || bytes == 0 || total_bytes < bytes)
    {
        return false;
    }
    pixels.resize(total_bytes);
    if (initial_image)
    {
        if (!texture_storage::read_native(*data, 0, data_bytes))
        {
            return false;
        }
        // bgfx reserves this raw data prefix for video decoder initialization.
        // Use ordinary mip updates when genuine texture bytes happen to share the prefix.
        if (data_bytes.size() >= 4 && std::memcmp(data_bytes.data(), "VDI", 4) == 0)
        {
            initial_image = false;
        }
    }
    else if (data->encoding == schema::TextureEncoding::native)
    {
        TextureRegion range = *this;
        std::span<std::uint8_t> remaining(data_bytes);
        while (!remaining.empty())
        {
            const auto found = std::ranges::find_if(data->subresources, [&](const auto& subresource)
            {
                return subresource.mip() == range.mip && subresource.face() == range.face;
            });
            if (range.bytes == 0 || range.bytes > remaining.size() ||
                found == data->subresources.end() || range.byte_offset > found->size() ||
                range.bytes > found->size() - range.byte_offset ||
                !texture_storage::read_native(*data, found->offset() + range.byte_offset,
                                              remaining.first(range.bytes)))
            {
                data_bytes.clear();
                return false;
            }
            remaining = remaining.subspan(range.bytes);
            if (!remaining.empty())
            {
                range.advance();
            }
        }
    }
    else if (data->encoding == schema::TextureEncoding::basis && total_bytes == bytes)
    {
        TextureResourceCodec::initialize_transcoder();
        basist::basisu_transcoder decoder;
        const auto size = static_cast<std::uint32_t>(data->data.size());
        if (!decoder.start_transcoding(data->data.data(), size) ||
            !decoder.transcode_image_level(data->data.data(), size, 0, mip, data_bytes.data(),
                                           static_cast<std::uint32_t>(bytes / unit_bytes(format)),
                                           transcode_format(format)))
        {
            data_bytes.clear();
            return false;
        }
    }
    else
    {
        data_bytes.clear();
        return false;
    }
    view = data_bytes;
    return true;
}

bool GpuTexture::create(PreparedTexture& prepared, GpuMemoryTracker* tracker,
                        SceneScopeId scope, std::uint64_t scene,
                        const std::shared_ptr<std::atomic_uint64_t>& queued_bytes)
{
    ENGINE_PROFILE_FUNCTION();
    release();
    const auto* data = prepared.data;
    if (!data ||
        !bgfx::isTextureValid(0, data->cube_map, static_cast<std::uint16_t>(data->array_layers),
                              prepared.format, prepared.flags) ||
        !resource.retain(prepared.resource))
    {
        return false;
    }
    const bgfx::Memory* initial = nullptr;
    if (prepared.initial_image)
    {
        if (!queued_bytes)
        {
            return false;
        }
        struct QueuedImage
        {
            TextureStagingPixels pixels;
            std::shared_ptr<std::atomic_uint64_t> reserved;
        };
        auto owner = std::make_unique<QueuedImage>(std::move(prepared.pixels), queued_bytes);
        const auto size = static_cast<std::uint32_t>(owner->pixels.bytes.size());
        initial = bgfx::makeRef(
            owner->pixels.bytes.data(), size,
            [](void*, void* storage)
            {
                std::unique_ptr<QueuedImage> image(static_cast<QueuedImage*>(storage));
                const auto bytes = image->pixels.bytes.size();
                auto reserved = std::move(image->reserved);
                image.reset();
                reserved->fetch_sub(bytes, std::memory_order_relaxed);
            },
            owner.get());
        if (!initial)
        {
            return false;
        }
        queued_bytes->fetch_add(size, std::memory_order_relaxed);
        owner.release();
        prepared.view = {};
    }
    handle =
        data->cube_map
            ? bgfx::createTextureCube(static_cast<std::uint16_t>(data->width), data->mip_count > 1,
                                      1, prepared.format, prepared.flags)
            : bgfx::createTexture2D(static_cast<std::uint16_t>(data->width),
                                    static_cast<std::uint16_t>(data->height), data->mip_count > 1,
                                    static_cast<std::uint16_t>(data->array_layers), prepared.format,
                                    prepared.flags, initial);
    if (!bgfx::isValid(handle))
    {
        release();
        return false;
    }
    sampler_flags = static_cast<std::uint32_t>(prepared.flags & BGFX_SAMPLER_BITS_MASK);
    if (tracker)
    {
        bgfx::TextureInfo info{};
        bgfx::calcTextureSize(info, static_cast<std::uint16_t>(data->width),
                              static_cast<std::uint16_t>(data->height), 1, data->cube_map,
                              data->mip_count > 1,
                              static_cast<std::uint16_t>(data->cube_map ? 1 : data->array_layers),
                              prepared.format);
        GpuMemoryEntry entry;
        entry.kind = GpuMemoryKind::texture;
        entry.guid = resource.get()->info().guid;
        entry.creation_scope = scope;
        entry.creation_scene = scene;
        entry.logical_bytes = info.storageSize;
        memory.track(tracker, std::move(entry));
    }
    return true;
}

bool GpuTexture::upload(const PreparedTexture& part)
{
    ENGINE_PROFILE_ZONE("Render.textureUpload");
    if (!bgfx::isValid(handle) || !part.data || resource.data<TextureResource>() != part.data ||
        part.face >= (part.data->cube_map ? 6U : part.data->array_layers) || part.bytes == 0 ||
        part.view.size() != part.bytes || part.bytes > UINT32_MAX ||
        texture_region_bytes(part, part.byte_offset, part.bytes) != part.bytes)
    {
        return false;
    }
    const auto block = block_format(part.format) ? 4U : 1U;
    const auto width = std::max(1U, part.data->width >> part.mip);
    const auto height = std::max(1U, part.data->height >> part.mip);
    const auto unit = unit_bytes(part.format);
    const auto columns = (width + block - 1) / block;
    const auto start = part.byte_offset / unit;
    const auto x = static_cast<std::uint16_t>((start % columns) * block);
    const auto y = static_cast<std::uint16_t>((start / columns) * block);
    const auto units = part.bytes / unit;
    const auto upload_width = static_cast<std::uint16_t>(
        std::min<std::uint64_t>(width - x, std::min<std::size_t>(units, columns) * block));
    const auto upload_height = static_cast<std::uint16_t>(
        std::min<std::size_t>(height - y, std::max<std::size_t>(1, units / columns) * block));
#if defined(ENGINE_ENABLE_MEMORY_PROFILING)
    using memory_profile::BackingAllocation;
    constexpr auto pool = memory_profile::Pool::texture_upload;
    auto* copy = BackingAllocation::allocate_block(pool, part.bytes);
    if (!copy)
    {
        return false;
    }
    std::memcpy(copy, part.view.data(), part.bytes);
    const auto* memory = bgfx::makeRef(
        copy, static_cast<std::uint32_t>(part.bytes),
        [](void* address, void*) { BackingAllocation::free_block(pool, address); });
    if (!memory)
    {
        BackingAllocation::free_block(pool, copy);
        return false;
    }
#else
    const auto* memory = bgfx::copy(part.view.data(), static_cast<std::uint32_t>(part.bytes));
#endif
    if (part.data->cube_map)
    {
        bgfx::updateTextureCube(handle, 0, static_cast<std::uint8_t>(part.face),
                                static_cast<std::uint8_t>(part.mip), x, y, upload_width,
                                upload_height, memory);
    }
    else
    {
        bgfx::updateTexture2D(handle, static_cast<std::uint16_t>(part.face),
                              static_cast<std::uint8_t>(part.mip), x, y, upload_width,
                              upload_height, memory);
    }
    return true;
}

void GpuTexture::release() noexcept
{
    ENGINE_PROFILE_FUNCTION();
    if (bgfx::isValid(handle))
    {
        bgfx::destroy(handle);
    }
    handle = BGFX_INVALID_HANDLE;
    memory.reset();
    resource.reset();
    sampler_flags = 0;
}

} // namespace engine::render_detail

namespace engine::render
{
bool upload_texture(ResourceLoader& loader, ResourceHandle resource, bgfx::TextureHandle& output)
{
    ENGINE_PROFILE_FUNCTION();
    if (bgfx::isValid(output))
    {
        return false;
    }
    const auto* caps = bgfx::getCaps();
    const TextureResource* source = nullptr;
    if (!caps || loader.get(resource, source) != ResourceError::none)
    {
        return false;
    }
    render_detail::GpuTexture candidate;
    const auto& data = source->data();
    for (std::uint32_t mip = 0; mip < data.mip_count; ++mip)
    {
        for (std::uint32_t face = 0; face < (data.cube_map ? 6U : data.array_layers); ++face)
        {
            render_detail::PreparedTexture prepared;
            prepared.mip = mip;
            prepared.face = face;
            if (!prepared.describe(&loader, resource, *caps,
                                   std::numeric_limits<std::size_t>::max()) ||
                !prepared.prepare(prepared.bytes) ||
                (!bgfx::isValid(candidate.handle) && !candidate.create(prepared)) ||
                !candidate.upload(prepared))
            {
                return false;
            }
        }
    }
    output = std::exchange(candidate.handle, bgfx::TextureHandle{bgfx::kInvalidHandle});
    return true;
}
} // namespace engine::render
