#include "runtime/scene/material.hpp"
#include "runtime/performance/function_profile.hpp"
#include "runtime/performance/profiling.hpp"

#include "runtime/scene/material_state.hpp"
#include "runtime/scene/mesh_renderer_runtime.hpp"

#include "runtime/scene/mesh_renderer.hpp"

#include "runtime/resource/codecs/material_value_utils.hpp"
#include "runtime/resource/types/material_resource.hpp"
#include "runtime/resource/types/shader_resource.hpp"
#include "runtime/resource/types/texture_resource.hpp"
#include "runtime/scene/resource_binding.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <initializer_list>
#include <limits>
#include <memory>
#include <utility>
#include <vector>

namespace engine
{
namespace
{

const schema::ShaderParameterT* find_definition(const ResourceReference& resource,
                                                std::string_view name,
                                                schema::MaterialValue value_type)
{
    ENGINE_PROFILE_FUNCTION();
    const schema::ShaderDataT* shader = resource ? resource.data<ShaderResource>() : nullptr;
    if (shader == nullptr)
    {
        return nullptr;
    }
    const auto iterator = std::find_if(shader->parameters.begin(), shader->parameters.end(),
                                       [name, value_type](const auto& parameter)
                                       {
                                           ENGINE_PROFILE_FUNCTION_PROBE();
                                           return parameter->exposed && parameter->name == name &&
                                                  parameter->default_value.type == value_type;
                                       });
    return iterator == shader->parameters.end() ? nullptr : iterator->get();
}

bool valid_values(const ResourceReference& resource, std::string_view name,
                  schema::MaterialValue value_type, std::initializer_list<double> values)
{
    ENGINE_PROFILE_FUNCTION();
    const auto* definition = find_definition(resource, name, value_type);
    return definition != nullptr &&
           std::all_of(values.begin(), values.end(),
                       [definition](double value)
                       {
                           ENGINE_PROFILE_FUNCTION_PROBE();
                           constexpr double maximum = std::numeric_limits<float>::max();
                           return std::isfinite(value) && value >= -maximum && value <= maximum &&
                                  (!definition->bounded ||
                                   (value >= definition->minimum && value <= definition->maximum));
                       });
}

schema::MaterialDataT shader_defaults(std::string_view type_path, const Resource& resource)
{
    ENGINE_PROFILE_FUNCTION();
    const auto& shader = *resource_detail::data<ShaderResource>(&resource);
    schema::MaterialDataT result;
    result.type_path = type_path;
    result.shader_path = shader.path;
    result.shader_guid = resource.info().guid;
    for (const auto& definition : shader.parameters)
    {
        if (!definition->exposed)
        {
            continue;
        }
        auto parameter = std::make_unique<schema::MaterialParameterT>();
        parameter->name = definition->name;
        parameter->value = definition->default_value;
        result.parameters.push_back(std::move(parameter));
    }
    return result;
}

const schema::ShaderSamplerT* find_sampler(const ResourceReference& shader, std::string_view name)
{
    ENGINE_PROFILE_FUNCTION();
    if (!shader || !shader.data<ShaderResource>())
    {
        return nullptr;
    }
    for (const auto& sampler : shader.data<ShaderResource>()->samplers)
    {
        if (sampler->name == name)
        {
            return sampler.get();
        }
    }
    return nullptr;
}

bool load_textures(const ResourceReference& shader, const ResourceReference* material,
                   schema::MaterialDataT& result,
                   std::map<std::string, ResourceReference, std::less<>>& textures)
{
    ENGINE_PROFILE_FUNCTION();
    const auto* definition = material ? material->data<MaterialResource>() : nullptr;
    const auto& owner = material ? *material : shader;
    for (const auto& sampler : shader.data<ShaderResource>()->samplers)
    {
        if (sampler->source != schema::ShaderTextureSource::resource)
        {
            continue;
        }
        std::string path = sampler->default_texture;
        if (definition && sampler->exposed)
        {
            for (const auto& binding : definition->textures)
            {
                if (binding->name == sampler->name)
                {
                    path = binding->texture_path;
                    break;
                }
            }
        }
        ResourceReference texture;
        if (!ecs_detail::acquire_dependency(owner.loader(), owner.handle(), path, texture) ||
            !texture.data<TextureResource>() || texture.data<TextureResource>()->cube_map ||
            !resource_codec_detail::valid_array_binding(*sampler, result,
                                                        texture.data<TextureResource>()->array_layers))
        {
            return false;
        }
        auto binding = std::make_unique<schema::MaterialTextureT>();
        binding->name = sampler->name;
        binding->texture_guid = texture->info().guid;
        binding->texture_path = path;
        result.textures.push_back(std::move(binding));
        textures.emplace(sampler->name, std::move(texture));
    }
    return true;
}

} // namespace

std::string MaterialState::type_path() const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    return data_.type_path;
}

std::string MaterialState::shader_path() const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    return data_.shader_path;
}

const schema::ShaderDataT* MaterialState::shader_data() const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    return shader_resource_ ? shader_resource_.data<ShaderResource>() : nullptr;
}

bool MaterialState::has_overrides() const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    const auto* material =
        material_resource_ ? material_resource_.data<MaterialResource>() : nullptr;
    const auto* shader = shader_data();
    if (material == nullptr || shader == nullptr || data_.type_path != material->type_path ||
        data_.shader_path != material->shader_path || shader->path != material->shader_path ||
        data_.cull_mode != material->cull_mode || data_.blend_mode != material->blend_mode)
    {
        return true;
    }

    std::size_t parameter_count = 0;
    for (const auto& definition : shader->parameters)
    {
        if (!definition)
        {
            return true;
        }
        if (!definition->exposed)
        {
            continue;
        }
        ++parameter_count;
        const auto source = std::find_if(material->parameters.begin(), material->parameters.end(),
                                         [&definition](const auto& item)
                                         {
                                             ENGINE_PROFILE_FUNCTION_PROBE();
                                             return item && item->name == definition->name;
                                         });
        const auto& expected =
            source == material->parameters.end() ? definition->default_value : (*source)->value;
        const auto* current = find_parameter(definition->name, expected.type);
        if (current == nullptr || expected.value == nullptr || current->value != expected)
        {
            return true;
        }
    }
    const auto resource_sampler_count = static_cast<std::size_t>(std::count_if(
        shader->samplers.begin(), shader->samplers.end(), [](const auto& sampler)
        {
            ENGINE_PROFILE_FUNCTION_PROBE();
            return sampler && sampler->source == schema::ShaderTextureSource::resource;
        }));
    if (parameter_count != data_.parameters.size() ||
        data_.textures.size() != resource_sampler_count ||
        textures_.size() != resource_sampler_count)
    {
        return true;
    }

    for (const auto& sampler : shader->samplers)
    {
        if (!sampler)
        {
            return true;
        }
        if (sampler->source != schema::ShaderTextureSource::resource)
        {
            continue;
        }
        std::string_view expected = sampler->default_texture;
        if (sampler->exposed)
        {
            const auto source = std::find_if(material->textures.begin(), material->textures.end(),
                                             [&sampler](const auto& item)
                                             {
                                                 ENGINE_PROFILE_FUNCTION_PROBE();
                                                 return item && item->name == sampler->name;
                                             });
            if (source != material->textures.end())
            {
                expected = (*source)->texture_path;
            }
        }
        const auto current =
            std::find_if(data_.textures.begin(), data_.textures.end(), [&sampler](const auto& item)
                         {
                ENGINE_PROFILE_FUNCTION_PROBE();
                return item && item->name == sampler->name;
            });
        const auto& resource = texture(sampler->name);
        if (current == data_.textures.end() || (*current)->texture_path != expected || !resource ||
            resource->info().path != expected)
        {
            return true;
        }
    }
    return false;
}

bool MaterialState::set_type(std::string_view path)
{
    ENGINE_PROFILE_FUNCTION();
    if (data_.type_path == path && material_resource_ && shader_resource_)
    {
        return true;
    }
    ResourceReference material;
    if (!ecs_detail::acquire_resource(owner_, path, material) || !material.data<MaterialResource>())
    {
        return false;
    }
    const auto* definition = material.data<MaterialResource>();
    ResourceReference shader;
    if (!shader.dependency(material.loader(), material.handle(), definition->shader_guid) ||
        !shader.data<ShaderResource>())
    {
        return false;
    }
    auto replacement = shader_defaults(definition->type_path, *shader);
    replacement.cull_mode = definition->cull_mode;
    replacement.blend_mode = definition->blend_mode;
    for (const auto& parameter : definition->parameters)
    {
        const auto destination =
            std::find_if(replacement.parameters.begin(), replacement.parameters.end(),
                         [&parameter](const auto& item)
                         {
                             ENGINE_PROFILE_FUNCTION_PROBE();
                             return item->name == parameter->name;
                         });
        if (destination == replacement.parameters.end())
        {
            return false;
        }
        (*destination)->value = parameter->value;
    }
    std::map<std::string, ResourceReference, std::less<>> textures;
    if (!load_textures(shader, &material, replacement, textures))
    {
        return false;
    }
    data_ = std::move(replacement);
    textures_ = std::move(textures);
    material_resource_ = std::move(material);
    shader_resource_ = std::move(shader);
    return true;
}

bool MaterialState::set_shader(std::string_view path)
{
    ENGINE_PROFILE_FUNCTION();
    if (!material_resource_)
    {
        return false;
    }
    if (data_.shader_path == path && shader_resource_)
    {
        return true;
    }
    ResourceReference shader;
    if (!ecs_detail::acquire_resource(owner_, path, shader) || !shader.data<ShaderResource>())
    {
        return false;
    }
    auto replacement = shader_defaults(data_.type_path, *shader);
    replacement.cull_mode = data_.cull_mode;
    replacement.blend_mode = data_.blend_mode;
    std::map<std::string, ResourceReference, std::less<>> textures;
    if (!load_textures(shader, nullptr, replacement, textures))
    {
        return false;
    }
    data_ = std::move(replacement);
    textures_ = std::move(textures);
    shader_resource_ = std::move(shader);
    return true;
}

schema::CullMode MaterialState::cull_mode() const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    return data_.cull_mode;
}

bool MaterialState::set_cull_mode(schema::CullMode mode) noexcept
{
    ENGINE_PROFILE_FUNCTION();
    if (mode != schema::CullMode::back && mode != schema::CullMode::front &&
        mode != schema::CullMode::none)
    {
        return false;
    }
    data_.cull_mode = mode;
    return true;
}

schema::BlendMode MaterialState::blend_mode() const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    return data_.blend_mode;
}

bool MaterialState::set_blend_mode(schema::BlendMode mode) noexcept
{
    ENGINE_PROFILE_FUNCTION();
    if (mode < schema::BlendMode::MIN || mode > schema::BlendMode::MAX)
    {
        return false;
    }
    const auto previous = data_.blend_mode;
    data_.blend_mode = mode;
    if (const auto* shader = shader_data();
        shader && !resource_codec_detail::valid_builtin_pbr_options(data_, *shader))
    {
        data_.blend_mode = previous;
        return false;
    }
    return true;
}

bool MaterialState::set_texture(std::string_view name, std::string_view path)
{
    ENGINE_PROFILE_FUNCTION();
    const auto* sampler = find_sampler(shader_resource_, name);
    ResourceReference replacement;
    if (!sampler || sampler->source != schema::ShaderTextureSource::resource || !sampler->exposed ||
        !ecs_detail::acquire_resource(owner_, path, replacement) ||
        !replacement.data<TextureResource>() || replacement.data<TextureResource>()->cube_map)
    {
        return false;
    }
    if (!resource_codec_detail::valid_array_binding(
            *sampler, data_, replacement.data<TextureResource>()->array_layers))
    {
        return false;
    }
    const auto current = textures_.find(name);
    const auto binding = std::find_if(data_.textures.begin(), data_.textures.end(),
                                      [name](const auto& item)
                                      {
                                          ENGINE_PROFILE_FUNCTION_PROBE();
                                          return item->name == name;
                                      });
    if (current == textures_.end() || binding == data_.textures.end())
    {
        return false;
    }
    (*binding)->texture_guid = replacement->info().guid;
    (*binding)->texture_path = path;
    current->second = std::move(replacement);
    return true;
}

bool MaterialState::get_texture(std::string_view name, std::string_view& output) const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    output = {};
    const auto* sampler = find_sampler(shader_resource_, name);
    const auto& resource = texture(name);
    if (!sampler || !sampler->exposed || !resource)
    {
        return false;
    }
    output = resource->info().path;
    return true;
}

const Resource* MaterialState::texture(std::string_view name) const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    const auto found = textures_.find(name);
    return found == textures_.end() ? nullptr : found->second.get();
}

ResourceHandle MaterialState::texture_handle(std::string_view name) const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    const auto found = textures_.find(name);
    return found == textures_.end() ? ResourceHandle{} : found->second.handle();
}

bool MaterialState::set_float(std::string_view name, float value) noexcept
{
    ENGINE_PROFILE_FUNCTION();
    auto* parameter = find_parameter(name, schema::MaterialValue::FloatValue);
    if (parameter == nullptr ||
        !valid_values(shader_resource_, name, schema::MaterialValue::FloatValue, {value}))
    {
        return false;
    }
    for (const auto& sampler : shader_data()->samplers)
    {
        if (sampler->array_layer_parameter == name)
        {
            const auto* image = resource_detail::data<TextureResource>(texture(sampler->name));
            if (!image || !resource_codec_detail::valid_array_layer(value, image->array_layers))
            {
                return false;
            }
        }
    }
    auto& destination = parameter->value.AsFloatValue()->value;
    const float previous = destination;
    destination = value;
    if (const auto* shader = shader_data();
        shader && !resource_codec_detail::valid_builtin_pbr_options(data_, *shader))
    {
        destination = previous;
        return false;
    }
    return true;
}

bool MaterialState::set_v2(std::string_view name, const Vec2& value) noexcept
{
    ENGINE_PROFILE_FUNCTION();
    auto* parameter = find_parameter(name, schema::MaterialValue::Vec2Value);
    if (parameter == nullptr ||
        !valid_values(shader_resource_, name, schema::MaterialValue::Vec2Value,
                      {value.x(), value.y()}))
    {
        return false;
    }
    parameter->value.AsVec2Value()->value = value;
    return true;
}

bool MaterialState::set_v3(std::string_view name, const Vec3& value) noexcept
{
    ENGINE_PROFILE_FUNCTION();
    auto* parameter = find_parameter(name, schema::MaterialValue::Vec3Value);
    if (parameter == nullptr ||
        !valid_values(shader_resource_, name, schema::MaterialValue::Vec3Value,
                      {value.x(), value.y(), value.z()}))
    {
        return false;
    }
    parameter->value.AsVec3Value()->value = value;
    return true;
}

bool MaterialState::set_v4(std::string_view name, const Vec4& value) noexcept
{
    ENGINE_PROFILE_FUNCTION();
    auto* parameter = find_parameter(name, schema::MaterialValue::Vec4Value);
    if (parameter == nullptr ||
        !valid_values(shader_resource_, name, schema::MaterialValue::Vec4Value,
                      {value.x(), value.y(), value.z(), value.w()}))
    {
        return false;
    }
    parameter->value.AsVec4Value()->value = value;
    return true;
}

bool MaterialState::get_float(std::string_view name, float& output) const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    output = 0.0F;
    const auto* parameter = find_parameter(name, schema::MaterialValue::FloatValue);
    if (parameter == nullptr)
    {
        return false;
    }
    const float value = parameter->value.AsFloatValue()->value;
    if (!valid_values(shader_resource_, name, schema::MaterialValue::FloatValue, {value}))
    {
        return false;
    }
    output = value;
    return true;
}

bool MaterialState::get_v2(std::string_view name, Vec2& output) const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    output = {};
    const auto* parameter = find_parameter(name, schema::MaterialValue::Vec2Value);
    if (parameter == nullptr)
    {
        return false;
    }
    const Vec2& value = parameter->value.AsVec2Value()->value;
    if (!valid_values(shader_resource_, name, schema::MaterialValue::Vec2Value,
                      {value.x(), value.y()}))
    {
        return false;
    }
    output = value;
    return true;
}

bool MaterialState::get_v3(std::string_view name, Vec3& output) const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    output = {};
    const auto* parameter = find_parameter(name, schema::MaterialValue::Vec3Value);
    if (parameter == nullptr)
    {
        return false;
    }
    const Vec3& value = parameter->value.AsVec3Value()->value;
    if (!valid_values(shader_resource_, name, schema::MaterialValue::Vec3Value,
                      {value.x(), value.y(), value.z()}))
    {
        return false;
    }
    output = value;
    return true;
}

bool MaterialState::get_v4(std::string_view name, Vec4& output) const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    output = {};
    const auto* parameter = find_parameter(name, schema::MaterialValue::Vec4Value);
    if (parameter == nullptr)
    {
        return false;
    }
    const Vec4& value = parameter->value.AsVec4Value()->value;
    if (!valid_values(shader_resource_, name, schema::MaterialValue::Vec4Value,
                      {value.x(), value.y(), value.z(), value.w()}))
    {
        return false;
    }
    output = value;
    return true;
}

schema::MaterialParameterT* MaterialState::find_parameter(std::string_view name,
                                                          schema::MaterialValue type) noexcept
{
    ENGINE_PROFILE_FUNCTION();
    return const_cast<schema::MaterialParameterT*>(std::as_const(*this).find_parameter(name, type));
}

const schema::MaterialParameterT*
MaterialState::find_parameter(std::string_view name, schema::MaterialValue type) const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    if (find_definition(shader_resource_, name, type) == nullptr)
    {
        return nullptr;
    }
    const auto iterator = std::find_if(data_.parameters.begin(), data_.parameters.end(),
                                       [name, type](const auto& parameter)
                                       {
                                           ENGINE_PROFILE_FUNCTION_PROBE();
                                           return parameter != nullptr && parameter->name == name &&
                                                  parameter->value.type == type &&
                                                  parameter->value.value != nullptr;
                                       });
    return iterator == data_.parameters.end() ? nullptr : iterator->get();
}

Material::Material(Component owner, std::size_t slot, std::uint64_t identity) noexcept
    : owner_(owner), slot_(slot), identity_(identity)
{
    ENGINE_PROFILE_FUNCTION();
}

MaterialState* Material::state() const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    if (!owner_.valid() || owner_.type() != MeshRenderer::component_type)
    {
        return nullptr;
    }
    auto* runtime = engine::ecs_detail::component_runtime(MeshRenderer(owner_));
    if (!runtime || slot_ >= runtime->materials_.size() ||
        runtime->materials_[slot_].identity != identity_)
    {
        return nullptr;
    }
    return &runtime->materials_[slot_];
}

bool Material::valid() const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    return state() != nullptr;
}

std::uint64_t Material::instance_id() const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    return valid() ? identity_ : 0;
}

std::string Material::type_path() const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    auto* material_state = state();
    if (!material_state)
    {
        return {};
    }
    return material_state->type_path();
}

std::string Material::shader_path() const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    auto* material_state = state();
    if (!material_state)
    {
        return {};
    }
    return material_state->shader_path();
}

ResourceHandle Material::shader() const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    const auto* material_state = state();
    return material_state ? material_state->shader_handle() : ResourceHandle{};
}

ResourceHandle Material::resource() const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    const auto* material_state = state();
    return material_state ? material_state->resource_handle() : ResourceHandle{};
}

const schema::ShaderDataT* Material::shader_data() const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    auto* material_state = state();
    if (!material_state)
    {
        return {};
    }
    return material_state->shader_data();
}

bool Material::has_overrides() const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    auto* material_state = state();
    if (!material_state)
    {
        return false;
    }
    return material_state->has_overrides();
}

bool Material::set_type(std::string_view path)
{
    ENGINE_PROFILE_FUNCTION();
    if (!MeshRenderer(owner_).writable())
    {
        return false;
    }
    auto* material_state = state();
    if (!material_state)
    {
        return false;
    }
    if (!material_state->set_type(path))
    {
        return false;
    }
    MeshRenderer(owner_).modified();
    return true;
}

bool Material::set_shader(std::string_view path)
{
    ENGINE_PROFILE_FUNCTION();
    if (!MeshRenderer(owner_).writable())
    {
        return false;
    }
    auto* material_state = state();
    if (!material_state)
    {
        return false;
    }
    if (!material_state->set_shader(path))
    {
        return false;
    }
    MeshRenderer(owner_).modified();
    return true;
}

schema::CullMode Material::cull_mode() const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    auto* material_state = state();
    if (!material_state)
    {
        return {};
    }
    return material_state->cull_mode();
}

bool Material::set_cull_mode(schema::CullMode mode) noexcept
{
    ENGINE_PROFILE_FUNCTION();
    if (!MeshRenderer(owner_).writable())
    {
        return false;
    }
    auto* material_state = state();
    if (!material_state)
    {
        return false;
    }
    if (!material_state->set_cull_mode(mode))
    {
        return false;
    }
    MeshRenderer(owner_).modified();
    return true;
}

schema::BlendMode Material::blend_mode() const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    auto* material_state = state();
    if (!material_state)
    {
        return {};
    }
    return material_state->blend_mode();
}

bool Material::set_blend_mode(schema::BlendMode mode) noexcept
{
    ENGINE_PROFILE_FUNCTION();
    if (!MeshRenderer(owner_).writable())
    {
        return false;
    }
    auto* material_state = state();
    if (!material_state)
    {
        return false;
    }
    if (!material_state->set_blend_mode(mode))
    {
        return false;
    }
    MeshRenderer(owner_).modified();
    return true;
}

bool Material::set_float(std::string_view name, float value) noexcept
{
    ENGINE_PROFILE_FUNCTION();
    if (!MeshRenderer(owner_).writable())
    {
        return false;
    }
    auto* material_state = state();
    if (!material_state)
    {
        return false;
    }
    if (!material_state->set_float(name, value))
    {
        return false;
    }
    MeshRenderer(owner_).modified();
    return true;
}

bool Material::set_v2(std::string_view name, const Vec2& value) noexcept
{
    ENGINE_PROFILE_FUNCTION();
    if (!MeshRenderer(owner_).writable())
    {
        return false;
    }
    auto* material_state = state();
    if (!material_state)
    {
        return false;
    }
    if (!material_state->set_v2(name, value))
    {
        return false;
    }
    MeshRenderer(owner_).modified();
    return true;
}

bool Material::set_v3(std::string_view name, const Vec3& value) noexcept
{
    ENGINE_PROFILE_FUNCTION();
    if (!MeshRenderer(owner_).writable())
    {
        return false;
    }
    auto* material_state = state();
    if (!material_state)
    {
        return false;
    }
    if (!material_state->set_v3(name, value))
    {
        return false;
    }
    MeshRenderer(owner_).modified();
    return true;
}

bool Material::set_v4(std::string_view name, const Vec4& value) noexcept
{
    ENGINE_PROFILE_FUNCTION();
    if (!MeshRenderer(owner_).writable())
    {
        return false;
    }
    auto* material_state = state();
    if (!material_state)
    {
        return false;
    }
    if (!material_state->set_v4(name, value))
    {
        return false;
    }
    MeshRenderer(owner_).modified();
    return true;
}

bool Material::set_texture(std::string_view name, std::string_view path)
{
    ENGINE_PROFILE_FUNCTION();
    if (!MeshRenderer(owner_).writable())
    {
        return false;
    }
    auto* material_state = state();
    if (!material_state)
    {
        return false;
    }
    if (!material_state->set_texture(name, path))
    {
        return false;
    }
    MeshRenderer(owner_).modified();
    return true;
}

bool Material::get_texture(std::string_view name, std::string_view& output) const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    output = {};
    auto* material_state = state();
    if (!material_state)
    {
        return false;
    }
    return material_state->get_texture(name, output);
}

ResourceHandle Material::texture(std::string_view name) const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    auto* material_state = state();
    if (!material_state)
    {
        return {};
    }
    return material_state->texture_handle(name);
}

bool Material::get_float(std::string_view name, float& output) const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    output = {};
    auto* material_state = state();
    if (!material_state)
    {
        return false;
    }
    return material_state->get_float(name, output);
}

bool Material::get_v2(std::string_view name, Vec2& output) const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    output = {};
    auto* material_state = state();
    if (!material_state)
    {
        return false;
    }
    return material_state->get_v2(name, output);
}

bool Material::get_v3(std::string_view name, Vec3& output) const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    output = {};
    auto* material_state = state();
    if (!material_state)
    {
        return false;
    }
    return material_state->get_v3(name, output);
}

bool Material::get_v4(std::string_view name, Vec4& output) const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    output = {};
    auto* material_state = state();
    if (!material_state)
    {
        return false;
    }
    return material_state->get_v4(name, output);
}
} // namespace engine
