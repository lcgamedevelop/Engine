#include "runtime/resource/codecs/mesh_resource_codec.hpp"
#include "runtime/performance/function_profile.hpp"
#include "runtime/performance/memory_profiling.hpp"
#include "runtime/performance/profiling.hpp"
#include "runtime/resource/codecs/resource_decode.hpp"

#include "runtime/core/guid_map.hpp"
#include "runtime/resource/codecs/model_value_utils.hpp"
#include "runtime/resource/mesh_render_data.hpp"
#include "runtime/resource/mesh_storage.hpp"
#include "runtime/resource/types/skeleton_resource.hpp"
#include "runtime/utils/mesh_utils.hpp"

#include <zstd.h>

#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <utility>

namespace engine
{
namespace
{
bool valid_static_render_data(const schema::MeshDataT& mesh)
{
    const auto& render = mesh.static_render;
    if (!render)
    {
        return true;
    }
    const bool white = mesh.colors.empty();
    const auto stride = mesh_storage::static_attribute_stride(white);
    if (!mesh.skin.empty() || !render->minimum || !render->maximum ||
        render->attributes.size() % stride != 0 ||
        render->attributes.size() / stride != mesh.vertices.size())
    {
        return false;
    }
    const auto valid_axis = [](double lo, double hi)
    {
        return std::isfinite(lo) && std::isfinite(hi) && lo <= hi &&
               lo >= -std::numeric_limits<float>::max() && hi <= std::numeric_limits<float>::max();
    };
    if (!valid_axis(render->minimum->x(), render->maximum->x()) ||
        !valid_axis(render->minimum->y(), render->maximum->y()) ||
        !valid_axis(render->minimum->z(), render->maximum->z()))
    {
        return false;
    }
    std::size_t start = 0;
    for (const auto& vertex : mesh.vertices)
    {
        if (vertex.x() < render->minimum->x() || vertex.x() > render->maximum->x() ||
            vertex.y() < render->minimum->y() || vertex.y() > render->maximum->y() ||
            vertex.z() < render->minimum->z() || vertex.z() > render->maximum->z())
        {
            return false;
        }
        for (std::size_t offset = 0; offset < stride; offset += sizeof(float))
        {
            std::uint32_t bits;
            std::memcpy(&bits, render->attributes.data() + start + offset, sizeof(bits));
            bits = flatbuffers::EndianScalar(bits);
            if (white && offset == 9 * sizeof(float))
            {
                if (bits != UINT32_MAX)
                {
                    return false;
                }
            }
            else if ((bits & 0x7f800000U) == 0x7f800000U)
            {
                return false;
            }
        }
        start += stride;
    }
    return true;
}
} // namespace

std::uint64_t resource_detail::Payload<schema::AssetKind::mesh>::cpu_payload_capacity(
    const schema::MeshDataT& mesh) noexcept
{
    ENGINE_PROFILE_FUNCTION_PROBE();
    const auto bytes = []<typename T>(const std::vector<T>& values) -> std::uint64_t
    { return static_cast<std::uint64_t>(values.capacity()) * sizeof(T); };
    const auto meshlet_bytes =
        [&](const std::unique_ptr<schema::MeshletDataT>& data) -> std::uint64_t
    {
        return data ? bytes(data->indices) + bytes(data->indices16) + bytes(data->meshlets) +
                          bytes(data->submeshes)
                    : 0;
    };
    auto total = bytes(mesh.vertices) + bytes(mesh.indices) + bytes(mesh.texcoords) +
                 bytes(mesh.tangents) + bytes(mesh.colors) + bytes(mesh.submeshes) +
                 bytes(mesh.skin) + bytes(mesh.mesh_to_skeleton) + bytes(mesh.lightmap_texcoords) +
                 bytes(mesh.lods) + meshlet_bytes(mesh.meshlets) + bytes(mesh.indices16) +
                 bytes(mesh.texcoords32) + bytes(mesh.tangents32) +
                 bytes(mesh.lightmap_texcoords32);
    if (mesh.static_render)
    {
        total += bytes(mesh.static_render->attributes) + sizeof(schema::MeshStaticRenderDataT) +
                 2 * sizeof(schema::Vec3);
    }
    for (const auto& lod : mesh.lods)
    {
        if (lod)
        {
            total += bytes(lod->indices) + bytes(lod->indices16) + bytes(lod->submeshes) +
                     meshlet_bytes(lod->meshlets);
        }
    }
    return total;
}

bool MeshResourceCodec::validate(const schema::MeshDataT& data)
{
    ENGINE_PROFILE_FUNCTION();
    if (!valid_path(data.path) || !MeshUtils::validate(data) || !valid_static_render_data(data))
    {
        return false;
    }
    if (data.skeleton_guid.empty())
    {
        return data.skin.empty() && data.mesh_to_skeleton.empty();
    }
    if (!GuidMap::valid_guid(data.skeleton_guid) || data.skin.size() != data.vertices.size() ||
        !model_value_utils::affine(data.mesh_to_skeleton))
    {
        return false;
    }
    for (const auto& skin : data.skin)
    {
        const float weights[] = {skin.w0(), skin.w1(), skin.w2(), skin.w3()};
        double sum = 0;
        for (float weight : weights)
        {
            if (!std::isfinite(weight) || weight < 0 || weight > 1)
            {
                return false;
            }
            sum += weight;
        }
        if (std::abs(sum - 1) > 0.0001 || skin.j0() >= 1024 || skin.j1() >= 1024 ||
            skin.j2() >= 1024 || skin.j3() >= 1024)
        {
            return false;
        }
    }
    return true;
}

schema::AssetKind MeshResourceCodec::kind() const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    return schema::AssetKind::mesh;
}

bool MeshResourceCodec::decode(const schema::AssetEntryT& entry, ByteView payload,
                               std::unique_ptr<Resource>& output, std::string& error) const
{
    ENGINE_PROFILE_FUNCTION();
    if (output)
    {
        error = "Resource output must be empty";
        return false;
    }
    constexpr std::size_t max_payload = 64U * 1024U * 1024U;
    if (entry.kind != ResourceType::asset_kind || payload.empty() || payload.size() > max_payload)
    {
        error = "Invalid resource kind or payload size";
        return false;
    }
    // The Zstd magic cannot be a valid root offset in a bounded mesh FlatBuffer.
    ByteBuffer expanded;
    memory_profile::Allocation expanded_tracking;
    if (payload.size() >= sizeof(std::uint32_t) &&
        flatbuffers::ReadScalar<std::uint32_t>(payload.data()) == ZSTD_MAGICNUMBER)
    {
        const auto size = ZSTD_getFrameContentSize(payload.data(), payload.size());
        if (size == 0 || size > max_payload ||
            ZSTD_findFrameCompressedSize(payload.data(), payload.size()) != payload.size())
        {
            error = "Invalid compressed mesh frame or expanded size";
            return false;
        }
        // A decode worker may service many independent meshes during a scene load.
        thread_local const std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> decoder(
            ZSTD_createDCtx(), ZSTD_freeDCtx);
        expanded.resize(static_cast<std::size_t>(size));
        expanded_tracking.track(memory_profile::Pool::resource_decode, expanded.data(),
                                expanded.capacity());
        if (!decoder || ZSTD_decompressDCtx(decoder.get(), expanded.data(), expanded.size(),
                                            payload.data(), payload.size()) != size)
        {
            error = "Cannot decompress mesh payload";
            return false;
        }
        payload = expanded;
    }
    if (!resource_decode_detail::verify_flatbuffer(payload, schema::VerifyMeshDataBuffer,
                                                   "Invalid Mesh FlatBuffer", error))
    {
        return false;
    }
    auto mesh = schema::UnPackMeshData(reinterpret_cast<const std::uint8_t*>(payload.data()));
    const bool prepared =
        mesh->optimize_storage ? mesh_storage::compact(*mesh) : mesh_storage::expand(*mesh);
    if (!prepared)
    {
        error = "Conflicting mesh stream encodings";
        return false;
    }
    output = std::make_unique<MeshResource>(entry, std::move(*mesh));
    error.clear();
    return true;
}

bool MeshResourceCodec::validate_data(const Resource& resource, std::string& error) const
{
    ENGINE_PROFILE_FUNCTION();
    const auto* data = resource_detail::data<ResourceType>(&resource);
    if (!data || !(data->path == resource.info().path && validate(*data) &&
                   resource.info().dependencies.size() == (data->skeleton_guid.empty() ? 0U : 1U) &&
                   (data->skeleton_guid.empty() || declares(resource, data->skeleton_guid))))
    {
        error = "Invalid Mesh data or declared dependencies";
        return false;
    }
    error.clear();
    return true;
}

bool MeshResourceCodec::validate_dependencies(const Resource& resource, ResourceView dependencies,
                                              std::string&) const
{
    ENGINE_PROFILE_FUNCTION();
    const auto* data = resource_detail::data<MeshResource>(&resource);
    if (!data)
    {
        return false;
    }
    if (data->skeleton_guid.empty())
    {
        return true;
    }
    const auto* skeleton = dependency(dependencies, data->skeleton_guid);
    if (!skeleton || !resource_detail::data<SkeletonResource>(skeleton))
    {
        return false;
    }
    const auto count = resource_detail::data<SkeletonResource>(skeleton)->joints.size();
    for (const auto& skin : data->skin)
    {
        if (skin.j0() >= count || skin.j1() >= count || skin.j2() >= count || skin.j3() >= count)
        {
            return false;
        }
    }
    return true;
}

} // namespace engine
