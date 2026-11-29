#include "runtime/resource/mesh_render_data.hpp"

#include "runtime/performance/profiling.hpp"
#include "runtime/resource/mesh_storage.hpp"
#include "runtime/utils/hash_utils.hpp"
#include "runtime/utils/mesh_utils.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace engine::mesh_storage
{
bool pack_render_vertices(const schema::MeshDataT& data,
                          std::span<const schema::MeshVertex> positions,
                          std::span<const schema::Vec4> tangents,
                          std::vector<render_detail::GpuVertex>& packed,
                          std::array<float, 3>& minimum, std::array<float, 3>& maximum)
{
    ENGINE_PROFILE_ZONE("Render.geometryPackVertices");
    if (positions.size() != data.vertices.size() || tangents.size() != positions.size())
    {
        return false;
    }
    packed.resize(positions.size());
    minimum.fill(std::numeric_limits<float>::max());
    maximum.fill(std::numeric_limits<float>::lowest());
    const bool has_uv = mesh_storage::texcoord_count(data) != 0;
    const bool has_lightmap_uv = mesh_storage::lightmap_texcoord_count(data) != 0;
    for (std::size_t index = 0; index < packed.size(); ++index)
    {
        const auto& source = positions[index];
        const auto& tangent = tangents[index];
        const auto uv = has_uv ? mesh_storage::texcoord(data, index) : schema::Vec2{};
        const auto lightmap_uv =
            has_lightmap_uv ? mesh_storage::lightmap_texcoord(data, index) : schema::Vec2{};
        const auto color = data.colors.empty() ? schema::Color{1, 1, 1, 1} : data.colors[index];
        const double normal_length =
            std::hypot(static_cast<double>(source.nx()), static_cast<double>(source.ny()),
                       static_cast<double>(source.nz()));
        if (!(normal_length > 0.0))
        {
            return false;
        }
        const std::array<double, 3> normal = {
            source.nx() / normal_length, source.ny() / normal_length, source.nz() / normal_length};
        const std::array<double, 3> bitangent = {normal[1] * tangent.z() - normal[2] * tangent.y(),
                                                 normal[2] * tangent.x() - normal[0] * tangent.z(),
                                                 normal[0] * tangent.y() - normal[1] * tangent.x()};
        const std::array<double, 3> orthogonal = {
            bitangent[1] * normal[2] - bitangent[2] * normal[1],
            bitangent[2] * normal[0] - bitangent[0] * normal[2],
            bitangent[0] * normal[1] - bitangent[1] * normal[0]};
        const double tangent_length = std::hypot(orthogonal[0], orthogonal[1], orthogonal[2]);
        if (!(tangent_length > 0.0))
        {
            return false;
        }
        packed[index] = {{source.x(), source.y(), source.z()},
                         {static_cast<float>(normal[0]), static_cast<float>(normal[1]),
                          static_cast<float>(normal[2])},
                         {static_cast<float>(orthogonal[0] / tangent_length),
                          static_cast<float>(orthogonal[1] / tangent_length),
                          static_cast<float>(orthogonal[2] / tangent_length),
                          static_cast<float>(tangent.w())},
                         {static_cast<float>(uv.x()), static_cast<float>(uv.y())},
                         {color.r(), color.g(), color.b(), color.a()},
                         {static_cast<float>(lightmap_uv.x()), static_cast<float>(lightmap_uv.y())},
                         {}};
        for (std::size_t axis = 0; axis < 3; ++axis)
        {
            minimum[axis] = std::min(minimum[axis], packed[index].position[axis]);
            maximum[axis] = std::max(maximum[axis], packed[index].position[axis]);
        }
    }
    return true;
}

void write_static_attribute(const render_detail::GpuVertex& vertex, bool white,
                            std::uint8_t* destination) noexcept
{
    using render_detail::GpuVertex;
    static_assert(offsetof(GpuVertex, padding) - offsetof(GpuVertex, normal) ==
                  static_attribute_stride(false));
    static_assert(static_attribute_stride(false) - sizeof(GpuVertex::color) + 4 ==
                  static_attribute_stride(true));
    const auto* fields =
        reinterpret_cast<const std::uint8_t*>(&vertex) + offsetof(GpuVertex, normal);
    if (!white)
    {
        std::memcpy(destination, fields, static_attribute_stride(false));
        return;
    }
    constexpr auto prefix = offsetof(GpuVertex, color) - offsetof(GpuVertex, normal);
    std::memcpy(destination, fields, prefix);
    std::memset(destination + prefix, 0xff, 4);
    std::memcpy(destination + prefix + 4, vertex.lightmap_texcoord,
                sizeof(vertex.lightmap_texcoord));
}

bool bake_static_render_data(const schema::MeshDataT& mesh, schema::MeshStaticRenderDataT& output)
{
    output = {};
    if (mesh.vertices.empty() || !mesh.skin.empty())
    {
        return false;
    }
    std::vector<schema::Vec4> tangents;
    std::vector<render_detail::GpuVertex> packed;
    std::array<float, 3> minimum{}, maximum{};
    if (!MeshUtils::build_tangents(mesh, tangents) ||
        !pack_render_vertices(mesh, mesh.vertices, tangents, packed, minimum, maximum))
    {
        return false;
    }
    const auto white = mesh.colors.empty();
    const auto stride = static_attribute_stride(white);
    // Hash canonical index values. Narrow and wide CPU representations of the same
    // topology are both uploaded with the narrowest supported GPU width.
    const auto key = [](MeshIndexView indices)
    {
        auto result = hash::offset;
        for (std::size_t i = 0; i < indices.size(); ++i)
        {
            const auto value = flatbuffers::EndianScalar(indices[i]);
            result = hash::fnv1a(std::as_bytes(std::span{&value, 1}), result);
        }
        return result;
    };
    output.index_keys.reserve(1 + mesh.lods.size());
    output.index_keys.push_back(key(indices(mesh)));
    for (const auto& lod : mesh.lods)
    {
        output.index_keys.push_back(key(indices(*lod)));
    }
    output.attributes.resize(packed.size() * stride);
    for (std::size_t i = 0; i < packed.size(); ++i)
    {
        write_static_attribute(packed[i], white, output.attributes.data() + i * stride);
    }
    output.minimum = std::make_unique<schema::Vec3>(minimum[0], minimum[1], minimum[2]);
    output.maximum = std::make_unique<schema::Vec3>(maximum[0], maximum[1], maximum[2]);
    return true;
}
} // namespace engine::mesh_storage
