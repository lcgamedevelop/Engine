#pragma once
#include "runtime/render/passes/shadow_frame.hpp"
#include "runtime/render/vsm/vsm_types.hpp"
#include "runtime/scene/camera.hpp"
#include <array>
#include <bgfx/bgfx.h>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace engine
{
class Camera;
class RenderSystem;
struct SceneCaptureRequest;
namespace render_detail
{
inline constexpr std::uint16_t instance_stride = 7 * 4 * sizeof(float);
class ClusteredLightingPass;
class RvtPass;
enum class SceneDrawMode : std::uint8_t
{
    depth,
    surface,
    opaque,
    transparent,
    capture
};

// A synchronous draw borrows this frame's camera and lighting, never scene ownership.
struct SceneDrawView
{
    RenderSystem* renderer = nullptr;
    Vec3 world_origin;
    const RvtPass* rvt = nullptr;
    VsmGpuBinding vsm;
    bgfx::ViewId id = 0;
    std::uint16_t width = 0, height = 0;
    const float* world = nullptr;
    const float* view = nullptr;
    const float* projection = nullptr;
    const float* culling_projection = nullptr;
    Camera visibility = {};
    // Stable camera/component identities keep hysteresis while temporary view ids are reused.
    std::array<std::uint64_t, 2> lod_observer{};
    const ClusteredLightingPass* cluster = nullptr;
    const ShadowFrame* shadow = nullptr;
    std::uint32_t shadow_light = UINT32_MAX;
    bool single_sun = false;
    std::array<std::array<float, 4>, 2> sun_light{};
    static constexpr std::size_t forward_light_capacity = 3;
    bool use_forward_lights = false;
    std::array<ClusterLight, forward_light_capacity> forward_lights{};
    float shadow_bias = 0;
    float inverse_shadow_size = 0;
    float near_clip = 0.1F;
    bool ambient_occlusion = false;
    bool reflection = false;
    bool frustum_culling_enabled = false;
    bool multisampling = false;
    bool opaque_depth_prepared = false;
    bool surface_writes_depth = false;
    bool max_anisotropy = false;
    const SceneCaptureRequest* capture = nullptr;
    std::array<bgfx::TextureHandle, 3> textures = {
        {BGFX_INVALID_HANDLE, BGFX_INVALID_HANDLE, BGFX_INVALID_HANDLE}};
};
struct RenderFrameData;
struct ViewDrawList;
struct DrawBatch;
[[nodiscard]] bool can_submit_opaque_depth(const RenderFrameData& frame_data,
                                           const ViewDrawList& list);
[[nodiscard]] bool prepare_draw_batches(const RenderFrameData& frame_data, const ViewDrawList& list,
                                        const SceneDrawView& draw, SceneDrawMode mode,
                                        std::vector<DrawBatch>& batches);
} // namespace render_detail
} // namespace engine
