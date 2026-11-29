#include "editor/asset_pipeline/importers/material_importer.hpp"
#include "runtime/performance/function_profile.hpp"
#include "runtime/performance/profiling.hpp"
#include "editor/asset_pipeline/importer_utils.hpp"
#include "editor/asset_pipeline/material_parameters.hpp"

#include "editor/asset_pipeline/asset_io.hpp"
#include "editor/asset_pipeline/toml_helpers.hpp"
#include "runtime/resource/builtin_resources.hpp"
#include "runtime/resource/resource_system.hpp"
#include "runtime/resource/types/atlas_resource.hpp"
#include "runtime/schema/material_generated.h"
#include "runtime/schema/mesh_generated.h"
#include "runtime/schema/shader_generated.h"
#include "runtime/utils/path_utils.hpp"

#include <flatbuffers/flatbuffers.h>
#include <flatbuffers/verifier.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace engine::editor::asset_pipeline
{
namespace
{
bool load_shader(const Guid& guid, const ImportContext& context,
                 std::unique_ptr<schema::ShaderDataT>& shader, std::string& error)
{
    ENGINE_PROFILE_FUNCTION();
    std::string path;
    if (!context.identities.guid_to_path(guid, path))
    {
        error = "shader identity is unavailable: " + guid;
        return false;
    }
    std::vector<std::byte> bytes;
    if (path.starts_with("builtin://"))
    {
        if (!builtin_resource_payload(guid, bytes))
        {
            error = "Builtin shader definition is unavailable: " + path;
            return false;
        }
    }
    else if (!read_generated_payload(guid, context, bytes, error))
    {
        return false;
    }
    flatbuffers::Verifier verifier(reinterpret_cast<const std::uint8_t*>(bytes.data()),
                                   bytes.size());
    if (!schema::VerifyShaderDataBuffer(verifier))
    {
        error = "shader dependency has invalid binary: " + path;
        return false;
    }
    shader.reset(schema::GetShaderData(bytes.data())->UnPack());
    return true;
}

bool bind_atlas_member(const toml::table& table, const ImportContext& context,
                       const schema::ShaderDataT& shader, const schema::ShaderSamplerT& sampler,
                       schema::MaterialDataT& material, schema::MaterialTextureT& texture,
                       std::set<std::string>& names, std::string& error)
{
    const auto atlas_guid = table["atlas"].value<std::string>();
    const auto key = table["member"].value<std::string>();
    if (!atlas_guid || !key || table.contains("texture") || sampler.array_layer_parameter.empty())
    {
        error = "Material atlas binding needs an array sampler, atlas GUID and member key";
        return false;
    }
    std::vector<std::byte> bytes;
    if (!read_generated_payload(*atlas_guid, context, bytes, error))
    {
        return false;
    }
    flatbuffers::Verifier verifier(reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size());
    if (!schema::VerifyAtlasDataBuffer(verifier))
    {
        error = "Invalid material atlas: " + *atlas_guid;
        return false;
    }
    auto atlas = schema::UnPackAtlasData(bytes.data());
    const auto* region = find_atlas_region(*atlas, *key);
    if (!region || region->page >= atlas->pages.size())
    {
        error = "Material atlas member not found: " + *key;
        return false;
    }
    const auto& page = *atlas->pages[region->page];
    if (page.kind != schema::AtlasPageKind::array || region->layer >= page.layers ||
        !context.identities.path_to_guid(page.texture_path, texture.texture_guid))
    {
        error = "Material atlas member requires a valid texture array page: " + *key;
        return false;
    }
    auto layer = std::make_unique<schema::MaterialParameterT>();
    layer->name = sampler.array_layer_parameter;
    schema::FloatValueT index;
    index.value = static_cast<float>(region->layer);
    layer->value.Set(index);
    const auto definition = std::ranges::find_if(shader.parameters, [&](const auto& item)
    {
        return item->name == layer->name;
    });
    if (!names.insert(layer->name).second || definition == shader.parameters.end() ||
        !(*definition)->exposed || !valid_parameter(**definition, layer->value))
    {
        error = "Material atlas layer parameter is invalid or already set: " + layer->name;
        return false;
    }
    material.parameters.push_back(std::move(layer));
    return true;
}
} // namespace

schema::AssetKind MaterialImporter::kind() const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    return schema::AssetKind::material;
}
bool MaterialImporter::matches(const std::filesystem::path& source) const
{
    ENGINE_PROFILE_FUNCTION();
    return source_extension(source) == ".material";
}
bool MaterialImporter::inspect_batch(const ImportContext&, std::string& fingerprint,
                                     std::string& error)
{
    ENGINE_PROFILE_FUNCTION();
    return schema_fingerprint({"runtime/material.fbs", "runtime/shader.fbs", "runtime/atlas.fbs"}, fingerprint, error);
}
bool MaterialImporter::convert(const ImportAsset& asset, const ImportContext& context,
                               std::string& error) const
{
    ENGINE_PROFILE_FUNCTION();
    toml::table table;
    if (!read_table(asset.source, table, error))
    {
        return false;
    }
    schema::MaterialDataT material;
    material.type_path = asset.path;
    if (table.contains("cull"))
    {
        const auto cull = table["cull"].value<std::string>();
        if (!cull || (*cull != "back" && *cull != "front" && *cull != "none"))
        {
            error = "material cull must be back, front or none";
            return false;
        }
        material.cull_mode = *cull == "back"    ? schema::CullMode::back
                             : *cull == "front" ? schema::CullMode::front
                                                : schema::CullMode::none;
    }
    if (table.contains("blend_mode"))
    {
        const auto blend = table["blend_mode"].value_exact<std::string>();
        if (!blend || (*blend != "opaque" && *blend != "alpha_blend" && *blend != "premultiplied"))
        {
            error = "material blend_mode must be opaque, alpha_blend or premultiplied";
            return false;
        }
        material.blend_mode = *blend == "opaque"        ? schema::BlendMode::opaque
                              : *blend == "alpha_blend" ? schema::BlendMode::alpha_blend
                                                        : schema::BlendMode::premultiplied;
    }
    material.shader_guid = table["shader"].value_or(std::string{});
    if (!context.identities.guid_to_path(material.shader_guid, material.shader_path))
    {
        error = "material shader reference is missing";
        return false;
    }
    std::unique_ptr<schema::ShaderDataT> shader;
    if (!load_shader(material.shader_guid, context, shader, error))
    {
        return false;
    }
    const auto* parameters = table["parameters"].as_array();
    if (table.contains("parameters") && parameters == nullptr)
    {
        error = "material parameters must be an array";
        return false;
    }
    std::set<std::string> names;
    if (parameters != nullptr)
    {
        for (const auto& item : *parameters)
        {
            const auto* parameter_table = item.as_table();
            if (parameter_table == nullptr)
            {
                error = "material parameter must be a table";
                return false;
            }
            auto parameter = std::make_unique<schema::MaterialParameterT>();
            parameter->name = (*parameter_table)["name"].value_or(std::string{});
            const auto definition =
                std::find_if(shader->parameters.begin(), shader->parameters.end(),
                             [&](const auto& value)
                             {
                                 ENGINE_PROFILE_FUNCTION_PROBE();
                                 return value->name == parameter->name;
                             });
            if (!names.insert(parameter->name).second || definition == shader->parameters.end() ||
                !(*definition)->exposed ||
                !value_union(*parameter_table, parameter->value, error) ||
                !valid_parameter(**definition, parameter->value))
            {
                if (error.empty())
                {
                    error = "material parameter is unknown, duplicated, hidden or out of range: " +
                            parameter->name;
                }
                return false;
            }
            material.parameters.push_back(std::move(parameter));
        }
    }
    if (table.contains("textures"))
    {
        const auto* textures = table["textures"].as_array();
        if (textures == nullptr)
        {
            error = "material textures must be an array";
            return false;
        }
        for (const auto& item : *textures)
        {
            const auto* texture_table = item.as_table();
            if (texture_table == nullptr)
            {
                error = "material texture must be a table";
                return false;
            }
            auto texture = std::make_unique<schema::MaterialTextureT>();
            texture->name = (*texture_table)["name"].value_or(std::string{});
            texture->texture_guid = (*texture_table)["texture"].value_or(std::string{});
            const auto definition =
                std::find_if(shader->samplers.begin(), shader->samplers.end(),
                             [&](const auto& value)
                             {
                                 ENGINE_PROFILE_FUNCTION_PROBE();
                                 return value->name == texture->name;
                             });
            std::vector<Guid> dependencies;
            if (!names.insert(texture->name).second || definition == shader->samplers.end() ||
                !(*definition)->exposed ||
                (*definition)->source != schema::ShaderTextureSource::resource ||
                ((texture_table->contains("atlas") || texture_table->contains("member")) &&
                 !bind_atlas_member(*texture_table, context, *shader, **definition, material,
                                    *texture, names, error)) ||
                !reference(texture->texture_guid, schema::AssetKind::texture, context, dependencies,
                           error) ||
                !context.identities.guid_to_path(texture->texture_guid, texture->texture_path))
            {
                if (error.empty())
                {
                    error = "material texture is unknown, duplicated, hidden or invalid: " +
                            texture->name;
                }
                return false;
            }
            material.textures.push_back(std::move(texture));
        }
    }
    flatbuffers::FlatBufferBuilder builder;
    schema::FinishMaterialDataBuffer(builder, schema::MaterialData::Pack(builder, &material));
    return write_bytes(context.output / asset.guid,
                       std::as_bytes(std::span(builder.GetBufferPointer(), builder.GetSize())),
                       error);
}

bool MaterialImporter::scan_dependencies(ImportAsset& asset, const ImportContext& context,
                                         std::string& error) const
{
    ENGINE_PROFILE_FUNCTION();
    asset.build_dependencies.clear();
    asset.runtime_dependencies.clear();
    toml::table table;
    if (!read_table(asset.source, table, error) ||
        !reference(table["shader"].value_or(std::string{}), schema::AssetKind::shader, context,
                   asset.build_dependencies, error))
    {
        return false;
    }
    if (table.contains("textures"))
    {
        const auto* textures = table["textures"].as_array();
        if (textures == nullptr)
        {
            error = "material textures must be an array";
            return false;
        }
        for (const auto& item : *textures)
        {
            const auto* texture = item.as_table();
            const bool atlas = texture && texture->contains("atlas");
            if (texture == nullptr || texture->contains("member") != atlas ||
                (atlas && texture->contains("texture")) ||
                !reference((*texture)[atlas ? "atlas" : "texture"].value_or(std::string{}),
                           atlas ? schema::AssetKind::atlas : schema::AssetKind::texture,
                           context, asset.build_dependencies, error))
            {
                if (error.empty())
                {
                    error = "material texture must be a table";
                }
                return false;
            }
        }
    }
    std::sort(asset.build_dependencies.begin(), asset.build_dependencies.end());
    asset.runtime_dependencies = asset.build_dependencies;
    return true;
}

bool MaterialImporter::finalize_dependencies(ImportAsset& asset, const ImportContext& context,
                                             std::string& error) const
{
    const bool has_atlas = std::ranges::any_of(asset.build_dependencies, [&](const auto& guid)
    {
        const auto found = context.kinds.find(guid);
        return found != context.kinds.end() && found->second == schema::AssetKind::atlas;
    });
    if (!has_atlas)
    {
        return true;
    }
    std::vector<std::byte> bytes;
    if (!read_generated_payload(asset.guid, context, bytes, error))
    {
        return false;
    }
    flatbuffers::Verifier verifier(reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size());
    if (!schema::VerifyMaterialDataBuffer(verifier))
    {
        error = "Invalid compiled material atlas bindings: " + asset.path;
        return false;
    }
    const auto data = schema::UnPackMaterialData(bytes.data());
    std::set<Guid> dependencies{data->shader_guid};
    for (const auto& binding : data->textures)
    {
        dependencies.insert(binding->texture_guid);
    }
    asset.runtime_dependencies.assign(dependencies.begin(), dependencies.end());
    return true;
}
} // namespace engine::editor::asset_pipeline
