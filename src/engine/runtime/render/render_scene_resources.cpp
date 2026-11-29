#include "runtime/render/render_system.hpp"
#include "runtime/render/vsm/virtual_shadow_pass.hpp"
#include "runtime/render/vsm/vsm_types.hpp"

#include "runtime/font/font_system.hpp"
#include "runtime/performance/function_profile.hpp"
#include "runtime/performance/profiling.hpp"
#include "runtime/render/passes/meshlet_cull_pass.hpp"
#include "runtime/render/render_surface.hpp"
#include "runtime/render/scene_gpu_resources.hpp"
#include "runtime/render/scene_render_query.hpp"
#include "runtime/render/scene_render_settings.hpp"
#include "runtime/resource/mesh_storage.hpp"
#include "runtime/resource/resource.hpp"
#include "runtime/resource/types/mesh_resource.hpp"
#include "runtime/scene/camera_math.hpp"
#include "runtime/scene/ecs_scene.hpp"
#include "runtime/scene/ecs_storage.hpp"
#include "runtime/scene/environment_component.hpp"
#include "runtime/scene/mesh_renderer.hpp"
#include "runtime/scene/mesh_renderer_runtime.hpp"
#include "runtime/scene/planar_reflection_component.hpp"
#include "runtime/scene/scene.hpp"
#include "runtime/scene/transform.hpp"
#include "runtime/task/task_system.hpp"
#include "runtime/ui/ui_system.hpp"
#include "runtime/utils/transform_math.hpp"
#include "runtime/world/world_system.hpp"
#include <algorithm>
#include <bit>
#include <bx/math.h>
#include <chrono>
#include <cmath>
#include <limits>
#include <string>

namespace engine
{
using PreparationClock = std::chrono::steady_clock;

bool RenderSystem::RenderPreparation::request_texture(ResourceLoader* loader, ResourceHandle handle)
{
    ENGINE_PROFILE_FUNCTION();
    const TextureResource* source = nullptr;
    if (!loader || loader->get(handle, source) != ResourceError::none)
    {
        return false;
    }
    if (ready_textures.contains(source) || textures.contains(source))
    {
        return true;
    }
    auto work = std::make_shared<render_detail::TexturePrepareWork>();
    if (!work->source.retain(loader, handle))
    {
        return false;
    }
    work->generation = generation;
    textures.emplace(source, std::move(work));
    return true;
}

void RenderSystem::RenderPreparation::detach_observers() noexcept
{
    ENGINE_PROFILE_FUNCTION();
    if (observed_world && observed_world->is_initialized() &&
        observed_world->epoch() == world_epoch)
    {
        flecs::world current(observed_world->native_world());
        for (auto id : observers)
        {
            current.entity(id).destruct();
        }
    }
    observers.clear();
    observed_world = nullptr;
}

RenderPrepareStatus RenderSystem::prepare_resources(RenderPrepareProgress& output,
                                                    double max_seconds, Camera camera)
{
    ENGINE_PROFILE_ZONE("Render.prepareSceneResources");
    output = {};
    if (!preparation_)
    {
        preparation_ = std::make_unique<RenderPreparation>();
    }
    auto& state = *preparation_;
    const auto fail = [&](std::string_view error)
    {
        ENGINE_PROFILE_FUNCTION_PROBE();
        state.error = error;
        state.status = RenderPrepareStatus::failed;
        return state.status;
    };
    if (!is_initialized() || (camera.instance_id() != 0 && !camera) ||
        !std::isfinite(max_seconds) || max_seconds <= 0)
    {
        return fail("Invalid render preparation request");
    }
    const auto begin = PreparationClock::now();
    const auto seconds = std::min(max_seconds, config_.prepare_seconds_per_step);
    std::uint32_t items = 0;
    std::uint64_t uploaded = 0;
    const auto budget = [&]
    {
        ENGINE_PROFILE_FUNCTION_PROBE();
        return items < config_.prepare_items_per_step &&
               (items == 0 ||
                std::chrono::duration<double>(PreparationClock::now() - begin).count() < seconds);
    };
    if (!renderer_initialized_ || (world_ && (!world_->scenes().empty() || scope_preparing_scene_)))
    {
        const auto prepared = prepare_frame();
        if (prepared == render_detail::FramePrepareStatus::failed)
        {
            return fail("Render surface preparation failed");
        }
        if (prepared == render_detail::FramePrepareStatus::deferred)
        {
            output = state.progress;
            if (state.status != RenderPrepareStatus::failed)
            {
                state.status = RenderPrepareStatus::preparing;
            }
            return state.status;
        }
    }
    collect_preparation(false);
    std::vector<std::uint64_t> scenes;
    if (world_)
    {
        for (const auto& scene : world_->scenes())
        {
            scenes.push_back(scene->id());
        }
    }
    for (const auto& [id, value] : scope_preparations_)
    {
        (void)value;
        if (auto* candidate = world_ ? world_->scope_candidate(id) : nullptr)
        {
            if (std::find(scenes.begin(), scenes.end(), candidate->id()) == scenes.end())
            {
                scenes.push_back(candidate->id());
            }
        }
    }
    std::sort(scenes.begin(), scenes.end());
    const auto epoch = world_ ? world_->epoch() : 0;
    if (state.observed_world != world_ || state.world_epoch != epoch ||
        (!state.scenes.empty() && scenes.empty()))
    {
        if (state.observed_world || scene_resources_)
        {
            release_scene();
        }
        state.scenes = std::move(scenes);
        state.world_epoch = epoch;
        state.observed_world = world_;
        state.discover = true;
        state.ibl_dirty = true;
    }
    else if (state.scenes != scenes && state.status != RenderPrepareStatus::failed)
    {
        // Shared in-flight resources survive independent scope publication.
        state.scenes = std::move(scenes);
        state.progress.generation = ++state.generation;
        state.progress.discovery_complete = false;
        state.status = RenderPrepareStatus::preparing;
        state.discover = true;
        state.ibl_dirty = true;
    }
    if (state.status == RenderPrepareStatus::failed)
    {
        state.status = RenderPrepareStatus::preparing;
    }
    if (state.status == RenderPrepareStatus::idle)
    {
        ++state.generation;
        state.status = RenderPrepareStatus::preparing;
        state.progress.generation = state.generation;
    }
    if (!world_ || state.scenes.empty())
    {
        state.progress.discovery_complete = true;
        state.status = RenderPrepareStatus::ready;
        output = state.progress;
        return state.status;
    }
    {
        ENGINE_PROFILE_ZONE("Render.prepareSynchronize");
        if (!world_->refresh_scene_state() || (ui_ && !ui_->synchronize()))
        {
            return fail("Cannot synchronize scene state");
        }
    }
    const auto selected_camera = camera                   ? camera
                                 : scope_preparing_scene_ ? scope_preparing_scene_->active_camera()
                                 : world_->scene()        ? world_->scene()->active_camera()
                                                          : Camera{};
    if (!scene_resources_ && state.status == RenderPrepareStatus::ready &&
        state.dirty_nodes.empty() && !state.ibl_dirty && !state.discover &&
        !render_detail::drawable_scene(*world_, camera, !extensions_.empty(),
                                       scope_preparing_scene_))
    {
        output = state.progress;
        return state.status;
    }
    if (!scene_resources_)
    {
        scene_resources_ = std::make_unique<SceneGpuResources>();
        if (!scene_resources_->initialize())
        {
            return fail("Cannot initialize scene GPU resources");
        }
    }
    auto& resources = *scene_resources_;
    auto* target_scene = scope_preparing_scene_ ? scope_preparing_scene_ : world_->scene();
    const auto target_id = target_scene ? render_detail::target_scope(*target_scene) : 0;
    const auto creation_scope = SceneScopeId{epoch, target_id};
    const auto creation_scene = target_scene ? target_scene->id() : 0;
    resources.select_targets(target_id);
    auto& targets = resources.targets();
    if (targets.camera_instance != selected_camera.instance_id())
    {
        targets.camera_instance = selected_camera.instance_id();
        targets.ibl_dirty = true;
        state.status = RenderPrepareStatus::preparing;
    }
    if (budget())
    {
        const auto retired =
            std::find_if(resources.pass_targets.begin(), resources.pass_targets.end(),
                         [&](const auto& entry)
                         {
                             ENGINE_PROFILE_FUNCTION_PROBE();
                             return entry.first != target_id &&
                                    (!world_->scope_candidate({world_->epoch(), entry.first}) ||
                                     (target_scene == world_->scene() &&
                                      world_->scope_candidate({world_->epoch(), entry.first}) ==
                                          world_->scene()));
                         });
        if (retired != resources.pass_targets.end())
        {
            ++items;
            for (auto* source : retired->second->ibl_sources)
            {
                if (source)
                {
                    state.release_texture(resources, source);
                }
            }
            resources.pass_targets.erase(retired);
        }
    }
    const auto includes = [&](std::uint64_t id)
    {
        ENGINE_PROFILE_FUNCTION_PROBE();
        flecs::world ecs(world_->native_world());
        const auto entity = ecs.entity(id);
        if (!entity.is_alive())
        {
            return false;
        }
        const auto* runtime = entity.try_get<ecs_detail::NodeRuntime>();
        return runtime && (target_scene == world_->scene() ? entity.has<ecs_detail::Published>()
                                                           : runtime->scope_scene == target_scene);
    };
    if (state.ibl_dirty)
    {
        for (auto& [id, target] : resources.pass_targets)
        {
            (void)id;
            target->ibl_dirty = true;
        }
        state.ibl_dirty = false;
    }
    if (state.observers.empty())
    {
        flecs::world current(world_->native_world());
        auto* pending = &state;
        const auto dirty = [pending](std::uint64_t id)
        {
            ENGINE_PROFILE_FUNCTION_PROBE();
            pending->dirty_nodes.insert(id);
            pending->progress.discovery_complete = false;
            if (pending->status == RenderPrepareStatus::ready)
            {
                pending->status = RenderPrepareStatus::preparing;
            }
        };
        state.observers.push_back(
            current.observer()
                .with<ecs_detail::NodeRuntime>()
                .event<Component>()
                .run(
                    [pending, dirty](flecs::iter& it)
                    {
                        ENGINE_PROFILE_FUNCTION_PROBE();
                        while (it.next())
                        {
                            const auto* value = it.param<Component>();
                            if (value && value->type() == ComponentType::MeshRendererData)
                            {
                                dirty(value->node().id());
                            }
                            if (value && value->type() == ComponentType::EnvironmentData)
                            {
                                pending->ibl_dirty = true;
                                dirty(value->node().id());
                            }
                        }
                    })
                .id());
        state.observers.push_back(current.observer()
                                      .with<ecs_detail::NodeRuntime>()
                                      .event<Node>()
                                      .run(
                                          [pending, dirty](flecs::iter& it)
                                          {
                                              ENGINE_PROFILE_FUNCTION_PROBE();
                                              while (it.next())
                                              {
                                                  pending->ibl_dirty = true;
                                                  for (auto row : it)
                                                  {
                                                      std::vector<flecs::entity> descendants;
                                                      const auto mark = [&](flecs::entity entity)
                                                      {
                                                          ENGINE_PROFILE_FUNCTION_PROBE();
                                                          dirty(entity.id());
                                                          entity.children(
                                                              [&](flecs::entity child)
                                                              {
                                                                  ENGINE_PROFILE_FUNCTION_PROBE();
                                                                  descendants.push_back(child);
                                                              });
                                                      };
                                                      mark(it.entity(row));
                                                      while (!descendants.empty())
                                                      {
                                                          const auto child = descendants.back();
                                                          descendants.pop_back();
                                                          mark(child);
                                                      }
                                                  }
                                              }
                                          })
                                      .id());
        state.observers.push_back(current.observer()
                                      .with<ecs_detail::Published>()
                                      .event(flecs::OnAdd)
                                      .event(flecs::OnRemove)
                                      .run(
                                          [pending, dirty](flecs::iter& it)
                                          {
                                              ENGINE_PROFILE_FUNCTION_PROBE();
                                              while (it.next())
                                              {
                                                  pending->ibl_dirty = true;
                                                  for (auto row : it)
                                                  {
                                                      dirty(it.entity(row).id());
                                                  }
                                              }
                                          })
                                      .id());
        state.observers.push_back(current.observer()
                                      .with<ecs_detail::ComponentStorage<MeshRenderer::Data>>()
                                      .with<ecs_detail::Published>()
                                      .event(flecs::OnAdd)
                                      .event(flecs::OnRemove)
                                      .run(
                                          [dirty](flecs::iter& it)
                                          {
                                              ENGINE_PROFILE_FUNCTION_PROBE();
                                              while (it.next())
                                              {
                                                  for (auto row : it)
                                                  {
                                                      dirty(it.entity(row).id());
                                                  }
                                              }
                                          })
                                      .id());
        state.observers.push_back(
            current.observer()
                .with<ecs_detail::ComponentStorage<EnvironmentComponent::Data>>()
                .with<ecs_detail::Published>()
                .event(flecs::OnAdd)
                .event(flecs::OnRemove)
                .run(
                    [pending, dirty](flecs::iter& it)
                    {
                        ENGINE_PROFILE_FUNCTION_PROBE();
                        while (it.next())
                        {
                            pending->ibl_dirty = true;
                            for (auto row : it)
                            {
                                dirty(it.entity(row).id());
                            }
                        }
                    })
                .id());
    }
    if (state.discover)
    {
        // 首次登记或层级可见性改变时建立实体集合；日常资源改变由通知定位。
        for (const auto& mesh : resources.meshes)
        {
            state.dirty_nodes.insert(mesh.node_id);
        }
        auto query = flecs::world(world_->native_world())
                         .query_builder<const ecs_detail::ComponentStorage<MeshRenderer::Data>>()
                         .with<ecs_detail::NodeRuntime>()
                         .build();
        query.each(
            [&](flecs::entity entity, const auto&)
            {
                ENGINE_PROFILE_FUNCTION_PROBE();
                const auto* runtime = entity.try_get<ecs_detail::NodeRuntime>();
                bool included = entity.has<ecs_detail::Published>();
                for (const auto& [scope, value] : scope_preparations_)
                {
                    (void)value;
                    const auto* candidate = world_->scope_candidate(scope);
                    included = included || (runtime && runtime->scope_scene == candidate);
                }
                if (included)
                {
                    state.dirty_nodes.insert(entity.id());
                }
            });
        state.discover = false;
    }
    auto* loader = world_->resource_loader();
    // A blocking scope may contain thousands of dirty meshes. Once this scope discovers a
    // pending texture, leave part of the slice for the decoder queue and completed uploads.
    const bool overlap_textures = scope_preparing_scene_ && tasks_ &&
                                  config_.prepare_items_per_step > 1;
    bool has_pending_texture = false;
    const auto discovery_budget = [&]
    {
        if (!has_pending_texture)
        {
            return budget();
        }
        return items < (config_.prepare_items_per_step + std::uint64_t{1}) / 2 &&
               PreparationClock::now() - begin < std::chrono::duration<double>(seconds * 0.5);
    };
    {
        ENGINE_PROFILE_ZONE("Render.prepareDirtyMeshes");
        while (discovery_budget())
        {
            const auto pending_node =
                std::find_if(state.dirty_nodes.begin(), state.dirty_nodes.end(), [&](auto id)
                             {
                    ENGINE_PROFILE_FUNCTION_PROBE();
                    return includes(id) || !ecs_is_alive(world_->native_world(), id);
                });
            if (pending_node == state.dirty_nodes.end())
            {
                break;
            }
            ++items;
            const auto id = *pending_node;
            state.dirty_nodes.erase(pending_node);
            auto node = world_->find_node(id);
            if (!node)
            {
                for (const auto& [scope, value] : scope_preparations_)
                {
                    (void)value;
                    auto* candidate = world_->scope_candidate(scope);
                    if (candidate && (node = candidate->find_node(id)))
                    {
                        break;
                    }
                }
            }
            const auto renderer = node.get_component<MeshRenderer>();
            auto found = resources.mesh_index.lower_bound({epoch, id, 0});
            const bool exists = found != resources.mesh_index.end() &&
                                found->first.world_epoch == epoch && found->first.entity == id;
            auto* mesh = exists ? &resources.meshes[found->second] : nullptr;
            std::vector<const Resource*> previous_textures;
            std::vector<const schema::ShaderDataT*> previous_programs;
            const Resource* previous_geometry = nullptr;
            if (mesh)
            {
                previous_textures = mesh->textures;
                previous_programs = mesh->programs;
                previous_geometry = mesh->geometry ? mesh->geometry->resource.get() : nullptr;
            }
            if (mesh && !mesh->materials.empty() && !resources.retained_meshes.contains(id))
            {
                for (auto* source : mesh->textures)
                {
                    state.retain_texture(resources, source);
                }
                for (auto* source : mesh->programs)
                {
                    ++state.program_users[source];
                }
                resources.retained_meshes.emplace(id, std::move(*mesh));
            }
            const bool visible = renderer && renderer.active() && renderer.visible_in_hierarchy() &&
                                 !ecs_detail::component_runtime(renderer)->geometry_removed_;
            if (!visible)
            {
                if (const auto retained = resources.retained_meshes.find(id);
                    retained != resources.retained_meshes.end())
                {
                    for (auto* source : retained->second.textures)
                    {
                        state.release_texture(resources, source);
                    }
                    for (auto* source : retained->second.programs)
                    {
                        if (--state.program_users[source] == 0)
                        {
                            state.unused_programs.insert(source);
                        }
                    }
                    resources.retained_meshes.erase(retained);
                }
                state.remove_material(id);
                if (exists)
                {
                    const auto index = found->second;
                    resources.mesh_index.erase(found);
                    const auto instance = resources.meshes[index].instance_id;
                    const auto old_lod = [instance](const auto& entry)
                    {
                        ENGINE_PROFILE_FUNCTION_PROBE();
                        return entry.first.first == instance;
                    };
                    std::erase_if(resources.selected_lods, old_lod);
                    std::erase_if(resources.selected_lod_revisions, old_lod);
                    if (index + 1 != resources.meshes.size())
                    {
                        resources.meshes[index] = std::move(resources.meshes.back());
                        const auto& moved = resources.meshes[index];
                        resources.mesh_index[{epoch, moved.node_id, moved.instance_id}] = index;
                    }
                    resources.meshes.pop_back();
                }
                mesh = nullptr;
            }
            else
            {
                const Resource* source = nullptr;
                const auto* data = renderer.mesh_data();
                if (!data || !loader ||
                    loader->get(renderer.mesh_resource(), source) != ResourceError::none)
                {
                    return fail("Mesh binding is not loaded");
                }
                if (!exists)
                {
                    resources.meshes.emplace_back();
                    mesh = &resources.meshes.back();
                }
                else if (mesh->instance_id != renderer.instance_id())
                {
                    resources.mesh_index.erase(found);
                }
                if (mesh->instance_id != renderer.instance_id() ||
                    mesh->revision != renderer.mesh_revision())
                {
                    auto geometry = resources.geometries[source].lock();
                    if (!geometry)
                    {
                        geometry = std::make_shared<render_detail::GpuGeometry>();
                        auto* pages = render_detail::meshlet_index_compaction_supported()
                                          ? &resources.static_vertex_pages
                                          : nullptr;
                        if (!geometry->create(renderer, pages, resources.static_indices, gpu_memory_.get(), creation_scope,
                                              creation_scene))
                        {
                            return fail("Cannot create GPU geometry");
                        }
                        resources.geometries[source] = geometry;
                    }
                    if (!mesh->create(renderer, std::move(geometry)))
                    {
                        return fail("Cannot create GPU mesh instance");
                    }
                }
                resources.mesh_index[{epoch, id, renderer.instance_id()}] =
                    mesh - resources.meshes.data();
                const auto* runtime =
                    flecs::world(world_->native_world()).entity(id).try_get<MeshRendererRuntime>();
                if (!runtime || !mesh->update_deformation(*runtime, resources.skinning))
                {
                    return fail("Cannot prepare mesh deformation");
                }
                mesh->textures.clear();
                mesh->programs.clear();
                mesh->materials.clear();
                state.queue_material(id, nullptr);
                const auto texture = [&](ResourceHandle handle)
                {
                    ENGINE_PROFILE_FUNCTION_PROBE();
                    const Resource* source = nullptr;
                    if (!loader || loader->get(handle, source) != ResourceError::none ||
                        !state.request_texture(loader, handle))
                    {
                        return false;
                    }
                    if (std::find(mesh->textures.begin(), mesh->textures.end(), source) ==
                        mesh->textures.end())
                    {
                        mesh->textures.push_back(source);
                    }
                    return true;
                };
                if (renderer.lightmap_resource().id && !texture(renderer.lightmap_resource()))
                {
                    return fail("Lightmap binding is not loaded");
                }
                std::set<std::size_t> slots;
                if (data->submeshes.empty())
                {
                    slots.insert(0);
                }
                for (const auto& submesh : data->submeshes)
                {
                    slots.insert(submesh.material_slot());
                }
                for (const auto& lod : data->lods)
                {
                    for (const auto& range : lod->submeshes)
                    {
                        slots.insert(range.material_slot());
                    }
                }
                for (auto slot : slots)
                {
                    const auto material = renderer.material(slot);
                    const auto* shader = material.shader_data();
                    if (!material || !shader)
                    {
                        return fail("Material or shader binding is not loaded");
                    }
                    auto [program, inserted] = resources.programs.try_emplace(shader);
                    if (inserted && !program->second.resource.retain(loader, material.shader()))
                    {
                        return fail("Shader binding is not loaded");
                    }
                    if (inserted)
                    {
                        state.pending_programs.insert(shader);
                    }
                    if (std::find(mesh->programs.begin(), mesh->programs.end(), shader) ==
                        mesh->programs.end())
                    {
                        mesh->programs.push_back(shader);
                    }
                    for (const auto& sampler : shader->samplers)
                    {
                        if (sampler->source == schema::ShaderTextureSource::resource &&
                            !texture(material.texture(sampler->name)))
                        {
                            return fail("Material texture binding is not loaded");
                        }
                    }
                }
            }
            const auto update_users =
                [](auto& users, auto& unused, const auto& previous, const auto& next)
            {
                    ENGINE_PROFILE_FUNCTION_PROBE();
                for (auto key : previous)
                {
                    if (std::find(next.begin(), next.end(), key) == next.end() && --users[key] == 0)
                    {
                        unused.insert(key);
                    }
                }
                for (auto key : next)
                {
                    if (std::find(previous.begin(), previous.end(), key) == previous.end())
                    {
                        ++users[key];
                        unused.erase(key);
                    }
                }
            };
            for (auto* source : previous_textures)
            {
                if (!mesh || std::find(mesh->textures.begin(), mesh->textures.end(), source) ==
                                 mesh->textures.end())
                {
                    state.release_texture(resources, source);
                }
            }
            if (mesh)
            {
                for (auto* source : mesh->textures)
                {
                    if (overlap_textures && !has_pending_texture && state.textures.contains(source))
                    {
                        has_pending_texture = true;
                    }
                    if (std::find(previous_textures.begin(), previous_textures.end(), source) ==
                        previous_textures.end())
                    {
                        state.retain_texture(resources, source);
                    }
                }
            }
            update_users(state.program_users, state.unused_programs, previous_programs,
                         mesh ? mesh->programs : std::vector<const schema::ShaderDataT*>{});
            if (previous_geometry)
            {
                const auto old = resources.geometries.find(previous_geometry);
                if (old != resources.geometries.end() && old->second.expired())
                {
                    resources.geometries.erase(old);
                }
            }
        }
    }
    if (targets.ibl_dirty && budget())
    {
        ++items;
        if (!resources.collect_ibl(
                scope_preparing_scene_ ? scope_preparing_scene_ : world_->scene(), state))
        {
            return fail("Invalid IBL resource binding");
        }
        targets.ibl_dirty = false;
    }
    // 本次节点与 IBL 更新完成后建立局部集合，后续上传、进度和就绪判断共用。
    // 不为每项资源重新遍历所有网格，也不跨调用缓存场景或 ECS 借用数据。
    std::set<const Resource*> required_textures(targets.ibl_sources.begin(),
                                                targets.ibl_sources.end());
    std::set<const schema::ShaderDataT*> required_programs;
    std::uint32_t instances_total = 0;
    std::uint32_t instances_ready = 0;
    {
        ENGINE_PROFILE_ZONE("Render.prepareResourceSet");
        for (const auto& mesh : resources.meshes)
        {
            if (includes(mesh.node_id))
            {
                ++instances_total;
                instances_ready += !state.dirty_nodes.contains(mesh.node_id) &&
                                   !state.pending_materials.contains(mesh.node_id);
                required_textures.insert(mesh.textures.begin(), mesh.textures.end());
                required_programs.insert(mesh.programs.begin(), mesh.programs.end());
            }
        }
    }
    const auto required_texture = [&](const Resource* source)
    {
        ENGINE_PROFILE_FUNCTION_PROBE();
        return required_textures.contains(source);
    };
    const auto required_program = [&](const schema::ShaderDataT* source)
    {
        ENGINE_PROFILE_FUNCTION_PROBE();
        return required_programs.contains(source);
    };
    {
        ENGINE_PROFILE_ZONE("Render.prepareRetireResources");
        while (!state.unused_textures.empty() && budget())
        {
            ++items;
            const auto source = *state.unused_textures.begin();
            const auto work = state.textures.find(source);
            if (work != state.textures.end())
            {
                state.retired_work.push_back(std::move(work->second));
                state.textures.erase(work);
            }
            state.ready_textures.erase(source);
            state.decoded_blocks.erase(source);
            state.uploaded_bytes.erase(source);
            state.upload_total.erase(source);
            resources.textures.erase(source);
            state.texture_users.erase(source);
            state.unused_textures.erase(state.unused_textures.begin());
        }
        while (!state.unused_programs.empty() && budget())
        {
            ++items;
            const auto source = *state.unused_programs.begin();
            state.pending_programs.erase(source);
            resources.programs.erase(source);
            state.program_users.erase(source);
            state.unused_programs.erase(state.unused_programs.begin());
        }
    }
    {
        ENGINE_PROFILE_ZONE("Render.preparePrograms");
        while (discovery_budget())
        {
            const auto pending_program = std::find_if(
                state.pending_programs.begin(), state.pending_programs.end(), required_program);
            if (pending_program == state.pending_programs.end())
            {
                break;
            }
            ++items;
            const auto source = *pending_program;
            auto& program = resources.programs.find(source)->second;
            auto retained = std::move(program.resource);
            if (!program.create(*source))
            {
                return fail("Cannot create GPU program");
            }
            program.resource = std::move(retained);
            state.pending_programs.erase(pending_program);
            state.wake_materials(program.resource.get());
        }
    }
    // 每个工作项拥有稳定源获取。预算计入正在执行及已完成等待上传的缓冲。
    {
        ENGINE_PROFILE_ZONE("Render.prepareTextureJobs");
        for (auto item = state.textures.begin(); item != state.textures.end() && budget();)
        {
            if (!required_texture(item->first))
            {
                ++item;
                continue;
            }
            auto& work = *item->second;
            if (uploaded >= config_.upload_bytes_per_step)
            {
                break;
            }
            if (!work.reserved_bytes)
            {
                if (state.active_jobs >= config_.texture_batch_size)
                {
                    ++item;
                    continue;
                }
                work.part.mip = work.mip;
                work.part.face = work.face;
                work.part.byte_offset = work.byte_offset;
                const bool native = work.source.data<TextureResource>()->encoding ==
                                    schema::TextureEncoding::native;
                const auto maximum = native ? std::min<std::uint64_t>(config_.texture_staging_bytes,
                                                                      config_.upload_bytes_per_step)
                                            : config_.texture_staging_bytes;
                if (!work.part.describe(loader, work.source.handle(), *bgfx::getCaps(), maximum))
                {
                    return fail(
                        "Unsupported texture format or indivisible mip exceeds staging budget");
                }
                const auto available = config_.texture_staging_bytes - state.reserved_staging_bytes();
                if (work.part.bytes > available)
                {
                    ++item;
                    continue;
                }
                if (!tasks_ && !native)
                {
                    return fail("Incremental Basis preparation requires a render task domain");
                }
                work.reserved_bytes = work.part.batch_size(
                    std::min<std::uint64_t>(available, maximum));
                state.upload_total[item->first] += work.reserved_bytes;
                state.staging_bytes += work.reserved_bytes;
                ++state.active_jobs;
                ++items;
                if (tasks_)
                {
                    std::weak_ptr<render_detail::TexturePrepareWork> weak = item->second;
                    work.completion = tasks_->submit("Render.texturePrepare",
                                                     [weak]
                                                     {
                                                         ENGINE_PROFILE_FUNCTION_PROBE();
                                                         const auto owned = weak.lock();
                                                         return owned && owned->part.prepare(owned->reserved_bytes);
                                                     });
                    if (!work.completion.valid())
                    {
                        return fail("Render task submission was rejected");
                    }
                }
                else
                {
                    work.prepared = work.part.prepare(work.reserved_bytes);
                    if (!work.prepared)
                    {
                        return fail("Texture preparation failed");
                    }
                }
            }
            if (work.completion.valid())
            {
                if (work.completion.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
                {
                    ++item;
                    continue;
                }
                work.prepared = work.completion.get();
                if (!work.prepared)
                {
                    return fail("Texture preparation failed");
                }
            }
            if (!budget())
            {
                break;
            }
            const auto remaining = config_.upload_bytes_per_step - uploaded;
            // A caller can reduce its per-step upload budget between preparing and consuming a chain.
            if (work.part.initial_image && work.reserved_bytes > config_.upload_bytes_per_step)
            {
                work.part.initial_image = false;
            }
            if (work.part.initial_image && work.reserved_bytes > remaining)
            {
                ++item;
                continue;
            }
            auto [texture, inserted] = resources.textures.try_emplace(item->first);
            if (inserted && !texture->second.create(work.part, gpu_memory_.get(), creation_scope,
                                                     creation_scene, state.queued_image_bytes))
            {
                return fail("Cannot create GPU texture");
            }
            if (work.part.initial_image)
            {
                ++items;
                uploaded += work.reserved_bytes;
                state.uploaded_bytes[item->first] += work.reserved_bytes;
                state.decoded_blocks[item->first] += work.part.data->mip_count;
                work.mip = work.part.data->mip_count;
            }
            else
            {
                const auto bytes = render_detail::texture_region_bytes(
                    work.part, work.part.byte_offset + work.uploaded,
                    std::min<std::uint64_t>(remaining, work.part.bytes - work.uploaded));
                if (!bytes)
                {
                    if (!uploaded)
                    {
                        return fail("Upload budget is smaller than one texture block");
                    }
                    break;
                }
                render_detail::PreparedTexture part;
                part.data = work.part.data;
                part.format = work.part.format;
                part.mip = work.part.mip;
                part.face = work.part.face;
                part.byte_offset = work.part.byte_offset + work.uploaded;
                part.bytes = bytes;
                part.view = work.part.view.subspan(work.batch_offset + work.uploaded, bytes);
                if (!texture->second.upload(part))
                {
                    return fail("Cannot upload prepared texture range");
                }
                ++items;
                uploaded += bytes;
                state.uploaded_bytes[item->first] += bytes;
                work.uploaded += bytes;
                if (work.uploaded != work.part.bytes)
                {
                    ++item;
                    continue;
                }
                ++state.decoded_blocks[item->first];
                work.uploaded = 0;
                work.batch_offset += work.part.bytes;
                work.part.advance();
                if (work.batch_offset < work.reserved_bytes)
                {
                    // Each mip/face still consumes one upload item and observes the step budget.
                    continue;
                }
                work.mip = work.part.mip;
                work.face = work.part.face;
                work.byte_offset = work.part.byte_offset;
            }
            const bool complete = work.mip == work.part.data->mip_count;
            state.staging_bytes -= work.reserved_bytes;
            --state.active_jobs;
            work.reserved_bytes = 0;
            work.batch_offset = 0;
            work.prepared = false;
            work.part = {};
            if (complete)
            {
                state.ready_textures.insert(item->first);
                state.wake_materials(item->first);
                item = state.textures.erase(item);
            }
            else
            {
                ++item;
            }
        }
    }
    for (std::size_t index = 0; index < targets.ibl_sources.size(); ++index)
    {
        const auto found = resources.textures.find(targets.ibl_sources[index]);
        resources.targets().ibl_textures[index] =
            found == resources.textures.end() ? nullptr : &found->second;
    }
    {
        ENGINE_PROFILE_ZONE("Render.prepareMaterialBindings");
        auto& candidates = state.material_waiters[nullptr];
        for (auto item = candidates.begin(); item != candidates.end() && budget();)
        {
            const auto id = *item++;
            if (!includes(id) || state.dirty_nodes.contains(id))
            {
                continue;
            }
            const auto node = target_scene == world_->scene() ? world_->find_node(id)
                                                              : target_scene->find_node(id);
            const auto renderer = node.get_component<MeshRenderer>();
            const auto found = resources.mesh_index.find({epoch, id, renderer.instance_id()});
            if (!renderer || found == resources.mesh_index.end())
            {
                return fail("Material owner changed during preparation");
            }
            auto& mesh = resources.meshes[found->second];
            const auto texture = std::ranges::find_if(mesh.textures, [&](const Resource* source)
                                                      { return state.textures.contains(source); });
            if (texture != mesh.textures.end())
            {
                state.queue_material(id, *texture);
                continue;
            }
            const auto shader = std::ranges::find_if(mesh.programs, [&](const auto* source)
                                                     { return state.pending_programs.contains(source); });
            if (shader != mesh.programs.end())
            {
                state.queue_material(id, resources.programs.find(*shader)->second.resource.get());
                continue;
            }
            ++items;
            auto& bindings = mesh.materials;
            bindings.resize(renderer.material_count());
            std::set<std::size_t> used_slots;
            const auto* data = renderer.mesh_data();
            if (data->submeshes.empty())
            {
                used_slots.insert(0);
            }
            for (const auto& range : data->submeshes)
            {
                used_slots.insert(range.material_slot());
            }
            for (const auto& lod : data->lods)
            {
                for (const auto& range : lod->submeshes)
                {
                    used_slots.insert(range.material_slot());
                }
            }
            for (std::size_t slot = 0; slot < bindings.size(); ++slot)
            {
                const auto material = renderer.material(slot);
                const auto program = resources.programs.find(material.shader_data());
                if (!used_slots.contains(slot))
                {
                    // 未被子网格引用的槽仍参与原有全不透明/LOD 判断，但不分配 GPU 资源。
                    bindings[slot].blend = material.blend_mode();
                    continue;
                }
                if (program == resources.programs.end() ||
                    !program->second.prepare_material(material, resources.textures, bindings[slot]))
                {
                    return fail("Cannot prepare material binding");
                }
            }
            state.remove_material(id);
            ++instances_ready;
            if (const auto retained = resources.retained_meshes.find(id);
                retained != resources.retained_meshes.end())
            {
                for (auto* source : retained->second.textures)
                {
                    state.release_texture(resources, source);
                }
                for (auto* source : retained->second.programs)
                {
                    if (--state.program_users[source] == 0)
                    {
                        state.unused_programs.insert(source);
                    }
                }
                resources.retained_meshes.erase(retained);
            }
        }
    }
    // 目标按现有准备预算逐项推进；完成后稳定描述只做比较，不重新创建。
    RenderSettings rendering;
    if (!resolve_settings(rendering))
    {
        return fail("Cannot resolve render target settings");
    }
    render_detail::SceneRenderComponents components;
    LightSettings light;
    if (target_scene && render_detail::scene_render_components(*target_scene, components) &&
        components.shadow_light.get_settings(light) && light.cast_shadows &&
        light.shadow_method == schema::ShadowMethod::virtual_shadow_map)
    {
        const schema::VsmSettingsT defaults;
        if (!render_detail::vsm_supported(light.virtual_shadow ? *light.virtual_shadow : defaults,
                                          config_.vsm_physical_pages))
        {
            return fail("Virtual shadow maps are unsupported by the render device or page budget");
        }
    }
    {
        ENGINE_PROFILE_ZONE("Render.prepareMeshletGeometry");
        bool meshlet_demand = rendering.meshlet_culling_enabled;
        if (!meshlet_demand)
        {
            // Published active environment and preparing scopes share immutable geometry uploads.
            const auto inspect = [&](Scene* scene)
            {
                ENGINE_PROFILE_FUNCTION_PROBE();
                render_detail::SceneRenderComponents components;
                EnvironmentSettings environment;
                return scene && render_detail::scene_render_components(*scene, components) &&
                       components.environment.get_settings(environment) &&
                       environment.meshlet_culling_enabled;
            };
            meshlet_demand = inspect(world_->scene());
            for (const auto& [scope, record] : scope_preparations_)
            {
                (void)record;
                meshlet_demand = meshlet_demand || inspect(world_->scope_candidate(scope));
            }
        }
        meshlet_demand = meshlet_demand && render_detail::meshlet_supported();
        if (meshlet_demand)
        {
            if (!meshlet_culling_)
            {
                meshlet_culling_ = std::make_unique<render_detail::MeshletCullPass>();
            }
            if (!meshlet_culling_->prepare(config_))
            {
                return fail("Cannot prepare meshlet GPU work buffers");
            }
        }
        else if (meshlet_culling_)
        {
            meshlet_culling_->reset_scene();
        }
        const bool meshlet_debug =
            debug_requests_[static_cast<std::size_t>(RenderFeature::meshlet_colors)] &&
            render_detail::DebugDrawPass::supports_meshlet_colors();
        const bool meshlet_geometry_demand = meshlet_demand || meshlet_debug;
        for (auto& [source, weak] : resources.geometries)
        {
            (void)source;
            if (auto geometry = weak.lock())
            {
                if (!meshlet_geometry_demand)
                {
                    geometry->release_meshlets();
                    continue;
                }
                if (!meshlet_debug && geometry->meshlets_ready(true))
                {
                    geometry->release_meshlet_debug();
                }
                const auto* mesh = geometry->resource.data<MeshResource>();
                if (!mesh || !mesh->meshlets || geometry->meshlets_ready(meshlet_debug))
                {
                    continue;
                }
                const auto bytes = geometry->meshlet_upload_bytes(meshlet_debug);
                // Geometry creation is atomic. One oversized item can advance an otherwise
                // empty step; subsequent items wait for the next existing upload budget.
                if (!budget() ||
                    (uploaded != 0 && (uploaded >= config_.upload_bytes_per_step ||
                                       bytes > config_.upload_bytes_per_step - uploaded)))
                {
                    state.status = RenderPrepareStatus::preparing;
                    output = state.progress;
                    return state.status;
                }
                if (!geometry->prepare_meshlets(meshlet_debug))
                {
                    return fail("Cannot prepare meshlet geometry buffers");
                }
                uploaded += bytes;
                ++items;
            }
        }
    }
    const bool drawable = render_detail::drawable_scene(*world_, camera, !extensions_.empty(),
                                                        scope_preparing_scene_);
    if (!drawable && hdr_capture_status_ == SceneCaptureStatus::pending &&
        !resources.hdr_capture_pending)
    {
        cancel_hdr_capture();
    }
    std::array<Node, 2> plane_nodes{};
    std::array<std::uint16_t, 2> plane_widths{}, plane_heights{};
    std::vector<std::uint64_t> description{
        drawable,
        width_,
        height_,
        config_.msaa_samples,
        rendering.bloom_enabled,
        rendering.ao_enabled,
        rendering.ssr_enabled,
        std::bit_cast<std::uint32_t>(rendering.ssr_resolution_scale)};
    if (drawable)
    {
        double absolute_camera[16]{};
        float camera_world[16]{}, camera_view[16]{}, projection[16]{};
        CameraSettings lens;
        const auto transform = selected_camera.node().get_component<Transform>();
        if (!transform || !transform.world_matrix(absolute_camera) ||
            !selected_camera.get_settings(lens))
        {
            return fail("Cannot read render target observer");
        }
        const Vec3 origin{absolute_camera[12], absolute_camera[13], absolute_camera[14]};
        transform_math::relative(absolute_camera, origin, camera_world);
        if (!camera_detail::view_matrix(camera_world, camera_view) ||
            !camera_detail::projection_matrix(lens, static_cast<float>(width_) / height_,
                                              bgfx::getCaps()->homogeneousDepth, projection))
        {
            return fail("Cannot read render target observer");
        }
        bx::mtxInverse(camera_world, camera_view);
        std::vector<std::pair<double, Node>> planes;
        auto query = flecs::world(world_->native_world())
                         .query_builder<
                             const ecs_detail::ComponentStorage<PlanarReflectionComponent::Data>>()
                         .build();
        query.each(
            [&](flecs::entity entity, const auto&)
            {
                ENGINE_PROFILE_FUNCTION_PROBE();
                auto node = render_detail::scope_node(*target_scene, entity.id());
                const auto plane = node.get_component<PlanarReflectionComponent>();
                const auto mesh = node.get_component<MeshRenderer>();
                const auto pose = node.get_component<Transform>();
                double matrix[16]{};
                if (plane && plane.active() && plane.visible_in_hierarchy() && mesh &&
                    mesh.active() && mesh.visible_in_hierarchy() &&
                    selected_camera.mesh_visible(mesh.instance_id()) && pose &&
                    pose.world_matrix(matrix))
                {
                    planes.emplace_back(std::hypot(matrix[12] - origin.x(), matrix[13] - origin.y(),
                                                   matrix[14] - origin.z()),
                                        node);
                }
            });
        std::sort(
            planes.begin(), planes.end(), [](const auto& a, const auto& b)
            {
                ENGINE_PROFILE_FUNCTION_PROBE();
                return a.first == b.first ? a.second.id() < b.second.id() : a.first < b.first;
            });
        for (std::size_t index = 0; index < plane_nodes.size(); ++index)
        {
            if (index < std::min<std::size_t>(planes.size(), config_.maximum_planar_reflections))
            {
                PlanarReflectionSettings options;
                plane_nodes[index] = planes[index].second;
                if (!plane_nodes[index].get_component<PlanarReflectionComponent>().get_settings(
                        options))
                {
                    return fail("Cannot read reflection target settings");
                }
                double absolute_plane[16]{};
                float plane_world[16]{};
                if (!plane_nodes[index].get_component<Transform>().world_matrix(absolute_plane))
                {
                    return fail("Cannot read reflection transform");
                }
                transform_math::relative(absolute_plane, origin, plane_world);
                if (!resources.targets().planar[index].mirror(plane_world, camera_world, projection,
                                                              options.clip_bias))
                {
                    plane_nodes[index] = {};
                    continue;
                }
                plane_widths[index] = static_cast<std::uint16_t>(
                    std::max(1.0F, std::ceil(width_ * options.resolution_scale)));
                plane_heights[index] = static_cast<std::uint16_t>(
                    std::max(1.0F, std::ceil(height_ * options.resolution_scale)));
            }
        }
    }
    for (std::size_t index = 0; index < plane_nodes.size(); ++index)
    {
        description.push_back(plane_nodes[index].id());
        description.push_back(plane_widths[index]);
        description.push_back(plane_heights[index]);
    }
    const bool capture_active = capture_status_ == SceneCaptureStatus::pending;
    description.push_back(hdr_capture_status_ == SceneCaptureStatus::pending);
    description.push_back(capture_active);
    description.push_back(capture_active ? capture_request_.width : 0);
    description.push_back(capture_active ? capture_request_.height : 0);
    if (targets.description != description)
    {
        targets.description = std::move(description);
        targets.stage = 0;
    }
    constexpr std::size_t target_steps = 10;
    {
        ENGINE_PROFILE_ZONE("Render.preparePassTargets");
        while (targets.stage < target_steps && budget())
        {
            ++items;
            bool ready = true;
            const auto width = static_cast<std::uint16_t>(width_);
            const auto height = static_cast<std::uint16_t>(height_);
            switch (targets.stage)
            {
            case 0:
                ready = !drawable || resources.targets().shadow.prepare(config_.shadow_atlas_size);
                break;
            case 1:
                ready = !drawable || resources.targets().surface_pass.prepare(
                                         width, height, rendering.ssr_enabled);
                break;
            case 2:
                ready = !drawable || resources.targets().hdr_post_process.prepare(
                                         width, height, rendering.bloom_enabled,
                                         config_.msaa_samples, rendering.ssr_enabled);
                break;
            case 3:
                if (drawable && rendering.ao_enabled)
                {
                    ready = resources.targets().ambient_occlusion.prepare(width, height);
                }
                else
                {
                    resources.targets().ambient_occlusion.release();
                }
                break;
            case 4:
                ready =
                    !drawable || resources.targets().reflections.prepare(width, height, rendering);
                break;
            case 5:
                ready =
                    !drawable || resources.targets().clusters[2].prepare(config_, width, height, 0);
                break;
            case 6:
            case 7:
            {
                const auto index = targets.stage - 6;
                auto& target = resources.targets().planar[index];
                if (plane_nodes[index])
                {
                    ready = target.prepare(plane_widths[index], plane_heights[index],
                                           config_.msaa_samples) &&
                            resources.targets().clusters[index].prepare(
                                config_, plane_widths[index], plane_heights[index], 0);
                    target.node_id = plane_nodes[index].id();
                }
                else
                {
                    target.release();
                    resources.targets().clusters[index].release();
                }
                break;
            }
            case 8:
                ready =
                    !capture_active ||
                    (resources.targets().shadow.prepare(config_.shadow_atlas_size) &&
                     resources.targets().clusters[3].prepare(config_, capture_request_.width,
                                                             capture_request_.height, 0) &&
                     (resources.capture_pending || resources.prepare_capture(capture_request_)));
                break;
            case 9:
                if (hdr_capture_status_ == SceneCaptureStatus::pending &&
                    !resources.hdr_capture_pending)
                {
                    constexpr auto flags = BGFX_TEXTURE_BLIT_DST | BGFX_TEXTURE_READ_BACK;
                    ready = drawable &&
                            bgfx::isTextureValid(0, false, 1, bgfx::TextureFormat::RGBA16F, flags);
                    if (ready)
                    {
                        if (bgfx::isValid(resources.hdr_capture_readback))
                        {
                            bgfx::destroy(resources.hdr_capture_readback);
                        }
                        resources.hdr_capture_readback = bgfx::createTexture2D(
                            width, height, false, 1, bgfx::TextureFormat::RGBA16F, flags);
                        ready = bgfx::isValid(resources.hdr_capture_readback);
                        resources.hdr_capture_width = width;
                        resources.hdr_capture_height = height;
                        resources.hdr_capture_pixels.resize(static_cast<std::size_t>(width) *
                                                            height * 4);
                    }
                }
                break;
            }
            if (!ready)
            {
                return fail("Cannot prepare render pass target");
            }
            ++targets.stage;
        }
    }
    {
        ENGINE_PROFILE_ZONE("Render.prepareProgress");
        state.progress.generation = state.generation;
        state.progress.staging_bytes = state.reserved_staging_bytes();
        state.progress.discovery_complete =
            std::none_of(state.dirty_nodes.begin(), state.dirty_nodes.end(), includes) &&
            !targets.ibl_dirty;
        state.progress.instances_total = instances_total;
        state.progress.instances_ready = instances_ready;
        state.progress.programs_total = state.progress.programs_ready = 0;
        state.progress.texture_jobs = 0;
        state.progress.decoded_blocks = state.progress.upload_bytes = state.progress.upload_total =
            0;
        for (const auto& [program, gpu] : resources.programs)
        {
            if (required_program(program))
            {
                (void)gpu;
                ++state.progress.programs_total;
                state.progress.programs_ready += !state.pending_programs.contains(program);
            }
        }
        std::uint32_t texture_total = 0, texture_ready = 0;
        for (const auto& [source, users] : state.texture_users)
        {
            if (users && required_texture(source))
            {
                ++texture_total;
                texture_ready += state.ready_textures.contains(source);
                const auto pending = state.textures.find(source);
                state.progress.texture_jobs +=
                    pending != state.textures.end() && pending->second->reserved_bytes != 0;
                state.progress.decoded_blocks += state.decoded_blocks[source];
                state.progress.upload_bytes += state.uploaded_bytes[source];
                state.progress.upload_total += state.upload_total[source];
            }
        }
        state.progress.resources_total =
            state.progress.instances_total + state.progress.programs_total + texture_total;
        state.progress.resources_ready =
            state.progress.instances_ready + state.progress.programs_ready + texture_ready;
        state.status = state.progress.discovery_complete &&
                               std::none_of(state.textures.begin(), state.textures.end(),
                                            [&](const auto& value)
                                            {
                                                ENGINE_PROFILE_FUNCTION_PROBE();
                                                return required_texture(value.first);
                                            }) &&
                               std::none_of(state.pending_programs.begin(),
                                            state.pending_programs.end(), required_program) &&
                               std::none_of(state.pending_materials.begin(), state.pending_materials.end(),
                                            [&](const auto& entry) { return includes(entry.first); }) &&
                               targets.stage == target_steps
                           ? RenderPrepareStatus::ready
                           : RenderPrepareStatus::preparing;
        ENGINE_PROFILE_PLOT("Render.textureStagingBytes", static_cast<double>(state.progress.staging_bytes));
        output = state.progress;
    }
#if defined(ENGINE_ENABLE_TRACY)
    if (ENGINE_PROFILE_CONNECTED())
    {
        ENGINE_PROFILE_ZONE("Render.profileMemory");
        const auto bytes = [](const auto& values)
        {
            ENGINE_PROFILE_FUNCTION_PROBE();
            return static_cast<std::uint64_t>(values.capacity()) * sizeof(values.front());
        };
        const auto meshlet_bytes = [&bytes](const schema::MeshletDataT* value)
        {
            ENGINE_PROFILE_FUNCTION_PROBE();
            return value ? bytes(value->indices) + bytes(value->indices16) +
                               bytes(value->meshlets) + bytes(value->submeshes)
                         : std::uint64_t{0};
        };
        std::uint64_t mesh_cpu = 0, meshlet_cpu = 0, geometry_gpu = 0, texture_cpu = 0;
        std::uint64_t vertices = 0, indices = 0, geometries = 0;
        for (const auto& [source, weak] : resources.geometries)
        {
            (void)source;
            const auto geometry = weak.lock();
            const auto* data = geometry ? geometry->resource.data<MeshResource>() : nullptr;
            if (!data)
            {
                continue;
            }
            ++geometries;
            vertices += data->vertices.size();
            indices += mesh_storage::indices(*data).size();
            mesh_cpu += bytes(data->vertices) + bytes(data->indices) + bytes(data->indices16) +
                        bytes(data->texcoords) + bytes(data->texcoords32) + bytes(data->tangents) +
                        bytes(data->tangents32) + bytes(data->colors) + bytes(data->submeshes) +
                        bytes(data->skin) + bytes(data->mesh_to_skeleton) +
                        bytes(data->lightmap_texcoords) + bytes(data->lightmap_texcoords32);
            meshlet_cpu += meshlet_bytes(data->meshlets.get());
            geometry_gpu += geometry->vertex_buffer_bytes() + geometry->index_buffer_bytes(false);
            const auto gpu_meshlets = [&](const schema::MeshletDataT* value, std::size_t level)
            {
                ENGINE_PROFILE_FUNCTION_PROBE();
                if (value && bgfx::isValid(geometry->meshlet_debug_offsets(level)))
                {
                    geometry_gpu += value->meshlets.size() * sizeof(std::uint32_t);
                }
            };
            gpu_meshlets(data->meshlets.get(), 0);
            for (std::size_t level = 0; level < data->lods.size(); ++level)
            {
                const auto& lod = *data->lods[level];
                mesh_cpu += bytes(lod.indices) + bytes(lod.indices16) + bytes(lod.submeshes);
                meshlet_cpu += meshlet_bytes(lod.meshlets.get());
                gpu_meshlets(lod.meshlets.get(), level + 1);
            }
        }
        std::uint64_t vertex_page_bytes = 0;
        geometry_gpu += resources.static_indices->bytes;
        for (const auto& page : resources.static_vertex_pages)
        {
            if (const auto storage = page.lock())
            {
                vertex_page_bytes += storage->byte_size();
            }
        }
        geometry_gpu += vertex_page_bytes;
        ENGINE_PROFILE_PLOT("Render.staticVertexPageBytes", static_cast<double>(vertex_page_bytes));
        for (const auto& [source, texture] : resources.textures)
        {
            (void)source;
            if (const auto* data = texture.resource.data<TextureResource>())
            {
                texture_cpu += bytes(data->data) + bytes(data->subresources) + bytes(data->chunks);
            }
        }
        ENGINE_PROFILE_PLOT("Render.meshCpuArrayBytes", static_cast<double>(mesh_cpu));
        ENGINE_PROFILE_PLOT("Render.meshletCpuArrayBytes", static_cast<double>(meshlet_cpu));
        ENGINE_PROFILE_PLOT("Render.textureCpuArrayBytes", static_cast<double>(texture_cpu));
        ENGINE_PROFILE_PLOT("Render.sharedGeometryGpuEstimatedBytes",
                            static_cast<double>(geometry_gpu));
        ENGINE_PROFILE_PLOT("Render.uniqueGeometries", static_cast<double>(geometries));
        ENGINE_PROFILE_PLOT("Render.sourceVertices", static_cast<double>(vertices));
        ENGINE_PROFILE_PLOT("Render.sourceIndices", static_cast<double>(indices));
        ENGINE_PROFILE_PLOT("Render.preparePendingTextures",
                            static_cast<double>(state.textures.size()));
        ENGINE_PROFILE_PLOT("Render.preparePendingMaterials",
                            static_cast<double>(state.pending_materials.size()));
        ENGINE_PROFILE_PLOT("Render.preparePendingPrograms",
                            static_cast<double>(state.pending_programs.size()));
    }
#endif
    const bool any_capture_active = capture_status_ == SceneCaptureStatus::pending ||
                                    hdr_capture_status_ == SceneCaptureStatus::pending;
    if (state.status == RenderPrepareStatus::ready && resources.meshes.empty() &&
        !any_capture_active &&
        !render_detail::drawable_scene(*world_, camera, !extensions_.empty(),
                                       scope_preparing_scene_))
    {
        release_draw_resources();
    }
    return state.status;
}

void RenderSystem::collect_preparation(bool wait) noexcept
{
    ENGINE_PROFILE_FUNCTION();
    if (!preparation_)
    {
        return;
    }
    auto& state = *preparation_;
    std::erase_if(state.retired_work,
                  [&](auto& work)
                  {
                      ENGINE_PROFILE_FUNCTION_PROBE();
                      if (work->completion.valid())
                      {
                          if (!wait && work->completion.wait_for(std::chrono::seconds(0)) !=
                                           std::future_status::ready)
                          {
                              return false;
                          }
                          (void)work->completion.get();
                      }
                      state.staging_bytes -= work->reserved_bytes;
                      if (work->reserved_bytes)
                      {
                          --state.active_jobs;
                      }
                      return true;
                  });
    const auto complete = [&](auto& resources)
    {
        ENGINE_PROFILE_FUNCTION_PROBE();
        if (render_detail::web_readbacks && wait)
        {
            return true;
        }
        if (resources->capture_pending &&
            resources->capture_completion.status(frame_number_) !=
                render_detail::GpuReadbackStatus::pending)
        {
            resources->capture_pending = false;
        }
        if (resources->hdr_capture_pending &&
            resources->hdr_capture_completion.status(frame_number_) !=
                render_detail::GpuReadbackStatus::pending)
        {
            resources->hdr_capture_pending = false;
        }
        return !resources->capture_pending && !resources->hdr_capture_pending;
    };
    do
    {
        std::erase_if(state.retired_scenes, complete);
        if (wait && !state.retired_scenes.empty())
        {
            submit_frame();
        }
    } while (wait && !state.retired_scenes.empty());
    state.progress.staging_bytes = state.reserved_staging_bytes();
}

void RenderSystem::release_scene() noexcept
{
    ENGINE_PROFILE_FUNCTION();
    release_rvt();
    release_vsm();
    scope_frames_.clear();
    if (meshlet_culling_)
    {
        meshlet_culling_->reset_scene();
    }
    for (auto& [id, record] : scope_preparations_)
    {
        (void)id;
        record.snapshot.state = SceneWorkState::queued;
        record.snapshot.stages.clear();
        record.completed = 0;
        record.started_ns = 0;
    }
    clear_debug_lines();
    feature_applied_.fill(false);
    cancel_hdr_capture();
    if (capture_status_ == SceneCaptureStatus::pending ||
        capture_status_ == SceneCaptureStatus::complete)
    {
        capture_status_ = SceneCaptureStatus::cancelled;
    }
    capture_request_ = {};
    capture_snapshot_.clear();
    release_extensions_scene();
    if (ui_)
    {
        ui_->release_gpu();
    }
    if (fonts_)
    {
        fonts_->release_scene();
    }
    if (preparation_)
    {
        auto& state = *preparation_;
        state.detach_observers();
        for (auto& [source, work] : state.textures)
        {
            state.retired_work.push_back(std::move(work));
        }
        state.textures.clear();
        state.ready_textures.clear();
        state.decoded_blocks.clear();
        state.uploaded_bytes.clear();
        state.upload_total.clear();
        state.texture_users.clear();
        state.program_users.clear();
        state.unused_textures.clear();
        state.unused_programs.clear();
        state.pending_programs.clear();
        state.pending_materials.clear();
        state.material_waiters.clear();
        state.dirty_nodes.clear();
        state.scenes.clear();
        state.discover = true;
        state.ibl_dirty = true;
        state.error.clear();
        state.status = RenderPrepareStatus::idle;
        state.progress = {};
        state.progress.generation = ++state.generation;
    }
    release_draw_resources();
    collect_preparation(false);
}

void RenderSystem::release_draw_resources() noexcept
{
    ENGINE_PROFILE_FUNCTION();
    if (scene_resources_ &&
        (scene_resources_->capture_pending || scene_resources_->hdr_capture_pending))
    {
        for (auto& [source, texture] : scene_resources_->textures)
        {
            (void)source;
            texture.memory.release_requested();
        }
        if (!preparation_)
        {
            preparation_ = std::make_unique<RenderPreparation>();
        }
        preparation_->retired_scenes.push_back(std::move(scene_resources_));
    }
    scene_resources_.reset();
}

std::uint32_t RenderSystem::gpu_resource_count() const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    return (scene_resources_ ? scene_resources_->resource_count() : 0) +
           (meshlet_culling_ ? meshlet_culling_->resource_count() : 0) +
           (vsm_pass_ ? vsm_pass_->resource_count() : 0);
}
} // namespace engine
