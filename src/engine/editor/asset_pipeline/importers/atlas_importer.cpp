#include "editor/asset_pipeline/importers/atlas_importer.hpp"

#include "editor/asset_pipeline/asset_io.hpp"
#include "editor/asset_pipeline/importer_utils.hpp"
#include "runtime/resource/codecs/texture_rgba8.hpp"
#include "runtime/utils/path_utils.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <fstream>
#include <optional>
#include <set>

namespace engine::editor::asset_pipeline
{
namespace
{
namespace fs = std::filesystem;
constexpr std::uint64_t atlas_payload_limit = 64ULL * 1024 * 1024 - 128 * 1024;

bool integer_option(const toml::table& table, const char* key, unsigned maximum, unsigned& result,
                    std::string& error)
{
    if (!table.contains(key))
    {
        return true;
    }
    const auto value = table[key].value<std::int64_t>();
    if (!table[key].is_integer() || !value || *value < 1 || *value > maximum)
    {
        error = "Invalid atlas option: " + std::string(key);
        return false;
    }
    result = static_cast<unsigned>(*value);
    return true;
}

bool collect_inputs(const fs::path& root, const toml::table& table, bool directories,
                    std::set<std::string>& images, std::string& error)
{
    const char* option = directories ? "directories" : "files";
    if (!table.contains(option))
    {
        return true;
    }
    const auto* paths = table[option].as_array();
    if (!paths)
    {
        error = "Atlas files and directories must be arrays";
        return false;
    }
    for (const auto& item : *paths)
    {
        auto name = item.value<std::string>();
        if (!name || !GuidMap::valid_path(*name) || name->find(':') != std::string::npos)
        {
            error = "Atlas binding requires a project-relative asset path";
            return false;
        }
        fs::path path = root;
        std::error_code ec;
        for (const auto& part : PathUtils::from_utf8(*name))
        {
            path /= part;
            if (fs::is_symlink(fs::symlink_status(path, ec)) || ec)
            {
                error = "Missing or symbolic atlas binding: " + *name;
                return false;
            }
        }
        if (!directories)
        {
            if (!fs::is_regular_file(path, ec) || ec || source_extension(path) != ".png")
            {
                error = "Atlas file must be a project PNG texture: " + *name;
                return false;
            }
            images.insert(*name);
            continue;
        }
        fs::recursive_directory_iterator it(path, ec), end;
        while (!ec && it != end)
        {
            const auto status = it->symlink_status(ec);
            if (fs::is_symlink(status))
            {
                error = "Atlas directory contains a symbolic link: " + generic_path(it->path());
                return false;
            }
            if (!ec && fs::is_regular_file(status) && source_extension(it->path()) == ".png")
            {
                images.insert(generic_path(it->path().lexically_relative(root)));
            }
            if (!ec)
            {
                it.increment(ec);
            }
        }
        if (ec)
        {
            error = "Cannot read atlas directory: " + *name;
            return false;
        }
    }
    return true;
}

bool image_size(const fs::path& path, schema::AtlasRegionT& region)
{
    std::array<std::uint8_t, 24> header{};
    std::ifstream file(path, std::ios::binary);
    constexpr std::array<std::uint8_t, 16> signature = {137, 80, 78, 71, 13,  10,  26,  10,
                                                        0,   0,  0,  13, 'I', 'H', 'D', 'R'};
    if (!file.read(reinterpret_cast<char*>(header.data()), header.size()) ||
        !std::equal(signature.begin(), signature.end(), header.begin()))
    {
        return false;
    }
    const auto u32 = [&](std::size_t offset)
    {
        return (std::uint32_t{header[offset]} << 24) | (std::uint32_t{header[offset + 1]} << 16) |
               (std::uint32_t{header[offset + 2]} << 8) | header[offset + 3];
    };
    region.width = u32(16);
    region.height = u32(20);
    return region.width && region.height;
}

std::string page_key(std::size_t index)
{
    return "pages/" + std::to_string(index);
}

struct ArrayGroup
{
    std::uint32_t width, height, levels;
    std::string format;
    bool srgb;
    auto operator<=>(const ArrayGroup&) const = default;
};

bool place_array_pages(schema::AtlasDataT& atlas, const std::set<std::string>& inputs,
                       const ImportAsset& asset, const fs::path& root, std::string& error)
{
    std::map<ArrayGroup, std::vector<schema::AtlasRegionT*>> groups;
    for (const auto& key : inputs)
    {
        auto region = std::make_unique<schema::AtlasRegionT>();
        region->key = key;
        const auto path = root / PathUtils::from_utf8(key);
        auto meta_path = path;
        meta_path += ".meta";
        toml::table meta;
        if (!image_size(path, *region) || region->width > 8192 || region->height > 8192)
        {
            error = "Invalid PNG array layer: " + key;
            return false;
        }
        if (!read_table(meta_path, meta, error) ||
            meta["texture"]["storage"].value_or(std::string{}) != "native")
        {
            error = "Array atlas requires native texture storage for " + key;
            return false;
        }
        const auto settings = meta["texture"];
        const auto levels = settings["mipmaps"].value_or(true)
                                ? std::bit_width(std::max(region->width, region->height))
                                : 1U;
        ArrayGroup group{region->width, region->height, levels,
                         settings["format"].value_or(std::string("auto")),
                         settings["srgb"].value_or(true)};
        groups[group].push_back(region.get());
        atlas.regions.push_back(std::move(region));
    }
    for (const auto& [group, regions] : groups)
    {
        std::uint64_t bytes = 0;
        for (unsigned mip = 0; mip < group.levels; ++mip)
        {
            const auto width = std::max(1U, group.width >> mip);
            const auto height = std::max(1U, group.height >> mip);
            // All native LDR block formats produced by TextureImporter occupy 16 bytes per block.
            bytes += group.format == "rgba8"
                         ? std::uint64_t{width} * height * 4
                         : std::uint64_t{(width + 3) / 4} * ((height + 3) / 4) * 16;
        }
        const auto capacity = std::min<std::uint64_t>(256, atlas_payload_limit / bytes);
        const auto total = regions.size();
        if (capacity < 2 || total < 2 || (capacity == 2 && total % 2 != 0))
        {
            error = "Array atlas requires at least two compatible layers per page within the "
                    "resource size limit: " +
                    regions.front()->key;
            return false;
        }
        const auto pages = (total + capacity - 1) / capacity;
        std::size_t first = 0;
        for (std::size_t i = 0; i < pages; ++i)
        {
            const auto count = total / pages + (i < total % pages);
            auto page = std::make_unique<schema::AtlasPageT>();
            page->kind = schema::AtlasPageKind::array;
            page->layers = static_cast<std::uint32_t>(count);
            page->width = group.width;
            page->height = group.height;
            page->texture_path = asset.path + "/" + page_key(atlas.pages.size());
            for (std::size_t layer = 0; layer < count; ++layer)
            {
                auto& region = *regions[first + layer];
                region.page = static_cast<std::uint32_t>(atlas.pages.size());
                region.layer = static_cast<std::uint32_t>(layer);
            }
            first += count;
            atlas.pages.push_back(std::move(page));
        }
    }
    return true;
}

bool place_regions(schema::AtlasDataT& atlas, const std::set<std::string>& inputs,
                   const ImportAsset& asset, const fs::path& root, unsigned limit, unsigned pad,
                   std::string& error)
{
    for (const auto& key : inputs)
    {
        auto region = std::make_unique<schema::AtlasRegionT>();
        region->key = key;
        if (!image_size(root / PathUtils::from_utf8(key), *region) || region->width > limit ||
            region->height > limit || region->width + 2 * pad > limit ||
            region->height + 2 * pad > limit)
        {
            error = "Invalid PNG or padded region exceeds atlas max_size: " + key;
            return false;
        }
        atlas.regions.push_back(std::move(region));
    }
    // Tallest first minimizes unused shelf height. Logical path breaks ties deterministically.
    std::sort(atlas.regions.begin(), atlas.regions.end(),
              [](const auto& a, const auto& b)
              {
                  if (a->height != b->height)
                  {
                      return a->height > b->height;
                  }
                  if (a->width != b->width)
                  {
                      return a->width > b->width;
                  }
                  return a->key < b->key;
              });
    // Leave room in the 64 MiB resource for ETEX metadata and the ERS2 envelope.
    constexpr auto max_pixels = atlas_payload_limit / 4;
    unsigned x = 0, y = 0, row_height = 0;
    for (const auto& region : atlas.regions)
    {
        const auto width = region->width + 2 * pad;
        const auto height = region->height + 2 * pad;
        if (x + width > limit)
        {
            x = 0;
            y += row_height;
            row_height = 0;
        }
        if (std::uint64_t{width} * height > max_pixels)
        {
            error = "Padded atlas region exceeds the resource size limit: " + region->key;
            return false;
        }
        const bool exceeds_payload =
            !atlas.pages.empty() && std::uint64_t{std::max(atlas.pages.back()->width, x + width)} *
                                            std::max(atlas.pages.back()->height, y + height) >
                                        max_pixels;
        if (atlas.pages.empty() || y + height > limit || exceeds_payload)
        {
            x = y = row_height = 0;
            auto page = std::make_unique<schema::AtlasPageT>();
            page->texture_path = asset.path + "/" + page_key(atlas.pages.size());
            atlas.pages.push_back(std::move(page));
        }
        region->page = static_cast<std::uint32_t>(atlas.pages.size() - 1);
        region->x = x + pad;
        region->y = y + pad;
        x += width;
        row_height = std::max(row_height, height);
        auto& page = *atlas.pages.back();
        page.width = std::max(page.width, x);
        page.height = std::max(page.height, y + height);
    }
    std::ranges::sort(atlas.regions, {}, [](const auto& r) -> const auto& { return r->key; });
    return true;
}

bool read_texture(const Guid& guid, const ImportContext& context, schema::TextureDataT& texture,
                  std::string& error)
{
    std::vector<std::byte> bytes;
    if (!read_generated_payload(guid, context, bytes, error))
    {
        return false;
    }
    flatbuffers::Verifier check(reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size());
    if (!schema::VerifyTextureDataBuffer(check))
    {
        error = "Invalid compiled atlas input texture: " + guid;
        return false;
    }
    schema::GetTextureData(bytes.data())->UnPackTo(&texture);
    return true;
}

bool render_page(const ImportAsset& asset, const ImportContext& context,
                 const schema::AtlasDataT& layout, unsigned padding, schema::TextureDataT& texture,
                 std::string& error)
{
    const auto page_it = std::ranges::find_if(layout.pages, [&](const auto& p)
                                              { return p->texture_path == asset.path; });
    if (page_it == layout.pages.end())
    {
        error = "Unknown atlas page: " + asset.path;
        return false;
    }
    const auto& page = **page_it;
    const auto index = static_cast<std::size_t>(page_it - layout.pages.begin());
    texture.path = asset.path;
    texture.schema_version = 3;
    texture.width = page.width;
    texture.height = page.height;
    texture.encoding = schema::TextureEncoding::native;
    texture.format = schema::TextureFormat::rgba8;
    texture.array_layers = page.layers;
    const bool array = page.kind == schema::AtlasPageKind::array;
    if (!array)
    {
        texture.data.resize(std::size_t{page.width} * page.height * 4);
        texture.subresources.emplace_back(0, 0, 0, texture.data.size());
    }
    bool first = true;
    for (const auto& region : layout.regions)
    {
        if (region->page != index)
        {
            continue;
        }
        Guid guid;
        schema::TextureDataT input;
        std::vector<std::uint8_t> pixels;
        if (!context.identities.path_to_guid(region->key, guid) ||
            !read_texture(guid, context, input, error) || input.width != region->width ||
            input.height != region->height ||
            (!array && !texture_storage::decode_rgba8(input, pixels)))
        {
            error = "Cannot decode compiled atlas input: " + region->key + ": " + error;
            return false;
        }
        if (!first && texture.srgb != input.srgb)
        {
            error = "Atlas source textures must share their color space: " + region->key;
            return false;
        }
        if (array)
        {
            if (input.encoding != schema::TextureEncoding::native || input.array_layers != 1 ||
                input.cube_map || !TextureResourceCodec::validate(input) ||
                (!first &&
                 (texture.format != input.format || texture.mip_count != input.mip_count)))
            {
                error = "Incompatible compiled texture in native array page: " + region->key;
                return false;
            }
            texture.srgb = input.srgb;
            texture.mip_count = input.mip_count;
            texture.format = input.format;
            std::vector<std::uint8_t> scratch;
            for (const auto& part : input.subresources)
            {
                const auto data = texture_storage::native_subresource(input, part, scratch);
                if (data.size() != part.size() || data.empty() ||
                    data.size() > atlas_payload_limit - texture.data.size())
                {
                    error = "Invalid native array layer bytes: " + region->key;
                    return false;
                }
                texture.subresources.emplace_back(part.mip(), region->layer, texture.data.size(),
                                                  data.size());
                texture.data.insert(texture.data.end(), data.begin(), data.end());
            }
            first = false;
            continue;
        }
        first = false;
        texture.srgb = input.srgb;
        const int border = static_cast<int>(padding);
        const int width = static_cast<int>(region->width),
                  height = static_cast<int>(region->height);
        for (int y = -border; y < height + border; ++y)
        {
            auto* dst = texture.data.data() +
                        (std::size_t{region->y + y} * page.width + region->x - padding) * 4;
            const auto* src = pixels.data() + std::size_t(std::clamp(y, 0, height - 1)) * width * 4;
            for (int x = -border; x < 0; ++x)
            {
                std::memcpy(dst, src, 4);
                dst += 4;
            }
            std::memcpy(dst, src, std::size_t(width) * 4);
            dst += std::size_t(width) * 4;
            for (int x = 0; x < border; ++x)
            {
                std::memcpy(dst, src + std::size_t(width - 1) * 4, 4);
                dst += 4;
            }
        }
    }
    return true;
}
} // namespace

schema::AssetKind AtlasImporter::kind() const noexcept
{
    return schema::AssetKind::atlas;
}

bool AtlasImporter::matches(const fs::path& path) const
{
    return source_extension(path) == ".atlas";
}

bool AtlasImporter::discover(const ImportAsset& asset, std::vector<ImportSubresource>& output,
                             std::string& error) const
{
    output.clear();
    layouts_.erase(asset.source);
    toml::table root;
    if (!read_table(asset.source, root, error))
    {
        return false;
    }
    const auto* table = root["atlas"].as_table();
    if (!table || root.size() != 1)
    {
        error = "Atlas descriptor requires an [atlas] table";
        return false;
    }
    for (const auto& [key, value] : *table)
    {
        if (key != "files" && key != "directories" && key != "max_size" && key != "padding" &&
            key != "mode")
        {
            error = "Unknown atlas setting: " + std::string(key.str());
            return false;
        }
    }
    auto assets = asset.source;
    for ([[maybe_unused]] const auto& segment : PathUtils::from_utf8(asset.path))
    {
        assets = assets.parent_path();
    }
    Layout layout;
    layout.atlas.schema_version = 1;
    unsigned limit = 2048;
    std::set<std::string> inputs;
    if (!integer_option(*table, "max_size", 4096, limit, error) ||
        !integer_option(*table, "padding", 16, layout.padding, error) ||
        !collect_inputs(assets, *table, false, inputs, error) ||
        !collect_inputs(assets, *table, true, inputs, error))
    {
        return false;
    }
    if (inputs.empty())
    {
        error = "Atlas has no matching PNG textures: " + asset.path;
        return false;
    }
    const auto mode = (*table)["mode"].value_or(std::string("sprite"));
    if ((table->contains("mode") && !(*table)["mode"].is_string()) ||
        (mode != "sprite" && mode != "array"))
    {
        error = "Atlas mode must be sprite or array";
        return false;
    }
    if (mode == "array" && (table->contains("padding") || table->contains("max_size")))
    {
        error = "Array atlas preserves native dimensions and does not accept padding or max_size";
        return false;
    }
    const bool placed =
        mode == "array"
            ? place_array_pages(layout.atlas, inputs, asset, assets, error)
            : place_regions(layout.atlas, inputs, asset, assets, limit, layout.padding, error);
    if (!placed)
    {
        return false;
    }
    for (std::size_t i = 0; i < layout.atlas.pages.size(); ++i)
    {
        output.push_back({page_key(i), schema::AssetKind::texture});
    }
    layouts_.emplace(asset.source, std::move(layout));
    return true;
}

bool AtlasImporter::inspect_batch(const ImportContext& context, std::string& fingerprint,
                                  std::string& error)
{
    std::set<fs::path> active;
    for (const auto* source : context.sources)
    {
        if (source->kind == kind())
        {
            active.insert(source->source);
        }
    }
    std::erase_if(layouts_, [&](const auto& entry) { return !active.contains(entry.first); });
    if (!schema_fingerprint({"runtime/atlas.fbs", "runtime/texture.fbs"}, fingerprint, error))
    {
        return false;
    }
    fingerprint += ":atlas-native-array-sprite-2";
    return true;
}

bool AtlasImporter::scan_dependencies(ImportAsset& asset, const ImportContext& context,
                                      std::string& error) const
{
    const auto description = layouts_.find(asset.source);
    if (description == layouts_.end())
    {
        error = "Atlas layout unavailable during dependency scan";
        return false;
    }
    const auto& atlas = description->second.atlas;
    std::optional<bool> color_space;
    asset.build_dependencies.clear();
    asset.runtime_dependencies.clear();
    for (const auto& region : atlas.regions)
    {
        if (asset.subresource_key.empty() &&
            atlas.pages.front()->kind == schema::AtlasPageKind::sprite)
        {
            auto source_meta = context.assets / PathUtils::from_utf8(region->key);
            source_meta += ".meta";
            toml::table meta;
            if (!read_table(source_meta, meta, error))
            {
                return false;
            }
            const bool srgb = meta["texture"]["srgb"].value_or(true);
            if (color_space && *color_space != srgb)
            {
                error = "Atlas source textures must share their color space: " + region->key;
                return false;
            }
            color_space = srgb;
        }
        Guid guid;
        if (!context.identities.path_to_guid(region->key, guid) ||
            !reference(guid, schema::AssetKind::texture, context, asset.build_dependencies, error))
        {
            error = "Missing atlas source texture: " + region->key;
            return false;
        }
    }
    if (asset.subresource_key.empty())
    {
        for (const auto& page : atlas.pages)
        {
            Guid guid;
            if (!context.identities.path_to_guid(page->texture_path, guid))
            {
                error = "Missing generated atlas page identity";
                return false;
            }
            asset.runtime_dependencies.push_back(guid);
        }
    }
    return true;
}

bool AtlasImporter::convert(const ImportAsset& asset, const ImportContext& context,
                            std::string& error) const
{
    const auto description = layouts_.find(asset.source);
    if (description == layouts_.end())
    {
        error = "Atlas layout unavailable during conversion";
        return false;
    }
    const auto& layout = description->second;
    flatbuffers::FlatBufferBuilder builder;
    if (asset.subresource_key.empty())
    {
        schema::FinishAtlasDataBuffer(builder, schema::AtlasData::Pack(builder, &layout.atlas));
    }
    else
    {
        schema::TextureDataT page;
        if (!render_page(asset, context, layout.atlas, layout.padding, page, error))
        {
            return false;
        }
        schema::FinishTextureDataBuffer(builder, schema::TextureData::Pack(builder, &page));
    }
    return write_bytes(context.output / asset.guid,
                       std::as_bytes(std::span(builder.GetBufferPointer(), builder.GetSize())),
                       error);
}
} // namespace engine::editor::asset_pipeline
