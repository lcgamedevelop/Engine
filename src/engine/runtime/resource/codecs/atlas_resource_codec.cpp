#include "runtime/resource/codecs/atlas_resource_codec.hpp"

#include "runtime/performance/profiling.hpp"
#include "runtime/resource/codecs/resource_decode.hpp"
#include "runtime/resource/types/texture_resource.hpp"

#include <algorithm>
#include <set>

namespace engine
{
const schema::AtlasRegionT* find_atlas_region(const schema::AtlasDataT& atlas,
                                              std::string_view key) noexcept
{
    const auto region = std::lower_bound(atlas.regions.begin(), atlas.regions.end(), key,
                                         [](const auto& candidate, std::string_view name)
                                         { return candidate->key < name; });
    return region != atlas.regions.end() && (*region)->key == key ? region->get() : nullptr;
}

schema::AssetKind AtlasResourceCodec::kind() const noexcept
{
    return schema::AssetKind::atlas;
}

bool AtlasResourceCodec::decode(const schema::AssetEntryT& entry, ByteView payload,
                                std::unique_ptr<Resource>& output, std::string& error) const
{
    ENGINE_PROFILE_FUNCTION();
    const auto validate = [](ByteView bytes, std::string& message)
    {
        return resource_decode_detail::verify_flatbuffer(bytes, schema::VerifyAtlasDataBuffer,
                                                         "Invalid atlas FlatBuffer", message);
    };
    return resource_decode_detail::decode_flatbuffer<ResourceType>(
        entry, payload, 64U * 1024U * 1024U, validate,
        [](const std::uint8_t* bytes) { return schema::UnPackAtlasData(bytes); }, output, error);
}

bool AtlasResourceCodec::validate_data(const Resource& resource, std::string& error) const
{
    ENGINE_PROFILE_FUNCTION();
    error.clear();
    const auto* atlas = resource_detail::data<ResourceType>(&resource);
    if (!atlas || atlas->schema_version != 1 || atlas->regions.empty() || atlas->pages.empty() ||
        atlas->pages.size() > atlas->regions.size() ||
        resource.info().dependencies.size() != atlas->pages.size() ||
        !resource.info().stream_dependencies.empty())
    {
        error = "Invalid atlas header or page dependencies";
        return false;
    }
    std::set<std::string_view> paths;
    std::vector<std::vector<bool>> used_layers(atlas->pages.size());
    std::size_t page_index = 0;
    for (const auto& page : atlas->pages)
    {
        if (!page || !valid_path(page->texture_path) ||
            page->texture_path.starts_with("builtin://") || !page->width || !page->height ||
            !paths.insert(page->texture_path).second)
        {
            error = "Invalid atlas page";
            return false;
        }
        if (page->kind == schema::AtlasPageKind::sprite && page->layers == 1)
        {
            used_layers[page_index].resize(1);
        }
        else if (page->kind == schema::AtlasPageKind::array && page->layers >= 2 &&
                 page->layers <= 256 && page->layers <= atlas->regions.size())
        {
            used_layers[page_index].resize(page->layers);
        }
        else
        {
            error = "Invalid atlas page kind or layer count";
            return false;
        }
        ++page_index;
    }
    std::string_view previous;
    for (const auto& region : atlas->regions)
    {
        if (!region || !valid_path(region->key) || region->key.starts_with("builtin://") ||
            region->key <= previous || region->page >= atlas->pages.size())
        {
            error = "Invalid atlas region identity or order";
            return false;
        }
        previous = region->key;
        const auto& page = *atlas->pages[region->page];
        if (!region->width || !region->height || region->width > page.width ||
            region->height > page.height || region->x > page.width - region->width ||
            region->y > page.height - region->height)
        {
            error = "Atlas region exceeds page bounds";
            return false;
        }
        auto& layers = used_layers[region->page];
        if (region->layer >= layers.size() ||
            (page.kind == schema::AtlasPageKind::array &&
             (region->x != 0 || region->y != 0 || region->width != page.width ||
              region->height != page.height || layers[region->layer])))
        {
            error = "Invalid or duplicate atlas array layer";
            return false;
        }
        layers[region->layer] = true;
    }
    if (std::ranges::any_of(used_layers, [](const auto& layers)
                            { return std::ranges::find(layers, false) != layers.end(); }))
    {
        error = "Atlas page or layer has no regions";
        return false;
    }
    return true;
}

bool AtlasResourceCodec::validate_dependencies(const Resource& resource, ResourceView dependencies,
                                               std::string& error) const
{
    ENGINE_PROFILE_FUNCTION();
    error.clear();
    const auto* atlas = resource_detail::data<ResourceType>(&resource);
    if (!atlas || dependencies.size() != atlas->pages.size())
    {
        error = "Missing atlas page dependencies";
        return false;
    }
    for (const auto& page : atlas->pages)
    {
        const auto* texture = page ? dependency(dependencies, page->texture_path) : nullptr;
        const auto* value = resource_detail::data<TextureResource>(texture);
        if (!value || texture->info().path != page->texture_path ||
            !declares(resource, texture->info().guid) || value->width != page->width ||
            value->height != page->height || value->cube_map ||
            value->array_layers != page->layers ||
            (page->kind == schema::AtlasPageKind::array &&
             value->encoding != schema::TextureEncoding::native))
        {
            error =
                "Atlas page requires its declared 2D texture with matching dimensions and layers";
            return false;
        }
    }
    return true;
}
} // namespace engine
