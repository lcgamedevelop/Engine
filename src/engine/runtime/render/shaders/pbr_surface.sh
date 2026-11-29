// Shared surface evaluation adapted from bgfx 06-bump / 18-ibl and Ant PBR.
// Licenses: third_party/notices/bgfx.txt and ant.txt.
#ifndef ENGINE_PBR_SURFACE_SH
#define ENGINE_PBR_SURFACE_SH
#include <bgfx_shader.sh>
#include "material_helpers.sh"
#include "hex_tiling.sh"
SAMPLER2D(s_base_color, 0);
SAMPLER2D(s_normal, 1);
SAMPLER2D(s_orm, 2);
#if !defined(ENGINE_PBR_CAMERA_PASS)
SAMPLER2D(s_specular, 3);
#endif
#if defined(ENGINE_PBR_EMISSION_ARRAY)
SAMPLER2DARRAY(s_emission, 4);
uniform vec4 u_atlas_emission_layer;
#if !defined(ENGINE_PBR_PLAIN_UV)
vec4 emission_array_grad(vec2 uv, vec2 dx, vec2 dy)
{
    vec3 coord = vec3(uv, u_atlas_emission_layer.x);
#if BGFX_SHADER_LANGUAGE_GLSL
    return textureGrad(s_emission, coord, dx, dy);
#else
    return s_emission.m_texture.SampleGrad(s_emission.m_sampler, coord, dx, dy);
#endif
}
#endif
#else
SAMPLER2D(s_emission, 4);
#endif
uniform vec4 u_base_color;
// x: metallic, y: roughness, z: lighting (0 PBR, 1 unlit, 2 Blinn-Phong), w: alpha cutoff.
uniform vec4 u_material;
// x: back faces can be visible, y: blend mode (0 opaque, 1 alpha, 2 premultiplied).
uniform vec4 u_surface;
// rgb: specular reflectance multiplier, w: specular workflow enabled.
uniform vec4 u_specular;
// x: smoothness source (0 specular alpha * smoothness, 1 base alpha), y: direct highlights.
uniform vec4 u_specular_options;
uniform vec4 u_emission;
// x: smoothness multiplier, y: normal scale, z: fog influence, w: reserved.
uniform vec4 u_surface_parameters;
// xy: scale, zw: offset, shared by every surface texture and shadow coverage.
uniform vec4 u_uv_transform;
// x: opt-in (0/1), y: random rotation strength, z: contrast.
uniform vec4 u_hex_tiling;

// Perspective rays converge at the eye; orthographic rays are parallel to the
// camera's +Z axis in view space. Use the active view, including mirrored views.
bool pbr_orthographic_view()
{
    return abs(mul(u_proj, vec4(0.0, 0.0, 0.0, 1.0)).w) > 0.5;
}

vec3 pbr_view_direction(vec3 camera_position, vec3 world_position)
{
    vec3 direction = pbr_orthographic_view()
        ? mul(u_invView, vec4(0.0, 0.0, 1.0, 0.0)).xyz
        : camera_position - world_position;
    return direction / max(length(direction), 0.0001);
}

#include "pbr_surface_types.sh"

PbrSurface sample_pbr_surface(vec2 texcoord, vec4 vertex_color, vec3 world_normal,
                              vec4 world_tangent, vec3 view_direction)
{
    // sRGB decode happens in the texture sampler; normal and ORM are linear data.
    vec2 uv = texcoord * u_uv_transform.xy + u_uv_transform.zw;
    vec4 base_texture;
    vec3 sampled_normal;
    vec3 orm;
#if !defined(ENGINE_PBR_CAMERA_PASS)
    vec4 specular_texture;
#endif
    vec3 emission_texture;
#if !defined(ENGINE_PBR_PLAIN_UV)
    if (u_hex_tiling.x > 0.5)
    {
        HexTilingContext tile = hextile_context(uv, u_hex_tiling.y, u_hex_tiling.z,
                                                s_base_color, base_texture);
        sampled_normal = hextile_normal(s_normal, tile);
        orm = hextile_texture(s_orm, tile).rgb;
#if !defined(ENGINE_PBR_CAMERA_PASS)
        specular_texture = hextile_texture(s_specular, tile);
#endif
#if defined(ENGINE_PBR_EMISSION_ARRAY)
        vec4 e1 = emission_array_grad(tile.uv1, mul(tile.dx, tile.rot1), mul(tile.dy, tile.rot1));
        vec4 e2 = emission_array_grad(tile.uv2, mul(tile.dx, tile.rot2), mul(tile.dy, tile.rot2));
        vec4 e3 = emission_array_grad(tile.uv3, mul(tile.dx, tile.rot3), mul(tile.dy, tile.rot3));
        emission_texture = (tile.weights.x * e1 + tile.weights.y * e2 + tile.weights.z * e3).rgb;
#else
        emission_texture = hextile_texture(s_emission, tile).rgb;
#endif
    }
    else
#endif
    {
        base_texture = texture2D(s_base_color, uv);
        sampled_normal = texture2D(s_normal, uv).xyz * 2.0 - 1.0;
        orm = texture2D(s_orm, uv).rgb;
#if !defined(ENGINE_PBR_CAMERA_PASS)
        specular_texture = texture2D(s_specular, uv);
#endif
#if defined(ENGINE_PBR_EMISSION_ARRAY)
        emission_texture = texture2DArray(s_emission, vec3(uv, u_atlas_emission_layer.x)).rgb;
#else
        emission_texture = texture2D(s_emission, uv).rgb;
#endif
    }
    vec4 base_sample = base_texture * u_base_color;
    vec4 base_color = base_sample * vertex_color;
    apply_alpha_cutoff(base_color.a, u_material.w);
    vec3 normal = normalize(world_normal);
    vec3 tangent = normalize(world_tangent.xyz - normal * dot(normal, world_tangent.xyz));
    vec3 bitangent = cross(normal, tangent) * world_tangent.w;
    // Tangent-space sampling follows bgfx 06-bump; use full XYZ normal maps.
    sampled_normal.xy *= u_surface_parameters.y;
    float normal_length = length(sampled_normal);
    sampled_normal = normal_length > 0.0001 ? sampled_normal / normal_length : vec3(0.0, 0.0, 1.0);
    normal = normalize(tangent * sampled_normal.x + bitangent * sampled_normal.y + normal * sampled_normal.z);
    float metallic = saturate(u_material.x * orm.b);
    float roughness = max(u_material.y * orm.g, 0.045);
    vec3 specular_color = mix(vec3_splat(0.04), base_color.rgb, metallic);
    float diffuse_weight = 1.0 - metallic;
    float smoothness = saturate(u_surface_parameters.x);
#if !defined(ENGINE_PBR_CAMERA_PASS)
    if (u_specular.w > 0.5 || ENGINE_PBR_LIGHTING_MODE > 1.5)
    {
        vec4 specular_sample = specular_texture;
        specular_color = saturate(u_specular.rgb * specular_sample.rgb);
        smoothness = saturate(u_specular_options.x > 0.5 ? base_sample.a
                                                       : smoothness * specular_sample.a);
        roughness = max(1.0 - smoothness, 0.045);
        diffuse_weight = 1.0 - max(max(specular_color.r, specular_color.g), specular_color.b);
    }
#endif

    if (u_surface.x > 0.5 && dot(world_normal, view_direction) < 0.0)
    {
        normal = -normal;
    }
    PbrSurface result;
    result.base_color = base_color;
    result.normal = normal;
    result.specular_color = specular_color;
    result.emission = emission_texture * u_emission.rgb;
    result.metallic = metallic;
    result.roughness = roughness;
    result.diffuse_weight = diffuse_weight;
    result.smoothness = smoothness;
    result.occlusion = orm.r;
    return result;
}
#endif
