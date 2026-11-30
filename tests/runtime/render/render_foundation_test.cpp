#include "animation_fixture.hpp"
#include "resource_services.hpp"
#include "scene_snapshot.hpp"

#include "resource_fixture.hpp"

#if defined(ENGINE_TEST_RESOURCE_GRAPH)
#include "plugins/runtime/resource_graph/resource_graph_system.hpp"
#endif

#include "runtime/engine_config.hpp"
#include "runtime/render/passes/ambient_occlusion_graph.hpp"
#include "runtime/render/passes/hdr_graph.hpp"
#include "runtime/render/passes/meshlet_graph.hpp"
#include "runtime/render/passes/output_graph.hpp"
#include "runtime/render/passes/ssr_graph.hpp"
#include "runtime/render/passes/scene_graph.hpp"
#include "runtime/render/render_constants.hpp"
#include "runtime/render/render_submission.hpp"
#include "runtime/render/render_system.hpp"
#include "runtime/render/render_view_order.hpp"
#include "runtime/render/rvt/virtual_texture_cache.hpp"
#include "runtime/render/vsm/virtual_shadow_cache.hpp"
#include "runtime/render/vsm/virtual_shadow_graph.hpp"
#include "runtime/scene/camera.hpp"
#include "runtime/scene/environment_component.hpp"
#include "runtime/scene/light.hpp"
#include "runtime/scene/mesh_renderer.hpp"
#include "runtime/scene/post_process_component.hpp"
#include "runtime/scene/scene.hpp"
#include "runtime/utils/mesh_utils.hpp"
#include "runtime/window/window_system.hpp"
#include "runtime/world/world_system.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <initializer_list>
#include <limits>

namespace
{

bool expect(bool value, const char* message)
{
    if (!value)
    {
        std::fprintf(stderr, "render foundation test: %s\n", message);
    }
    return value;
}

// Contiguous ID ranges in the scene order before graph integration. Includes unused slots.
bool check_complete_view_order(std::span<const engine::FramePassId> scene_view_order)
{
    constexpr bgfx::ViewId ranges[][2] = {
        {0, 2},     {215, 231}, {3, 32},    {34, 34},   {33, 33},   {35, 71},
        {73, 73},   {72, 72},   {74, 78},   {80, 111},  {212, 213}, {192, 199},
        {204, 211}, {191, 191}, {190, 190}, {112, 112}, {79, 79},   {113, 189},
        {200, 201}, {214, 214}, {202, 203}, {232, 255}};
    std::size_t position = 0;
    for (const auto& [first, last] : ranges)
    {
        for (auto id = first; id <= last; ++id)
        {
            if (position == scene_view_order.size() || scene_view_order[position++] != id)
            {
                return false;
            }
        }
    }
    return position == scene_view_order.size();
}

bool check_rvt_page_publication()
{
    using namespace engine;
    using namespace engine::render_detail;
    schema::RvtSettingsT settings;
    settings.enabled = true;
    settings.virtual_resolution = 256;
    settings.page_size = 32;
    settings.physical_pages = 16;
    settings.pages_per_frame = 8;
    settings.bounds = {{0, 0, 0}, {8, 1, 8}};
    VirtualTextureCache cache;
    if (!cache.configure(settings))
    {
        return false;
    }
    // Fill the cache across different views so that reserving a new slot requires eviction.
    for (unsigned frame = 0; frame < 26; ++frame)
    {
        cache.begin_frame(1, frame * 4 + 1);
        const double x = (frame % 8) + .5, z = (frame / 8) + .5;
        if (!cache.request({{{x, 0, z}, {x, 1, z}}, 0, frame}) ||
            cache.prepare({}) == SceneWorkState::failed)
        {
            return false;
        }
        const auto& batch = cache.batch();
        for (const auto& page : batch.pages)
        {
            const auto old = std::ranges::find_if(cache.pages(), [&](const auto& entry)
                                                  { return entry.second.slot == page.slot; });
            if (old != cache.pages().end())
            {
                const auto old_key = old->first;
                if (!expect(!cache.publish(batch), "an unencoded reservation cannot publish") ||
                    !expect(cache.pages().contains(old_key),
                            "the previous RVT mapping survives reservation"))
                {
                    return false;
                }
                for (const auto& candidate : batch.pages)
                {
                    if (!cache.begin_page_write(candidate))
                    {
                        return false;
                    }
                }
                if (!expect(!cache.pages().contains(old_key) && cache.publish(batch),
                            "an encoded tile replaces its old mapping"))
                {
                    return false;
                }
                cache.finish_frame(false);
                return expect(!cache.pages().contains(old_key) && !cache.pages().contains(page.key),
                              "a failed frame leaves overwritten and candidate mappings invalid");
            }
        }
        for (const auto& page : batch.pages)
        {
            if (!cache.begin_page_write(page))
            {
                return false;
            }
        }
        if (!cache.publish(batch))
        {
            return false;
        }
        cache.finish_frame(true);
    }
    return expect(false, "the RVT fixture must exercise a resident slot replacement");
}

bool check_hdr_view_order()
{
    using namespace engine;
    using namespace engine::render_detail;
    // Zero-based positions in the existing batch: scene debug, three HDR slots, HDR readback.
    constexpr std::size_t first_hdr = 172;
    FrameGraphPlan device;
    FramePlanError device_error;
    if (!expect(!compile_device_views(device, 255, device_error) && device_error.reason,
                "insufficient GPU Views fails before submission") ||
        !expect(compile_device_views(device, 256, device_error),
                "the reserved GPU View graph compiles"))
    {
        return false;
    }
    const auto scene_view_order = device.passes();
    if (!expect(check_complete_view_order(scene_view_order),
                "all 256 device Views match the complete pre-graph batch") ||
        !expect(scene_view_order[first_hdr - 1] == debug_view &&
                scene_view_order[first_hdr + 3] == hdr_capture_view,
                "debug and capture surround the original HDR slice"))
    {
        return false;
    }
    RenderGraph graph;
    FrameBindings bindings;
    bindings.textures = {10, 11, 12, 13, 14};
    GraphError error;
    for (const bool bloom : {false, true})
    {
        if (!expect(graph.begin({160, 90, 256, 4}) &&
                        graph.compile(declare_hdr_graph(bloom), bindings, error),
                    "compile the HDR slice inside the complete scene batch"))
        {
            return false;
        }
        const auto passes = graph.plan().passes();
        const auto expected_count = bloom ? 3U : 1U;
        if (!expect(passes.size() == expected_count, "HDR consumes its expected view count"))
        {
            return false;
        }
        const auto first = bloom ? first_hdr : first_hdr + 2;
        for (std::size_t i = 0; i < passes.size(); ++i)
        {
            if (!expect(passes[i].view == scene_view_order[first + i],
                        "the compiled HDR segment uses its original physical view"))
            {
                return false;
            }
        }
    }
    return true;
}

// Verify actual execution as well as the planned order. A failed encoder must not call the
// following segment, and a successful zero-pass frame must not enter the callback.
bool execute_order(engine::FrameGraphPlan& plan,
                   std::initializer_list<engine::FramePassId> expected)
{
    using namespace engine;
    using namespace engine::render_detail;
    FramePlanError error;
    auto next = expected.begin();
    const auto submit = [&](FramePassId pass) { return next != expected.end() && *next++ == pass; };
    return std::ranges::equal(plan.passes(), expected) && plan.perform(submit, error) &&
           next == expected.end();
}

bool check_frame_graph()
{
    using namespace engine;
    using namespace engine::render_detail;
    constexpr std::array<FrameResourceId, 2> pair{2, 3}, roots{4, 5};
    constexpr std::array<FrameResourceId, 1> input{1}, display{4}, archive{5}, missing{6};
    constexpr std::array<FramePassId, 1> bridge{7}, commit{40}, present{21};
    // The bridge has an undefined input. It exists only for ordering and must stay culled.
    std::array<FramePassDeclaration, 5> passes{{{21, pair, display, bridge},
                                                {9, input, archive},
                                                {7, missing, {}, commit},
                                                {64, input, pair},
                                                {40, {}, {}, {}, true}}};
    FrameGraphPlan plan;
    FramePlanError error;
    const auto compile = [&] { return plan.compile(passes, input, roots, error); };
    unsigned attempts = 0;
    const auto fail = [&](FramePassId id)
    {
        ++attempts;
        return id != 64;
    };
    if (!expect(compile() && !plan.begin_cached_frame() && execute_order(plan, {9, 64, 40, 21}),
                "two output roots share a multi-write pass and a culled bridge orders live work") ||
        !expect(!plan.perform(fail, error) && attempts == 0, "an executed frame is consumed") ||
        !expect(plan.begin_cached_frame() && !plan.perform(fail, error) && attempts == 2 &&
                    error.pass == 64 && !plan.perform(fail, error) && attempts == 2,
                "submission failure stops encoding and consumes the cached frame"))
    {
        return false;
    }
    passes[4].after = present;
    if (!expect(
            !compile() && error.cycle.size() == 3 && error.cycle.front() == error.cycle.back() &&
                std::ranges::find(error.cycle, 40) != error.cycle.end() &&
                std::ranges::find(error.cycle, 21) != error.cycle.end() && plan.passes().empty() &&
                !plan.begin_cached_frame() && !plan.perform(fail, error) && attempts == 2,
            "a projected cycle exposes a closed chain and invalidates the old plan"))
    {
        return false;
    }
    passes[4].after = {};
    passes[3].reads = display;
    if (!expect(!compile() && error.resource != frame_invalid_id && !error.cycle.empty(),
                "a resource cycle reports a version on the closing edge"))
    {
        return false;
    }
    passes[3].reads = input;
    passes[1].reads = missing;
    if (!expect(!compile() && error.pass == 9 && error.resource == missing[0],
                "a live undefined input identifies reader and version"))
    {
        return false;
    }
    passes[1].reads = input;
    passes[1].writes = display;
    if (!expect(!compile() && error.pass == 9 && error.resource == display[0] &&
                    error.predecessor == 21,
                "a version cannot have two writers"))
    {
        return false;
    }
    passes[1].writes = archive;
    return expect(compile() && execute_order(plan, {9, 64, 40, 21}),
                  "failure can be followed by a clean recompile") &&
           expect(plan.compile({}, input, input, error) && execute_order(plan, {}),
                  "exporting only an existing import requires no synthetic pass");
}

bool check_meshlet_graph()
{
    using namespace engine;
    using namespace engine::render_detail;
    using enum MeshletStage;
    FrameGraphPlan plan;
    FramePlanError error;
    const auto check = [&](MeshletGraphShape shape, std::initializer_list<MeshletStage> expected)
    {
        if (!compile_meshlet_graph(plan, shape, error))
        {
            return false;
        }
        auto next = expected.begin();
        const auto submit = [&](FramePassId pass)
        { return next != expected.end() && static_cast<MeshletStage>(pass) == *next++; };
        return plan.perform(submit, error) && next == expected.end();
    };
    const MeshletGraphShape fresh{.copy_indices = true,
                                  .upload_descriptors = true,
                                  .upload_inputs = true,
                                  .upload_jobs = true,
                                  .draws = true,
                                  .instances = true,
                                  .compact = true,
                                  .sample = true};
    return expect(check(fresh, {copy_indices, upload_descriptors, upload_inputs, upload_jobs,
                                clear_counters, cull, compact, read_counters}),
                  "fresh sampled meshlets retain uploads, clear, cull, compact and readback") &&
           expect(check({.draws = true, .compact = true}, {cull, compact}),
                  "resident meshlet inputs skip uploads and diagnostics") &&
           expect(check({.draws = true, .instances = true, .compact = true, .reuse = true}, {}),
                  "cached meshlet draws import GPU results without dispatching") &&
           expect(check({.sample = true}, {clear_counters, read_counters}),
                  "an empty meshlet sample reads newly cleared counters") &&
           expect(check({.draws = true, .sample = true}, {clear_counters, cull, read_counters}),
                  "sampling without compaction reads the cull counters");
}

bool check_retained_opaque_scene()
{
    using namespace engine::render_detail;
    SceneGraphKey key{};
    key.ao = key.reuse_surface = key.text = key.extensions = key.capture = true;
    engine::FrameGraphPlan plan;
    engine::FramePlanError error;
    for (const bool reuse : {false, true, false})
    {
        key.reuse_opaque = reuse;
        if (!expect(compile_main_scene(plan, key, error), "Compile scene with retained HDR inputs"))
        {
            return false;
        }
        const auto scheduled = plan.passes();
        const auto has = [&](ScenePass pass)
        {
            return std::ranges::find(scheduled, static_cast<engine::FramePassId>(pass)) !=
                   scheduled.end();
        };
        if (!expect(has(ScenePass::sky) == !reuse && has(ScenePass::opaque) == !reuse,
                    "Render sky and opaque geometry when their inputs change") ||
            !expect(has(ScenePass::freeze) && has(ScenePass::transparent) && has(ScenePass::text) &&
                    has(ScenePass::extensions) && has(ScenePass::tone_map) &&
                    has(ScenePass::linear_capture),
                    "Retained opaque inputs preserve transparent, extension and capture consumers"))
        {
            return false;
        }
    }
    key = {};
    key.in_place_transparency = true;
    if (!expect(compile_main_scene(plan, key, error), "Compile an in-place transparent scene"))
    {
        return false;
    }
    const auto contains = [&](ScenePass pass)
    {
        return std::ranges::find(plan.passes(), static_cast<engine::FramePassId>(pass)) !=
               plan.passes().end();
    };
    if (!expect(contains(ScenePass::transparent) && !contains(ScenePass::freeze) &&
                    !contains(ScenePass::depth),
                "In-place transparency skips the copy and unused surface depth"))
    {
        return false;
    }
    key.in_place_transparency = false;
    key.frame_textures = true;
    return expect(compile_main_scene(plan, key, error) && contains(ScenePass::freeze) &&
                      contains(ScenePass::depth),
                  "Materials reading frame textures retain the copy and scene depth");
}

bool check_effect_graphs()
{
    using namespace engine;
    using namespace engine::render_detail;
    FrameGraphPlan plan;
    FramePlanError error;
    const auto ao = [&](FrameResourceId root)
    { return plan.compile(ao_graph::declarations, {&ao_graph::source, 1}, {&root, 1}, error); };
    if (!expect(ao(ao_graph::result) && execute_order(plan, {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10}),
                "ASSAO output retains prepare, three mips, four layers, two blurs and apply") ||
        !expect(ao(ao_graph::first_generated + 2) && execute_order(plan, {0, 1, 2, 3, 6}),
                "a single ASSAO generated layer retains its four depth mips and omits siblings"))
    {
        return false;
    }
    for (FramePassId layer = 0; layer < 4; ++layer)
    {
        const auto& generate = ao_graph::declarations[ao_graph::first_generate + layer];
        const auto reads = generate.reads;
        if (!expect(reads.size() == 5 && reads.front() == ao_graph::normal &&
                        generate.writes.size() == 1 &&
                        generate.writes[0] == ao_graph::first_generated + layer,
                    "ASSAO generate reads normals and writes only its own array slice"))
        {
            return false;
        }
        for (FramePassId mip = 0; mip < 4; ++mip)
        {
            if (!expect(reads[mip + 1] == ao_graph::first_depth + 4 * mip + layer,
                        "each generated slice samples only its matching depth phase"))
            {
                return false;
            }
        }
    }
    const auto ssr = [&](std::uint16_t levels, bool cached, bool lut)
    {
        SsrGraphDeclaration declarations(ssr_local_versions, levels, cached, lut);
        return plan.compile(declarations.passes(), declarations.imports(),
                            {&ssr_local_versions.color, 1}, error);
    };
    if (!expect(ssr(4, false, true) &&
                    execute_order(plan, {ssr_hiz_view + 1, ssr_hiz_view + 2, ssr_hiz_view + 3,
                                         ssr_trace_view, ssr_composite_view}),
                "cold SSR reduces each mip before tracing and compositing") ||
        !expect(ssr(4, true, false) && execute_order(plan, {ssr_trace_view, ssr_composite_view}),
                "cached SSR imports its existing levels and skips all reductions") ||
        !expect(!ssr(0, false, false) && plan.passes().empty(),
                "an invalid SSR mip chain cannot publish a previous plan"))
    {
        return false;
    }

    using P = OutputPass;
    const auto output = [&](OutputGraphKey key, std::initializer_list<P> ids)
    {
        if (!compile_output_graph(plan, key, error))
        {
            return false;
        }
        auto next = ids.begin();
        return plan.perform(
                   [&](FramePassId id)
                   { return next != ids.end() && static_cast<FramePassId>(*next++) == id; },
                   error) &&
               next == ids.end();
    };
    return expect(output({engine::RenderFrameKind::scene, true, true, true, true, OutputCapture::readable},
                         {P::scene, P::clear, P::diffuse_capture, P::ui, P::rvt_overlay,
                          P::vsm_overlay, P::present, P::capture}),
                  "display composites all requested layers and readback follows presentation") &&
           expect(output({.kind = engine::RenderFrameKind::movie, .separate_chroma = true},
                         {P::upload_y, P::upload_chroma, P::upload_v, P::clear, P::movie}),
                  "I420 uploads all three planes before touching the frame") &&
           expect(output({engine::RenderFrameKind::movie, true, true, true, true, OutputCapture::readable},
                         {P::upload_y, P::upload_chroma, P::clear, P::movie, P::present, P::capture}),
                  "a captured movie uses its own output sequence") &&
           expect(output({.capture = OutputCapture::unavailable}, {P::scene, P::clear, P::capture}),
                  "a failed capture target reports the request and presents directly") &&
           expect(output({}, {P::scene, P::clear}),
                  "an empty scene selects its fallback clear before displaying") &&
           expect(output({.kind = engine::RenderFrameKind::scene, .ui = true, .rvt_overlay = true},
                         {P::scene, P::clear, P::ui, P::rvt_overlay}),
                  "ordinary scenes composite their layers directly into the swapchain");
}

engine::schema::MeshDataT quad()
{
    engine::schema::MeshDataT result;
    result.path = "meshes/quad";
    result.vertices = {
        {-1, -1, 0, 0, 0, 1}, {1, -1, 0, 0, 0, 1}, {1, 1, 0, 0, 0, 1}, {-1, 1, 0, 0, 0, 1}};
    result.indices = {0, 1, 2, 0, 2, 3};
    result.texcoords = {{0, 1}, {1, 1}, {1, 0}, {0, 0}};
    result.tangents.assign(4, {1, 0, 0, 1});
    result.colors.assign(4, {1, 1, 1, 1});
    result.submeshes = {{0, 3, 0}, {3, 3, 1}};
    return result;
}

bool check_tangent_aliasing()
{
    auto mesh = quad();
    // Authored tangent intentionally differs from the frame generated from these UVs.
    mesh.tangents.assign(mesh.vertices.size(), {0, 2, 0, -1});
    std::vector<engine::schema::Vec4> separate;
    if (!expect(engine::MeshUtils::build_tangents(mesh, separate) &&
                    engine::MeshUtils::build_tangents(mesh, mesh.tangents),
                "build authored tangents with separate and in-place output"))
    {
        return false;
    }
    for (std::size_t i = 0; i < mesh.tangents.size(); ++i)
    {
        const auto& actual = mesh.tangents[i];
        const auto& expected = separate[i];
        if (!expect(actual.x() == expected.x() && actual.y() == expected.y() &&
                        actual.z() == expected.z() && actual.w() == expected.w() &&
                        actual.x() == 0 && actual.y() == 1 && actual.z() == 0 && actual.w() == -1,
                    "in-place tangent generation retains the authored direction and handedness"))
        {
            return false;
        }
    }
    mesh.vertices.front().mutate_nx(0);
    mesh.vertices.front().mutate_ny(0);
    mesh.vertices.front().mutate_nz(0);
    return expect(!engine::MeshUtils::build_tangents(mesh, mesh.tangents) && mesh.tangents.empty(),
                  "failed in-place tangent generation clears output");
}

bool check_virtual_shadow_cache()
{
    using namespace engine;
    using namespace engine::render_detail;
    FrameGraphPlan plan;
    FramePlanError error;
    if (!expect(vsm_graph::compile_feedback(plan, error) &&
                    execute_order(plan, {vsm_feedback_clear_view, vsm_feedback_view,
                                         vsm_graph::feedback_readback}),
                "VSM readback keeps the ordered clear and demand writes") ||
        !expect(vsm_graph::compile_pages(plan, 0, true, error) && execute_order(plan, {}) &&
                    vsm_graph::compile_pages(plan, 16, false, error) &&
                    execute_order(plan, {vsm_graph::page_draws}) &&
                    vsm_graph::compile_pages(plan, 16, true, error) &&
                    execute_order(plan, {vsm_graph::page_draws, vsm_depth_ranges_view}) &&
                    !vsm_graph::compile_pages(plan, 17, true, error),
                "VSM depth ranges depend on this batch's written tiles") ||
        !expect(vsm_graph::compile_local_ranges(plan, 16, error) && execute_order(plan, {0}) &&
                    vsm_graph::compile_local_ranges(plan, 17, error) && execute_order(plan, {0, 1}),
                "local shadow ranges use one dispatch per sixteen faces"))
    {
        return false;
    }
    VirtualShadowCache cache;
    schema::VsmSettingsT settings;
    settings.virtual_resolution = 4096;
    RenderConfig config;
    config.vsm_physical_pages = 2;
    VsmView view;
    view.generation = view.device_generation = view.observer = view.light_instance = 1;
    view.scope = {1, 1};
    view.width = view.height = 256;
    view.shadow_distance = 16;
    view.origin_bottom_left = true;
    view.axes = {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
    GpuMesh gpu;
    gpu.node_id = gpu.instance_id = gpu.revision = 1;
    gpu.minimum = {.2F, .2F, .2F};
    gpu.maximum = {.4F, .4F, .4F};
    RenderFrameData frame;
    auto& mesh = frame.meshes.emplace_back();
    mesh.gpu = &gpu;
    mesh.cast_shadows = mesh.any_opaque = true;
    mesh.world[0] = mesh.world[5] = mesh.world[10] = mesh.world[15] = 1;
    VsmPageBatch batch;
    VsmStatus status;
    if (!cache.configure(settings, config, 1) || !cache.begin_frame(view, frame) ||
        !cache.plan(1, batch))
    {
        return false;
    }
    VsmPageDemand demand{batch.view, 1, 0, {{0, 0, 0}, {0, 3, 0}}};
    cache.cancel_batch();
    if (!cache.request(demand) || !cache.plan(2, batch) || batch.pages.size() != 2)
    {
        return false;
    }
    const auto stale_batch = batch;
    batch.pages.pop_back();
    if (!expect(!cache.publish(batch, 1) && cache.plan(2, batch) &&
                    !cache.publish(stale_batch, 1) && batch.pages.size() == 2 &&
                    !cache.begin_page_write(stale_batch.batch_id, stale_batch.pages.front()),
                "partial page batches are cancelled and stale publication preserves the retry"))
    {
        return false;
    }
    if (!std::ranges::all_of(batch.pages, [&](const auto& page)
                             { return cache.begin_page_write(batch.batch_id, page); }))
    {
        return false;
    }
    batch.pages.back() = batch.pages.front();
    if (!expect(!cache.publish(batch, 1) && cache.status(status) && status.ready_pages == 0,
                "duplicate drawn tiles never publish a partial atlas"))
    {
        return false;
    }
    const auto matches_atlas_origin = [](const VsmPageBatch& planned)
    {
        const auto& page = planned.pages.front();
        const auto& level = planned.view.levels[page.key.level];
        const auto side = planned.view.pages_per_axis;
        const auto row = page.key.y - level.y;
        const auto column = page.key.x - level.x;
        const auto index = static_cast<std::size_t>(side * side * page.key.level + row * side +
                                                   column);
        const auto value = std::bit_cast<std::uint32_t>(planned.page_table[index / 4][index % 4]);
        const auto atlas_size = vsm_atlas_columns(planned.view.physical_pages) * vsm_tile_size;
        const auto flags = vsm_page_resident | vsm_page_planned;
        return (value & flags) == flags && (value & vsm_atlas_origin_mask) == page.x &&
               ((value >> vsm_atlas_origin_bits) & vsm_atlas_origin_mask) ==
                   atlas_size - page.y - page.size;
    };
    const auto commit_frame = [&](std::uint64_t submission)
    {
        if (!std::ranges::all_of(batch.pages, [&](const auto& page)
                                 { return cache.begin_page_write(batch.batch_id, page); }) ||
            !cache.publish(batch, submission))
        {
            return false;
        }
        cache.finish_frame(true, status);
        return true;
    };
    if (!cache.plan(1, batch) ||
        !expect(batch.pages.size() == 1, "VSM honors the per-frame page budget") ||
        !expect(matches_atlas_origin(batch), "VSM page table encodes bottom-left atlas sampling") ||
        !commit_frame(1) || !cache.status(status) ||
        !expect(status.fallback_pages == 1 && status.state == VsmState::warming,
                "unrendered pages stay on complete ordinary shadows") ||
        !cache.begin_frame(view, frame) || !cache.plan(1, batch) || !commit_frame(2) ||
        !cache.status(status) ||
        !expect(status.state == VsmState::ready, "all current receiver pages become ready"))
    {
        return false;
    }
    if (!cache.begin_frame(view, frame) || !cache.plan(1, batch) ||
        !expect(batch.pages.empty() && !batch.page_table.empty(),
                "cached pages retain the full page table without redraw") ||
        !commit_frame(3))
    {
        return false;
    }
    const auto previous_revision = status.cache_revision;
    mesh.world[12] = 3;
    if (!cache.begin_frame(view, frame) || !cache.status(status) ||
        !expect(status.dirty_pages == 2 && status.cache_revision > previous_revision,
                "caster movement invalidates old and new bounds") ||
        !cache.plan(1, batch))
    {
        return false;
    }
    cache.cancel_batch();
    if (!cache.status(status) ||
        !expect(status.ready_pages == 0, "cancelled draws cannot publish valid pages") ||
        !cache.plan(1, batch) || !commit_frame(4) || !cache.begin_frame(view, frame) ||
        !cache.plan(1, batch) || !commit_frame(5))
    {
        return false;
    }
    view.origin[0] = .1;
    if (!cache.begin_frame(view, frame) || !cache.plan(1, batch) ||
        !expect(batch.pages.empty(), "small observer movement reuses absolute page keys"))
    {
        return false;
    }
    demand.view = batch.view;
    demand.submission_id = 6;
    if (!commit_frame(6) || !cache.request(demand) || !cache.status(status) ||
        !expect(status.state == VsmState::ready, "fresh observer feedback completes readiness"))
    {
        return false;
    }
    auto stale = demand;
    ++stale.view.generation;
    if (!expect(!cache.request(stale), "stale cache generations cannot reuse page slots"))
    {
        return false;
    }
    demand.pages.push_back({0, 7, 0});
    ++demand.submission_id;
    if (!cache.request(demand) || !cache.plan(1, batch) || !commit_frame(7) ||
        !cache.status(status) ||
        !expect(status.state == VsmState::budget_limited && status.fallback_pages == 1 &&
                    status.resident_pages == 2,
                "capacity pressure preserves resident pages and reports fallback"))
    {
        return false;
    }
    frame.meshes.clear();
    if (!cache.begin_frame(view, frame) || !cache.status(status) ||
        !expect(status.dirty_pages == 1, "caster removal invalidates its last shadow bounds"))
    {
        return false;
    }
    // Two resident tiles are both selected for replacement. Rejecting a candidate before
    // its GPU clear preserves the previous tile, even after earlier pages began writing.
    demand.pages = {{0, 0, 0}, {0, 3, 0}};
    demand.view = batch.view;
    ++demand.submission_id;
    if (!cache.request(demand) || !cache.plan(2, batch) || !commit_frame(8))
    {
        return false;
    }
    auto replace = demand;
    replace.pages = {{0, 4, 0}, {0, 5, 0}};
    if (!cache.request(replace) || !cache.plan(2, batch) || batch.pages.size() != 2)
    {
        return false;
    }
    cache.cancel_batch();
    if (!expect(cache.request(demand) && cache.status(status) && status.ready_pages == 2,
                "cancelling before either GPU clear preserves both previous pages"))
    {
        return false;
    }
    if (!cache.request(replace) || !cache.plan(2, batch) || batch.pages.size() != 2 ||
        !cache.begin_page_write(batch.batch_id, batch.pages.front()))
    {
        return false;
    }
    cache.finish_frame(false, status);
    if (!expect(cache.request(demand) && cache.status(status) && status.ready_pages == 1,
                "after a partial submission only the physically touched slot is invalidated"))
    {
        return false;
    }
    if (!cache.request(replace) || !cache.plan(2, batch) || batch.pages.size() != 2 ||
        !std::ranges::all_of(batch.pages, [&](const auto& page)
                             { return cache.begin_page_write(batch.batch_id, page); }) ||
        !cache.publish(batch, 9) || !cache.status(status) || status.ready_pages != 0)
    {
        return false;
    }
    cache.finish_frame(false, status);
    if (!expect(status.submission_id == 8 && status.ready_pages == 0 &&
                    cache.plan(2, batch) && batch.pages.size() == 2 && commit_frame(10) &&
                    status.ready_pages == 2 && status.submission_id == 10,
                "a later frame failure discards encoded replacements and a retry publishes them"))
    {
        return false;
    }
    cache.reset_scene();
    return cache.status(status) && expect(status.state == VsmState::disabled &&
                                              !status.resident_pages && !cache.request(demand),
                                          "scene reset rejects delayed feedback");
}

bool check_camera_and_light(engine::Scene& scene)
{
    auto camera_node = scene.create_node("Camera");
    auto light_node = scene.create_node("Light");
    auto camera = camera_node ? camera_node.add_component<engine::Camera>() : engine::Camera{};
    auto light = light_node ? light_node.add_component<engine::Light>() : engine::Light{};
    if (!expect(camera && light, "create camera and light as node components"))
    {
        return false;
    }
    auto camera_settings = test_support::read_settings(camera);
    camera_settings.projection = engine::schema::Projection::orthographic;
    camera_settings.orthographic_size = 4;
    if (!expect(camera.set_settings(camera_settings), "accept orthographic projection"))
    {
        return false;
    }
    auto invalid_camera = camera_settings;
    invalid_camera.orthographic_size = 0;
    if (!expect(!camera.set_settings(invalid_camera) &&
                    test_support::read_settings(camera) == camera_settings,
                "invalid projection leaves previous camera settings intact"))
    {
        return false;
    }
    invalid_camera = camera_settings;
    invalid_camera.projection = static_cast<engine::schema::Projection>(255);
    if (!expect(!camera.set_settings(invalid_camera), "reject unknown projection kind"))
    {
        return false;
    }

    auto light_settings = test_support::read_settings(light);
    for (const auto kind : {engine::schema::LightKind::directional,
                            engine::schema::LightKind::point, engine::schema::LightKind::spot})
    {
        light_settings.kind = kind;
        light_settings.range = 12;
        light_settings.inner_angle = 15;
        light_settings.outer_angle = 35;
        if (!expect(light.set_settings(light_settings), "accept supported light kind"))
        {
            return false;
        }
    }
    auto invalid_light = light_settings;
    invalid_light.range = -1;
    if (!expect(!light.set_settings(invalid_light) &&
                    test_support::read_settings(light) == light_settings,
                "invalid light range preserves previous settings"))
    {
        return false;
    }
    invalid_light = light_settings;
    invalid_light.inner_angle = invalid_light.outer_angle + 1;
    if (!expect(!light.set_settings(invalid_light), "reject inverted spotlight cone") ||
        !expect(scene.set_active_camera(camera), "set active orthographic camera"))
    {
        return false;
    }
    auto virtual_light = light_settings;
    virtual_light.kind = engine::schema::LightKind::directional;
    virtual_light.shadow_method = engine::schema::ShadowMethod::virtual_shadow_map;
    virtual_light.virtual_shadow = std::make_unique<engine::schema::VsmSettingsT>();
    if (!expect(light.set_settings(virtual_light), "enable directional virtual shadows"))
    {
        return false;
    }
    auto invalid_virtual = virtual_light;
    invalid_virtual.kind = engine::schema::LightKind::point;
    if (!expect(!light.set_settings(invalid_virtual), "reject virtual shadows on local lights"))
    {
        return false;
    }
    invalid_virtual = virtual_light;
    invalid_virtual.virtual_shadow->virtual_resolution = 5000;
    if (!expect(!light.set_settings(invalid_virtual) &&
                    test_support::read_settings(light) == virtual_light,
                "invalid VSM settings atomically preserve the previous Light state") ||
        !light.set_settings(light_settings))
    {
        return false;
    }
    engine::schema::SceneDataT snapshot;
    if (!expect(scene.build_data(snapshot), "serialize camera and light generated data"))
    {
        return false;
    }
    bool found_camera = false;
    bool found_light = false;
    for (const auto& node : snapshot.nodes)
    {
        for (const auto& component : node->components)
        {
            if (const auto* value = component->payload.AsCameraData())
            {
                found_camera = *value == camera_settings;
            }
            if (const auto* value = component->payload.AsLightData())
            {
                found_light = *value == light_settings;
            }
        }
    }
    return expect(found_camera && found_light, "snapshot keeps projection and full light data");
}

bool check_scene_render_settings(const engine::EngineConfig& config)
{
    engine::WorldSystem world;
    engine::WindowSystem windows;
    engine::RenderSystem renderer(windows, &world);
    const auto initial = renderer.feature_state(engine::RenderFeature::frustum_culling);
    if (!expect(!initial.requested && !initial.supported && !initial.effective &&
                    initial.reason == engine::RenderFeatureReason::device_unavailable &&
                    renderer.submission_stats().empty(),
                "uninitialized feature queries report unavailable device") ||
        !expect(!renderer.set_debug_feature(engine::RenderFeature::wireframe, true) &&
                    !renderer.feature_state(engine::RenderFeature::wireframe).requested &&
                    !renderer.set_debug_feature(static_cast<engine::RenderFeature>(255), true),
                "unsupported or unknown requests preserve existing feature state") ||
        !expect(!renderer.set_debug_feature(engine::RenderFeature::frustum_culling, false) &&
                    !renderer.set_debug_feature(engine::RenderFeature::static_instancing, true) &&
                    !renderer.set_debug_feature(engine::RenderFeature::static_lod, true),
                "runtime component properties cannot be written through temporary debug controls"))
    {
        return false;
    }
    renderer.set_stats_visible(true);
    if (!expect(renderer.stats_visible() &&
                    renderer.feature_state(engine::RenderFeature::stats).requested &&
                    renderer.set_debug_feature(engine::RenderFeature::stats, false) &&
                    !renderer.stats_visible(),
                "legacy stats and unified feature entry share one state"))
    {
        return false;
    }
    const engine::DebugLine line{{0, 0, 0}, {1, 1, 1}, 0xffffffff, true};
    if (!expect(!renderer.draw_debug_lines(std::span(&line, 1)),
                "debug lines reject an unavailable renderer without retaining work"))
    {
        return false;
    }
    if (!world.initialize(config))
    {
        return false;
    }
    constexpr std::uint32_t idle_clear_color = 0x203040ff;
    renderer.set_idle_clear_color(idle_clear_color);
    if (!expect(renderer.settings().clear_color == idle_clear_color &&
                    renderer.settings().exposure == 1.0F &&
                    renderer.settings().ambient_intensity == 0.0F,
                "idle rendering keeps only a clear color and fixed effect defaults"))
    {
        return false;
    }
    auto* scene = world.create_scene("Environment ownership");
    if (!expect(scene != nullptr && renderer.settings().exposure == 1.0F &&
                    renderer.settings().ambient_intensity == 0.0F &&
                    renderer.settings().clear_color == engine::RenderSettings{}.clear_color,
                "a new scene never inherits idle or preceding-scene settings"))
    {
        return false;
    }
    auto node = scene->create_node("Environment");
    auto environment = node.valid() ? node.add_component<engine::EnvironmentComponent>()
                                    : engine::EnvironmentComponent{};
    engine::PostProcessSettings changed;
    changed.exposure = 2.0F;
    changed.ao_enabled = true;
    changed.ao_radius = 1.8F;
    changed.ao_strength = 0.8F;
    changed.ao_power = 1.4F;
    changed.ao_fade_start = 50.0F;
    changed.ao_fade_end = 120.0F;
    changed.hdr_enabled = true;
    changed.bloom_enabled = true;
    changed.bloom_threshold = 1.5F;
    changed.bloom_intensity = 0.4F;
    changed.bloom_radius = 1.2F;
    changed.ssr_enabled = true;
    changed.ssr_max_steps = 128;
    engine::EnvironmentSettings environment_settings;
    environment_settings.ambient_intensity = 0.3F;
    if (!expect(environment.valid() && environment.set_settings(environment_settings) &&
                    renderer.settings().ambient_intensity == 0.3F &&
                    renderer.settings().exposure == 1.0F,
                "environment edits are independent of missing post-process components"))
    {
        return false;
    }
    auto camera_node = scene->create_node("Camera");
    auto camera =
        camera_node.valid() ? camera_node.add_component<engine::Camera>() : engine::Camera{};
    auto post_process = camera_node.valid()
                            ? camera_node.add_component<engine::PostProcessComponent>()
                            : engine::PostProcessComponent{};
    if (!expect(
            camera.valid() && post_process.valid() && scene->set_active_camera(camera) &&
                post_process.set_settings(changed) &&
                test_support::read_settings(environment).ambient_intensity == 0.3F &&
                test_support::read_settings(post_process).exposure == 2.0F &&
                renderer.settings().ao_enabled &&
                test_support::read_settings(post_process).ao_radius == 1.8F &&
                renderer.settings().ao_strength == 0.8F && renderer.settings().ao_power == 1.4F &&
                renderer.settings().ao_fade_start == 50.0F &&
                renderer.settings().ao_fade_end == 120.0F && renderer.settings().hdr_enabled &&
                renderer.settings().bloom_enabled && renderer.settings().bloom_threshold == 1.5F &&
                renderer.settings().bloom_intensity == 0.4F &&
                renderer.settings().bloom_radius == 1.2F && renderer.settings().ssr_enabled &&
                test_support::read_settings(post_process).ssr_max_steps == 128,
            "render snapshots read the current scene's generated component data"))
    {
        return false;
    }
    auto pending_ibl = test_support::read_settings(environment);
    auto invalid_ao = test_support::read_settings(post_process);
    auto invalid_hdr = test_support::read_settings(post_process);
    invalid_hdr.hdr_enabled = false;
    if (!expect(!post_process.set_settings(invalid_hdr) && renderer.settings().hdr_enabled &&
                    renderer.settings().bloom_enabled,
                "Bloom requires HDR and rejection preserves the entire post-process state"))
    {
        return false;
    }
    invalid_ao.ao_radius = 0.0F;
    if (!expect(!post_process.set_settings(invalid_ao) && renderer.settings().ao_radius == 1.8F,
                "zero AO radius is rejected before component changes"))
    {
        return false;
    }
    invalid_ao = test_support::read_settings(post_process);
    invalid_ao.ao_fade_end = invalid_ao.ao_fade_start;
    if (!expect(!post_process.set_settings(invalid_ao) && renderer.settings().ao_fade_end == 120.0F,
                "inverted AO fade is rejected atomically"))
    {
        return false;
    }
    pending_ibl.ibl_enabled = true;
    pending_ibl.ibl_intensity = 0.75F;
    if (!expect(environment.set_settings(pending_ibl) && renderer.settings().ibl_enabled &&
                    renderer.settings().ibl_intensity == 0.75F,
                "IBL can be configured while all three bake outputs are still absent"))
    {
        return false;
    }
    auto partial_ibl = pending_ibl;
    partial_ibl.ibl_irradiance_guid = "11111111-1111-1111-1111-111111111111";
    if (!expect(!environment.set_settings(partial_ibl) &&
                    test_support::read_settings(environment).ibl_irradiance_guid.empty(),
                "a partial IBL result is rejected without publishing incomplete references"))
    {
        return false;
    }
    engine::WorldSystem observer_world;
    if (!observer_world.initialize(config))
    {
        return false;
    }
    auto* observer_scene = observer_world.create_scene("Independent observation");
    auto observer_node =
        observer_scene != nullptr ? observer_scene->create_node("Observer") : engine::Node{};
    auto observer =
        observer_node.valid() ? observer_node.add_component<engine::Camera>() : engine::Camera{};
    auto observer_effects = observer_node.valid()
                                ? observer_node.add_component<engine::PostProcessComponent>()
                                : engine::PostProcessComponent{};
    engine::PostProcessSettings observer_settings;
    observer_settings.exposure = 7.0F;
    if (!expect(observer.valid() && observer_effects.valid() &&
                    observer_scene->set_active_camera(observer) &&
                    observer_effects.set_settings(observer_settings) &&
                    renderer.settings().exposure == 2.0F,
                "an independent observation camera does not supply the world's post-process"))
    {
        return false;
    }
    auto duplicate_node = scene->create_node("Duplicate environment");
    auto duplicate = duplicate_node.valid()
                         ? duplicate_node.add_component<engine::EnvironmentComponent>()
                         : engine::EnvironmentComponent{};
    if (!expect(duplicate.valid() && renderer.settings().ambient_intensity == 0.0F &&
                    test_support::read_settings(environment).ambient_intensity == 0.3F &&
                    test_support::read_settings(post_process).exposure == 2.0F,
                "ambiguous environments return fixed defaults without mutating components"))
    {
        return false;
    }
    if (!duplicate.set_enabled(false))
    {
        std::abort();
    }
    auto first_light_node = scene->create_node("Fill direction");
    auto second_light_node = scene->create_node("Shadow direction");
    auto first_light = first_light_node.valid() ? first_light_node.add_component<engine::Light>()
                                                : engine::Light{};
    auto second_light = second_light_node.valid() ? second_light_node.add_component<engine::Light>()
                                                  : engine::Light{};
    engine::LightSettings shadows;
    shadows.cast_shadows = true;
    shadows.shadow_resolution = 512;
    shadows.shadow_bias = 0.004F;
    shadows.shadow_cascades = 2;
    shadows.shadow_distance = 80.0F;
    shadows.shadow_split_lambda = 0.7F;
    shadows.shadow_cascade_blend = 0.15F;
    if (!expect(first_light.valid() && second_light.valid() && second_light.set_settings(shadows) &&
                    renderer.settings().directional_shadows &&
                    renderer.settings().shadow_resolution == 512 &&
                    renderer.settings().shadow_cascades == 2 &&
                    renderer.settings().shadow_distance == 80.0F &&
                    renderer.settings().shadow_split_lambda == 0.7F &&
                    renderer.settings().shadow_cascade_blend == 0.15F,
                "shadow settings follow the actual casting light, not the first fill light"))
    {
        return false;
    }
    auto parent = scene->create_node("Render state parent");
    if (!expect(parent.valid() && node.set_parent(parent) && camera_node.set_parent(parent) &&
                    second_light_node.set_parent(parent),
                "group scene render components under one parent"))
    {
        return false;
    }
    if (!parent.set_enabled(false))
    {
        std::abort();
    }
    if (!expect(renderer.settings().ambient_intensity == 0.0F &&
                    renderer.settings().exposure == 1.0F &&
                    !renderer.settings().directional_shadows && environment.enabled() &&
                    post_process.enabled() && second_light.enabled(),
                "disabled ancestors suppress rendering without changing component local states"))
    {
        return false;
    }
    if (!parent.set_enabled(true))
    {
        std::abort();
    }
    if (!parent.set_visible(false))
    {
        std::abort();
    }
    if (!expect(environment.active() && post_process.active() && second_light.active() &&
                    renderer.settings().ambient_intensity == 0.0F &&
                    renderer.settings().exposure == 1.0F &&
                    !renderer.settings().directional_shadows,
                "hidden ancestors suppress scene effects while keeping components active"))
    {
        return false;
    }
    if (!parent.set_visible(true))
    {
        std::abort();
    }
    if (!environment.set_visible(false))
    {
        std::abort();
    }
    if (!expect(renderer.settings().ambient_intensity == 0.0F &&
                    renderer.settings().exposure == 2.0F && renderer.settings().directional_shadows,
                "component visibility only removes that component's frame contribution"))
    {
        return false;
    }
    if (!environment.set_visible(true))
    {
        std::abort();
    }
    if (!expect(renderer.settings().ambient_intensity == 0.3F,
                "restoring hierarchy visibility restores the saved component parameters"))
    {
        return false;
    }
    auto changed_shadows = test_support::read_settings(second_light);
    changed_shadows.shadow_cascades = 4;
    changed_shadows.shadow_distance = 160.0F;
    if (!expect(second_light.set_settings(changed_shadows) &&
                    renderer.settings().shadow_cascades == 4 &&
                    renderer.settings().shadow_distance == 160.0F &&
                    !test_support::read_settings(first_light).cast_shadows,
                "cascade snapshots follow the explicitly edited casting light"))
    {
        return false;
    }
    changed_shadows.cast_shadows = false;
    if (!expect(second_light.set_settings(changed_shadows) &&
                    !renderer.settings().directional_shadows,
                "disabling a light's shadows updates the frame snapshot"))
    {
        return false;
    }
    if (!first_light.set_settings(shadows) || !second_light.set_settings(shadows) ||
        !expect(!renderer.settings().directional_shadows &&
                    test_support::read_settings(environment).ambient_intensity == 0.3F &&
                    test_support::read_settings(first_light).cast_shadows &&
                    test_support::read_settings(second_light).cast_shadows,
                "ambiguous shadow casters return defaults without modifying either light"))
    {
        return false;
    }
    if (!first_light.set_enabled(false))
    {
        std::abort();
    }
    if (!second_light.set_enabled(false))
    {
        std::abort();
    }
    if (!post_process.set_enabled(false))
    {
        std::abort();
    }
    if (!environment.set_enabled(false))
    {
        std::abort();
    }
    if (!expect(renderer.settings().exposure == 1.0F &&
                    renderer.settings().ambient_intensity == 0.0F &&
                    !renderer.settings().directional_shadows,
                "disabling scene effect components immediately restores fixed engine defaults"))
    {
        return false;
    }
    world.destroy_scene();
    if (!expect(renderer.settings().exposure == 1.0F &&
                    renderer.settings().ambient_intensity == 0.0F &&
                    renderer.settings().clear_color == idle_clear_color,
                "stopping the scene returns to independent idle defaults"))
    {
        return false;
    }
    return expect(world.create_scene("Empty successor") != nullptr &&
                      renderer.settings().exposure == 1.0F &&
                      renderer.settings().ambient_intensity == 0.0F,
                  "switching scenes does not preserve the previous scene's effects");
}

bool check_ecs_handle_lifetime(engine::Scene& scene)
{
    auto node = scene.create_node("ECS material owner");
    auto renderer = node.add_component<engine::MeshRenderer>();
    auto material = renderer.material();
    const auto renderer_identity = renderer.instance_id();
    const auto material_identity = material.instance_id();
    const engine::Vec4 color{0.25, 0.5, 0.75, 1.0};
    if (!expect(material && material.set_v4("baseColor", color),
                "configure material before ECS table changes"))
    {
        return false;
    }
    auto camera = node.add_component<engine::Camera>();
    const std::array<std::uint64_t, 1> hidden{renderer_identity};
    if (!expect(camera && camera.set_hidden_meshes(hidden) && node.add_component<engine::Light>() &&
                    node.remove_component(engine::Light::component_type),
                "move retained components between ECS tables"))
    {
        return false;
    }
    engine::Vec4 current;
    if (!expect(renderer.instance_id() == renderer_identity &&
                    material.instance_id() == material_identity &&
                    material.get_v4("baseColor", current) && current == color &&
                    !camera.mesh_visible(renderer_identity),
                "value handles preserve material and camera runtime state across table moves"))
    {
        return false;
    }
    engine::schema::ComponentDataT before;
    engine::schema::ComponentDataT after;
    if (!renderer.build_data(before))
    {
        return false;
    }
    auto invalid = before;
    invalid.flags.reset();
    invalid.payload.AsMeshRendererData()->cast_shadows = !renderer.cast_shadows();
    if (!expect(!renderer.restore_data(invalid) && renderer.build_data(after) && before == after &&
                    material.instance_id() == material_identity &&
                    material.get_v4("baseColor", current) && current == color,
                "typed restore rejects missing flags before touching settings or material state") ||
        !renderer.set_material_count(3))
    {
        return false;
    }
    auto removed_slot = renderer.material(2);
    const auto removed_identity = removed_slot.instance_id();
    if (!expect(renderer.set_material_count(1) && !removed_slot && renderer.set_material_count(3) &&
                    !removed_slot && renderer.material(2).instance_id() != removed_identity &&
                    material && material.get_v4("baseColor", current) && current == color,
                "material slot reallocation preserves retained handles and never revives removed "
                "ones") ||
        !expect(renderer.restore_data(before) && !material && renderer.material() &&
                    renderer.material().instance_id() != material_identity,
                "successful material restoration invalidates previous slot handles"))
    {
        return false;
    }
    auto restored_material = renderer.material();
    if (!expect(node.remove_component(engine::MeshRenderer::component_type) && !renderer &&
                    !restored_material && node.add_component<engine::MeshRenderer>() && !renderer &&
                    !restored_material,
                "component removal and replacement never revive old render or material handles"))
    {
        return false;
    }
    return expect(scene.destroy_node(node.id()) && !node && !camera,
                  "deleting the entity invalidates every retained component handle");
}

bool check_mesh(engine::Scene& scene)
{
    auto node = scene.create_node("Editable mesh");
    auto renderer = node ? node.add_component<engine::MeshRenderer>() : engine::MeshRenderer{};
    if (!expect(renderer && renderer.material_count() == 1,
                "mesh starts with the compatible first material slot") ||
        !expect(renderer.set_material_count(2) && renderer.material(1).valid() &&
                    renderer.material(2).valid() == false,
                "material slots have explicit bounds") ||
        !expect(!renderer.set_material_count(0) && !renderer.set_material_count(17),
                "material slot count stays within supported bounds"))
    {
        return false;
    }
    auto data = quad();
    const auto old_revision = renderer.mesh_revision();
    if (!expect(renderer.set_mesh_data(data) && renderer.mesh_revision() > old_revision,
                "dynamic mesh submission advances its revision") ||
        !expect(
            renderer.mesh_data() &&
                [&]
                {
                    auto expected = data;
                    expected.path = renderer.mesh_data()->path;
                    return *renderer.mesh_data() == expected;
                }(),
            "dynamic mesh preserves UV, tangent, color and submesh data"))
    {
        return false;
    }
    const auto revision = renderer.mesh_revision();
    data.vertices.front().mutate_x(-2);
    if (!expect(renderer.mesh_data()->vertices.front().x() == -1,
                "submitted mesh owns an independent copy of caller data"))
    {
        return false;
    }
    auto invalid = data;
    invalid.indices.back() = 99;
    if (!expect(!renderer.set_mesh_data(invalid) && renderer.mesh_revision() == revision,
                "out-of-range indices reject the complete update"))
    {
        return false;
    }
    invalid = data;
    invalid.texcoords.pop_back();
    if (!expect(!renderer.set_mesh_data(invalid), "reject incomplete optional vertex channel"))
    {
        return false;
    }
    invalid = data;
    invalid.vertices.front().mutate_x(std::numeric_limits<float>::infinity());
    if (!expect(!renderer.set_mesh_data(invalid), "reject non-finite positions"))
    {
        return false;
    }
    invalid = data;
    invalid.submeshes = {{0, 3, 0}, {0, 3, 1}};
    return expect(!renderer.set_mesh_data(invalid), "reject overlapping submesh ranges") &&
           expect(renderer.set_mesh_data(data) && renderer.mesh_revision() > revision,
                  "valid geometry update recovers after rejected data") &&
           expect(!renderer.set_material_count(1),
                  "cannot remove material slots referenced by the active mesh") &&
           expect(renderer.set_mesh("builtin://meshes/cube") && renderer.mesh_data() != nullptr,
                  "resource mesh can replace dynamic geometry") &&
           expect(renderer.set_material_count(1) && renderer.material(1).valid() == false,
                  "removing an unused material slot invalidates its lookup");
}

bool check_deformation(engine::Scene& scene)
{
    auto node = scene.create_node("Deformed mesh");
    auto renderer = node ? node.add_component<engine::MeshRenderer>() : engine::MeshRenderer{};
    if (!expect(renderer && renderer.set_material_count(2), "create deformation owner"))
    {
        return false;
    }
    const auto* source = renderer.mesh_data();
    const auto original = *source;
    const auto source_revision = renderer.mesh_revision();
    const auto source_instance = renderer.instance_id();
    engine::schema::ComponentDataT snapshot;
    std::vector<engine::Vec4> tangents;
    auto vertices = source->vertices;
    if (!expect(renderer.build_data(snapshot) &&
                    engine::MeshUtils::build_tangents(*source, tangents),
                "capture bind geometry and persistent identity"))
    {
        return false;
    }
    for (auto& vertex : vertices)
    {
        vertex.mutate_x(vertex.x() + 3.0F);
    }
    if (!expect(renderer.set_deformation(vertices, tangents), "accept complete deformed frame"))
    {
        return false;
    }
    const auto revision = renderer.deformation_revision();
    const auto first_x = renderer.deformed_vertices().front().x();
    vertices.front().mutate_x(50.0F);
    tangents.front().mutate_w(-tangents.front().w());
    engine::schema::ComponentDataT after;
    if (!expect(renderer.deformed_vertices().front().x() == first_x &&
                    renderer.deformed_tangents().front().w() != tangents.front().w(),
                "deformation owns caller-independent vertex and tangent copies") ||
        !expect(renderer.mesh_data() == source && *renderer.mesh_data() == original &&
                    renderer.mesh_revision() == source_revision &&
                    renderer.mesh_path() == "builtin://meshes/cube" &&
                    renderer.material_count() == 2,
                "deformation preserves bind data, GUID ownership and material slots") ||
        !expect(renderer.build_data(after) && after == snapshot,
                "persistent snapshot excludes the transient pose"))
    {
        return false;
    }
    auto invalid = vertices;
    invalid.pop_back();
    if (!expect(!renderer.set_deformation(invalid, tangents) &&
                    !renderer.set_deformation(vertices, {}),
                "reject mismatched deformation streams"))
    {
        return false;
    }
    invalid = vertices;
    invalid.front().mutate_x(std::numeric_limits<float>::quiet_NaN());
    if (!expect(!renderer.set_deformation(invalid, tangents), "reject nonfinite pose"))
    {
        return false;
    }
    invalid = vertices;
    invalid.front().mutate_nx(0);
    invalid.front().mutate_ny(0);
    invalid.front().mutate_nz(0);
    auto invalid_tangents = tangents;
    invalid_tangents.front().mutate_w(0);
    if (!expect(!renderer.set_deformation(invalid, tangents) &&
                    !renderer.set_deformation(vertices, invalid_tangents),
                "reject zero normals and invalid tangent handedness"))
    {
        return false;
    }
    invalid_tangents = tangents;
    invalid_tangents.front() = {vertices.front().nx(), vertices.front().ny(), vertices.front().nz(),
                                1};
    if (!expect(!renderer.set_deformation(vertices, invalid_tangents) &&
                    renderer.deformation_revision() == revision &&
                    renderer.deformed_vertices().front().x() == first_x,
                "invalid tangent frame leaves the last complete pose intact") ||
        !expect(!renderer.set_mesh("missing.mesh") && renderer.deformation_revision() == revision &&
                    !renderer.deformed_vertices().empty(),
                "failed source change retains deformation"))
    {
        return false;
    }
    renderer.clear_deformation();
    const auto cleared_revision = renderer.deformation_revision();
    renderer.clear_deformation();
    if (!expect(renderer.deformed_vertices().empty() && renderer.deformed_tangents().empty() &&
                    cleared_revision > revision &&
                    renderer.deformation_revision() == cleared_revision &&
                    renderer.mesh_data() == source,
                "clear restores source geometry and is repeatable") ||
        !expect(renderer.set_deformation(vertices, tangents) && renderer.restore_data(snapshot) &&
                    renderer.deformed_vertices().empty(),
                "restoring persistent data discards transient pose") ||
        !expect(renderer.set_deformation(vertices, tangents) &&
                    renderer.set_mesh("builtin://meshes/cube") &&
                    renderer.deformed_vertices().empty(),
                "successful source replacement discards transient pose"))
    {
        return false;
    }
    if (!expect(renderer.set_deformation(vertices, tangents) && renderer.set_mesh_data(quad()) &&
                    renderer.deformed_vertices().empty() &&
                    renderer.instance_id() == source_instance,
                "dynamic topology replacement discards pose and retains instance identity") ||
        !node.remove_component(engine::MeshRenderer::component_type))
    {
        return false;
    }
    renderer = node.add_component<engine::MeshRenderer>();
    return expect(renderer.valid() && renderer.instance_id() != 0 &&
                      renderer.instance_id() != source_instance,
                  "replacement component has distinct identity even on the same node");
}

bool check_skinning_palette(test_support::ResourceServices& services, engine::Scene& scene)
{
    auto node = scene.create_node("GPU pose owner");
    auto renderer = node ? node.add_component<engine::MeshRenderer>() : engine::MeshRenderer{};
    const std::array<float, 16> identity{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    std::array<std::array<float, 16>, 1> positions{identity};
    std::array<std::array<float, 16>, 1> normals{identity};
    if (!expect(renderer && renderer.mesh_resource().id != 0 &&
                    !renderer.set_skinning_palette(positions, normals),
                "immutable source ownership is exposed but unskinned meshes reject palettes"))
    {
        return false;
    }
    test_support::ResourceFixture fixture;
    const auto skeleton = test_support::animation::skeleton(false);
    auto mesh = quad();
    if (!fixture.add(skeleton) ||
        !services.publish_and_load(fixture.catalog, {{"content", fixture.root}}) ||
        !services.core.catalog().identities().path_to_guid(skeleton.path, mesh.skeleton_guid))
    {
        return false;
    }
    mesh.mesh_to_skeleton.assign(identity.begin(), identity.end());
    mesh.skin.assign(mesh.vertices.size(), {0, 0, 0, 0, 1, 0, 0, 0});
    if (!expect(renderer.set_mesh_data(mesh) && renderer.mesh_resource().id != 0 &&
                    renderer.set_skinning_palette(positions, normals),
                "dynamic skinned mesh accepts a complete independent palette"))
    {
        return false;
    }
    const auto revision = renderer.deformation_revision();
    positions[0][12] = 5;
    normals[0][0] = 0.5F;
    if (!expect(renderer.skinning_palette()[0][12] == 0 &&
                    renderer.skinning_normal_palette()[0][0] == 1,
                "palette upload copies both streams instead of borrowing caller memory"))
    {
        return false;
    }
    auto invalid = positions;
    invalid[0][0] = std::numeric_limits<float>::infinity();
    if (!expect(!renderer.set_skinning_palette(invalid, normals) &&
                    !renderer.set_skinning_palette({}, {}) &&
                    !renderer.set_skinning_palette(positions, {}) &&
                    renderer.deformation_revision() == revision,
                "invalid or incomplete palette submissions preserve the previous pose"))
    {
        return false;
    }
    invalid = positions;
    invalid[0][3] = 1;
    if (!expect(!renderer.set_skinning_palette(invalid, normals) &&
                    renderer.set_deformation(mesh.vertices, mesh.tangents) &&
                    renderer.skinning_palette().empty() &&
                    renderer.set_skinning_palette(positions, normals) &&
                    renderer.deformed_vertices().empty(),
                "affine validation and atomic switching keep one deformation source"))
    {
        return false;
    }
    renderer.clear_deformation();
    const auto cleared = renderer.deformation_revision();
    renderer.clear_deformation();
    return expect(
        renderer.skinning_palette().empty() && renderer.skinning_normal_palette().empty() &&
            renderer.deformation_revision() == cleared &&
            renderer.set_skinning_palette(positions, normals) &&
            renderer.set_mesh("builtin://meshes/cube") && renderer.skinning_palette().empty(),
        "clear is repeatable and source replacement discards the old GPU pose");
}

bool check_textures(test_support::ResourceServices& services, engine::Scene& scene)
{
    auto& resources = services.core;
    auto& loader = services.loader;
    test_support::ResourceFixture fixture;
    engine::schema::TextureDataT texture;
    texture.schema_version = 3;
    texture.path = "textures/gray";
    texture.width = 1;
    texture.height = 1;
    texture.encoding = engine::schema::TextureEncoding::native;
    texture.format = engine::schema::TextureFormat::rgba8;
    texture.subresources.emplace_back(
        0, 0, 0, static_cast<std::uint64_t>(texture.width) * texture.height * 4);
    texture.data = {128, 128, 128, 255};
    if (!expect(fixture.add(texture) && fixture.publish(resources) && services.prepare_builtins(),
                "publish a texture through the GUID resource catalog"))
    {
        return false;
    }
    engine::ResourceReference preload;
    if (!services.load(texture.path, preload))
    {
        return false;
    }
    auto first_node = scene.create_node("First textured mesh");
    auto second_node = scene.create_node("Second textured mesh");
    auto first =
        first_node ? first_node.add_component<engine::MeshRenderer>() : engine::MeshRenderer{};
    auto second =
        second_node ? second_node.add_component<engine::MeshRenderer>() : engine::MeshRenderer{};
    if (!expect(first && second, "create texture owners") ||
        !expect(first.material().set_texture("baseColorTexture", texture.path) &&
                    second.material().set_texture("baseColorTexture", texture.path),
                "resolve texture by named shader sampler"))
    {
        return false;
    }
    auto first_texture = first.material().texture("baseColorTexture");
    auto second_texture = second.material().texture("baseColorTexture");
    const auto* first_value = test_support::get_resource(loader, first_texture);
    const auto* second_value = test_support::get_resource(loader, second_texture);
    std::string_view path;
    if (!expect(first_value && first_value == second_value,
                "independent acquisitions share the immutable texture payload") ||
        !expect(first.material().get_texture("baseColorTexture", path) && path == texture.path,
                "query returns the resolved texture path") ||
        !expect(!first.material().set_texture("missingSampler", texture.path) &&
                    !first.material().set_texture("baseColorTexture", "builtin://meshes/cube") &&
                    !first.material().set_texture("baseColorTexture", "missing.png") &&
                    first.material().get_texture("baseColorTexture", path) && path == texture.path,
                "invalid texture assignments preserve current resource"))
    {
        return false;
    }
    preload.reset();
    const auto first_id = first_node.id();
    const auto second_id = second_node.id();
    engine::ResourceHandle remaining;
    if (!expect(scene.destroy_node(first_id) &&
                    !test_support::get_resource(loader, first_texture) &&
                    test_support::get_resource(loader, second_texture) &&
                    loader.acquire_loaded(texture.path, remaining),
                "destroying one owner invalidates its acquisition and preserves the other"))
    {
        return false;
    }
    if (!loader.release(remaining))
    {
        return false;
    }
    return expect(scene.destroy_node(second_id) &&
                      !test_support::get_resource(loader, second_texture) &&
                      !loader.acquire_loaded(texture.path, remaining),
                  "the last owner unloads its texture");
}

} // namespace

int main()
{
    if (!check_rvt_page_publication() || !check_frame_graph() || !check_meshlet_graph() || !check_retained_opaque_scene() || !check_effect_graphs() ||
        !check_hdr_view_order())
    {
        return 1;
    }
    const engine::EngineConfig config;
    test_support::ResourceServices services;
    engine::WorldSystem world(&services.loader);
    if (!expect((services.initialize(config) && services.prepare_builtins()) &&
                    world.initialize(config),
                "initialize resource and world systems"))
    {
        return 1;
    }
    auto* scene = world.create_scene("Render foundation");
    if (!expect(scene != nullptr, "create scene") || !check_tangent_aliasing() ||
        !check_virtual_shadow_cache() || !check_camera_and_light(*scene) ||
        !check_ecs_handle_lifetime(*scene) || !check_mesh(*scene) || !check_deformation(*scene) ||
        !check_skinning_palette(services, *scene) || !check_textures(services, *scene))
    {
        return 1;
    }

    if (!check_scene_render_settings(config))
    {
        return 1;
    }
    std::puts("Render component validation, dynamic mesh ownership and texture sharing passed.");
    return 0;
}
