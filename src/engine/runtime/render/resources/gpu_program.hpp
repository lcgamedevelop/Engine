#pragma once

#include "runtime/performance/function_profile.hpp"

#include "runtime/render/resources/gpu_sampler.hpp"
#include "runtime/render/resources/gpu_texture.hpp"
#include "runtime/render/resources/gpu_uniform.hpp"
#include "runtime/render/resources/material_binding.hpp"
#include "runtime/schema/shader_generated.h"

#include <bgfx/bgfx.h>

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace engine
{
class Material;
}

namespace engine::render_detail
{

// 独占 shader、program 和材质绑定句柄；仅在渲染线程且 bgfx 存活时使用。
struct GpuProgram
{
    enum class MaterialPass : std::uint8_t
    {
        color = 1 << 0,
        pbr_opaque = 1 << 1,
        surface = 1 << 2,
        depth = 1 << 3,
        rvt = 1 << 4,
    };

    GpuProgram() = default;
    ~GpuProgram() noexcept;
    GpuProgram(const GpuProgram&) = delete;
    GpuProgram& operator=(const GpuProgram&) = delete;
    GpuProgram(GpuProgram&& other) noexcept;
    GpuProgram& operator=(GpuProgram&& other) noexcept;

    // 调用前释放旧句柄；失败后的部分初始化由 release 或析构清理。
    [[nodiscard]] bool create(const schema::ShaderDataT& shader);
    [[nodiscard]] bool prepare_material(const Material& material, const TextureTable& textures,
                                        MaterialBinding& output) const;
    [[nodiscard]] bool bind_material(const MaterialBinding& material,
                                     std::span<const bgfx::TextureHandle> frame_textures,
                                     bool max_anisotropy, MaterialPass pass) const;
    [[nodiscard]] bool supports_instancing() const noexcept
    {
        ENGINE_PROFILE_FUNCTION_PROBE();
        return bgfx::isValid(instanced_program);
    }
    void release() noexcept;

    std::string path;
    ResourceReference resource;
    schema::ShaderDataT definition;
    bgfx::ShaderHandle vertex_shader = BGFX_INVALID_HANDLE;
    bgfx::ShaderHandle fragment_shader = BGFX_INVALID_HANDLE;
    bgfx::ProgramHandle program = BGFX_INVALID_HANDLE;
    bgfx::ProgramHandle single_sun_program = BGFX_INVALID_HANDLE;
    bgfx::ProgramHandle instanced_single_sun_program = BGFX_INVALID_HANDLE;
    bgfx::ShaderHandle pbr_opaque_shader = BGFX_INVALID_HANDLE;
    bgfx::ProgramHandle pbr_opaque_program = BGFX_INVALID_HANDLE;
    bgfx::ProgramHandle instanced_pbr_opaque_program = BGFX_INVALID_HANDLE;
    bgfx::ProgramHandle pbr_standard_program = BGFX_INVALID_HANDLE;
    bgfx::ProgramHandle instanced_pbr_standard_program = BGFX_INVALID_HANDLE;
    bgfx::ProgramHandle pbr_forward_program = BGFX_INVALID_HANDLE;
    bgfx::ProgramHandle instanced_pbr_forward_program = BGFX_INVALID_HANDLE;
    bgfx::ShaderHandle surface_shader = BGFX_INVALID_HANDLE;
    bgfx::ProgramHandle surface_program = BGFX_INVALID_HANDLE;
    bgfx::ShaderHandle depth_shader = BGFX_INVALID_HANDLE;
    bgfx::ProgramHandle depth_program = BGFX_INVALID_HANDLE;
    bgfx::ProgramHandle instanced_depth_program = BGFX_INVALID_HANDLE;
    bgfx::ProgramHandle solid_depth_program = BGFX_INVALID_HANDLE;
    bgfx::ProgramHandle instanced_solid_depth_program = BGFX_INVALID_HANDLE;
    bgfx::ShaderHandle rvt_shader = BGFX_INVALID_HANDLE;
    bgfx::ProgramHandle rvt_program = BGFX_INVALID_HANDLE;
    bgfx::ShaderHandle instanced_vertex_shader = BGFX_INVALID_HANDLE;
    bgfx::ProgramHandle instanced_program = BGFX_INVALID_HANDLE;
    bgfx::ProgramHandle instanced_surface_program = BGFX_INVALID_HANDLE;
    std::vector<GpuUniform> uniforms;
    std::vector<GpuSampler> samplers;
};

} // namespace engine::render_detail
