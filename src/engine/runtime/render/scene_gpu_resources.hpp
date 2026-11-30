#pragma once

#include "runtime/performance/function_profile.hpp"

#include "runtime/render/gpu_readback.hpp"
#include "runtime/render/passes/ambient_occlusion_pass.hpp"
#include "runtime/render/passes/atmosphere_pass.hpp"
#include "runtime/render/passes/clustered_lighting_pass.hpp"
#include "runtime/render/passes/lighting_graph.hpp"
#include "runtime/render/passes/debug_draw_pass.hpp"
#include "runtime/render/passes/scene_graph.hpp"
#include "runtime/render/passes/hdr_post_process_pass.hpp"
#include "runtime/render/passes/planar_reflection_pass.hpp"
#include "runtime/render/passes/screen_space_reflection_pass.hpp"
#include "runtime/render/passes/shadow_pass.hpp"
#include "runtime/render/passes/skinning_pass.hpp"
#include "runtime/render/passes/surface_pass.hpp"
#include "runtime/render/render_submission.hpp"
#include "runtime/render/render_system.hpp"
#include "runtime/render/resources/gpu_mesh.hpp"
#include "runtime/render/resources/gpu_program.hpp"
#include "runtime/render/resources/gpu_texture.hpp"
#include "runtime/render/rvt/rvt_pass.hpp"
#include "runtime/render/scene_draw.hpp"

#include <array>
#include <atomic>
#include <compare>
#include <deque>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <vector>

namespace engine
{

enum class RenderPrepareStatus
{
    idle,
    preparing,
    ready,
    failed
};

struct RenderPrepareProgress
{
    std::uint64_t generation = 0;
    std::uint32_t resources_total = 0;
    std::uint32_t resources_ready = 0;
    std::uint64_t staging_bytes = 0;
    bool discovery_complete = false;
    std::uint32_t instances_total = 0, instances_ready = 0;
    std::uint32_t programs_total = 0, programs_ready = 0;
    std::uint32_t texture_jobs = 0;
    std::uint64_t decoded_blocks = 0, upload_bytes = 0, upload_total = 0;
};

class Scene;
class Resource;

namespace render_detail
{
struct RenderInstanceKey
{
    std::uint64_t world_epoch = 0;
    std::uint64_t entity = 0;
    std::uint64_t component_instance = 0;
    auto operator<=>(const RenderInstanceKey&) const = default;
};

struct TexturePrepareWork
{
    ResourceReference source;
    PreparedTexture part;
    std::future<bool> completion;
    std::uint64_t generation = 0;
    std::uint64_t reserved_bytes = 0;
    std::size_t batch_offset = 0;
    std::size_t uploaded = 0;
    std::uint32_t mip = 0;
    std::uint32_t face = 0;
    std::uint64_t byte_offset = 0;
    bool prepared = false;
};
} // namespace render_detail

// 独占当前场景GPU资源；由RenderSystem在bgfx关闭前释放，组件借用不跨帧保存。
struct RenderSystem::SceneGpuResources
{
    engine::FrameGraphPlan scene_preparation_plan;
    std::optional<render_detail::ScenePreparationKey> scene_preparation_key;
    engine::FrameGraphPlan main_scene_plan;
    std::optional<render_detail::SceneGraphKey> main_scene_key;
    std::vector<RenderViewStats> view_stats;
    render_detail::RenderFrameData frame_data;
    bool frame_complete = false;
    std::array<render_detail::ViewDrawList, 4> draw_lists;
    bool culling_applied = false;
    bool lod_applied = false;
    bool meshlet_bounds_limited = false;
    render_detail::AtmospherePass atmosphere;
    render_detail::DebugDrawPass debug_draw;
    std::map<std::pair<std::uint64_t, std::uint16_t>, std::size_t> selected_lods;
    std::map<std::pair<std::uint64_t, std::uint16_t>, std::uint64_t> selected_lod_revisions;
    std::uint32_t frame_time_stamp = UINT32_MAX;
    std::array<float, 4> frame_time{};
    bgfx::UniformHandle frame_time_uniform = BGFX_INVALID_HANDLE;
    std::vector<render_detail::GpuMesh> meshes;
    std::map<std::uint64_t, render_detail::GpuMesh> retained_meshes;
    std::map<render_detail::RenderInstanceKey, std::size_t> mesh_index;
    std::map<const Resource*, std::weak_ptr<render_detail::GpuGeometry>> geometries;
    render_detail::GpuGeometry::VertexPages static_vertex_pages;
    std::shared_ptr<render_detail::GpuGeometry::StaticIndexPool> static_indices =
        std::make_shared<render_detail::GpuGeometry::StaticIndexPool>();
    render_detail::SkinningPass skinning;
    render_detail::TextureTable textures;
    bgfx::UniformHandle normal_transform = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle camera_position = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle single_sun_light = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle light_direction = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle light_color = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle ambient = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle ambient_sky = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle ambient_equator = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle ambient_ground = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle fog_color = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle fog_range = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle tonemap = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle frame_inputs = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle frame_valid = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle planar_projection = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle lighting_params = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle probe_sh = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle lightmap_sampler = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle capture_mode = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle surface = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle shadow_matrices = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle shadow_rects = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle shadow_splits = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle shadow_params = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle shadow_settings = BGFX_INVALID_HANDLE;
    render_detail::RvtFallback rvt_fallback;
    bgfx::UniformHandle forward_lights_uniform = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle virtual_shadow_sampler = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle shadow_sampler = BGFX_INVALID_HANDLE;
    bgfx::TextureHandle shadow_fallback = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle ibl_params = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle ibl_irradiance_sampler = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle ibl_prefilter_sampler = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle ibl_lut_sampler = BGFX_INVALID_HANDLE;
    bgfx::TextureHandle ibl_cube_fallback = BGFX_INVALID_HANDLE;
    bgfx::TextureHandle ibl_lut_fallback = BGFX_INVALID_HANDLE;
    bgfx::ProgramHandle capture_sky_program = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle capture_inverse = BGFX_INVALID_HANDLE;
    bgfx::VertexBufferHandle capture_fullscreen = BGFX_INVALID_HANDLE;
    std::vector<SceneCaptureLightmap> capture_sources;
    bgfx::TextureHandle capture_color = BGFX_INVALID_HANDLE;
    bgfx::TextureHandle capture_specular = BGFX_INVALID_HANDLE;
    bgfx::TextureHandle capture_depth = BGFX_INVALID_HANDLE;
    bgfx::TextureHandle capture_readback = BGFX_INVALID_HANDLE;
    bgfx::FrameBufferHandle capture_framebuffer = BGFX_INVALID_HANDLE;
    std::vector<bgfx::TextureHandle> capture_lightmaps;
    std::vector<std::unique_ptr<render_detail::GpuGeometry>> capture_meshes;
    std::vector<float> capture_pixels;
    render_detail::GpuReadback capture_completion;
    std::uint16_t capture_width = 0, capture_height = 0;
    engine::FrameGraphPlan capture_plan;
    bool capture_pending = false;
    bool capture_prepared = false;
    bool capture_cancelled = false;
    bgfx::TextureHandle hdr_capture_readback = BGFX_INVALID_HANDLE;
    std::vector<std::uint16_t> hdr_capture_pixels;
    render_detail::GpuReadback hdr_capture_completion;
    std::uint16_t hdr_capture_width = 0, hdr_capture_height = 0;
    bool hdr_capture_pending = false;
    bgfx::UniformHandle ao_settings = BGFX_INVALID_HANDLE;
    bgfx::UniformHandle ao_sampler = BGFX_INVALID_HANDLE;
    std::unordered_map<const schema::ShaderDataT*, render_detail::GpuProgram> programs;

    struct PassTargets
    {
        std::array<render_detail::GpuTexture*, 3> ibl_textures{};
        std::uint64_t ibl_generation = 0;
        render_detail::ShadowPass shadow;
        std::array<render_detail::ClusteredLightingPass, 4> clusters;
        std::array<render_detail::LightingGraph, 4> lighting_graphs;
        std::array<render_detail::PlanarGraph, 2> planar_graphs;
        std::array<render_detail::PlanarReflectionPass, 2> planar;
        render_detail::SurfacePass surface_pass;
        render_detail::ScreenSpaceReflectionPass reflections;
        render_detail::AmbientOcclusionPass ambient_occlusion;
        render_detail::HdrPostProcessPass hdr_post_process;
        std::array<const Resource*, 3> ibl_sources{};
        std::uint64_t camera_instance = 0;
        std::vector<std::uint64_t> description;
        std::size_t stage = 0;
        bool ibl_dirty = true;
        std::vector<std::uint64_t> opaque_candidate, opaque_previous;
        std::optional<EnvironmentSettings> opaque_environment;
        bool opaque_valid = false;
    };
    std::map<std::uint64_t, std::unique_ptr<PassTargets>> pass_targets;
    PassTargets* selected_targets = nullptr;
    PassTargets& targets()
    {
        ENGINE_PROFILE_FUNCTION_PROBE();
        return *selected_targets;
    }
    const PassTargets& targets() const
    {
        ENGINE_PROFILE_FUNCTION_PROBE();
        return *selected_targets;
    }
    void select_targets(std::uint64_t scene)
    {
        ENGINE_PROFILE_FUNCTION_PROBE();
        auto& value = pass_targets[scene];
        if (!value)
        {
            value = std::make_unique<PassTargets>();
        }
        selected_targets = value.get();
    }
    SceneGpuResources() = default;
    ~SceneGpuResources() noexcept;
    SceneGpuResources(const SceneGpuResources&) = delete;
    SceneGpuResources& operator=(const SceneGpuResources&) = delete;
    SceneGpuResources(SceneGpuResources&&) = delete;
    SceneGpuResources& operator=(SceneGpuResources&&) = delete;

    [[nodiscard]] bool initialize();
    [[nodiscard]] bool collect_frame(WorldSystem& world, const Vec3& origin,
                                     render_detail::RenderFrameData& output);
    [[nodiscard]] bool collect_view(const render_detail::RenderFrameData& frame,
                                    const render_detail::SceneDrawView& view,
                                    render_detail::ViewDrawList& output);
    [[nodiscard]] bool prepare_lighting(
        const render_detail::RenderFrameData& frame_data, const RenderSettings& settings,
        const RenderConfig& config, render_detail::SceneDrawView& draw, const CameraSettings& lens,
        render_detail::ShadowFrame& frame, std::size_t cluster_index, bgfx::ViewId base,
        const SceneCaptureRequest* capture, const render_detail::VsmPageBatch* vsm);
    [[nodiscard]] bool draw_meshes(const render_detail::RenderFrameData& frame,
                                   render_detail::ViewDrawList& list,
                                   const RenderSettings& settings,
                                   const render_detail::SceneDrawView& view,
                                   render_detail::SceneDrawMode mode);
    [[nodiscard]] bool prepare_capture(const SceneCaptureRequest& request);
    void release_capture() noexcept;
    [[nodiscard]] bool draw_capture_sky(const SceneCaptureRequest& request,
                                        const RenderSettings& settings);
    void release() noexcept;
    [[nodiscard]] std::uint32_t resource_count() const noexcept;
    [[nodiscard]] bool collect_ibl(const Scene* scene, RenderPreparation& preparation);
};

struct RenderSystem::RenderPreparation
{
    std::uint64_t generation = 0;
    RenderPrepareStatus status = RenderPrepareStatus::idle;
    RenderPrepareProgress progress;
    std::string error;
    WorldSystem* observed_world = nullptr;
    std::uint64_t world_epoch = 0;
    std::vector<std::uint64_t> observers;
    std::vector<std::uint64_t> scenes;
    std::set<std::uint64_t> dirty_nodes;
    // A pending mesh waits on its first unresolved resource. The null bucket holds candidates.
    std::map<std::uint64_t, const Resource*> pending_materials;
    std::map<const Resource*, std::set<std::uint64_t>> material_waiters;
    bool discover = true;
    bool ibl_dirty = true;
    std::uint64_t staging_bytes = 0;
    // bgfx can consume an initial image after its originating scene is gone.
    std::shared_ptr<std::atomic_uint64_t> queued_image_bytes = std::make_shared<std::atomic_uint64_t>(0);

    [[nodiscard]] std::uint64_t reserved_staging_bytes() const noexcept
    {
        return staging_bytes + queued_image_bytes->load(std::memory_order_relaxed);
    }
    std::size_t active_jobs = 0;
    std::map<const Resource*, std::shared_ptr<render_detail::TexturePrepareWork>> textures;
    std::set<const Resource*> ready_textures;
    std::map<const Resource*, std::uint64_t> decoded_blocks, uploaded_bytes, upload_total;
    std::map<const Resource*, std::size_t> texture_users;
    std::map<const schema::ShaderDataT*, std::size_t> program_users;
    std::set<const Resource*> unused_textures;
    std::set<const schema::ShaderDataT*> unused_programs;
    std::set<const schema::ShaderDataT*> pending_programs;
    std::vector<std::shared_ptr<render_detail::TexturePrepareWork>> retired_work;
    std::vector<std::unique_ptr<SceneGpuResources>> retired_scenes;

    [[nodiscard]] bool request_texture(ResourceLoader* loader, ResourceHandle source);
    void queue_material(std::uint64_t node_id, const Resource* dependency);
    void remove_material(std::uint64_t node_id);
    void wake_materials(const Resource* dependency);
    void retain_texture(SceneGpuResources& resources, const Resource* source);
    void release_texture(SceneGpuResources& resources, const Resource* source);
    void detach_observers() noexcept;
};

} // namespace engine
