#include "runtime/resource/mesh_render_data.hpp"

#include "runtime/performance/profiling.hpp"
#include "runtime/resource/mesh_storage.hpp"
#include "runtime/utils/hash_utils.hpp"
#include "runtime/utils/mesh_utils.hpp"

#include <algorithm>
#include <bit>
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

StaticAttributeFormat static_attribute_format(const schema::MeshDataT& mesh) noexcept
{
    return {mesh.colors.empty(), mesh.optimize_storage && lightmap_texcoord_count(mesh) == 0};
}

// UNORM8 reconstructs the missing float2 as (+0,+0), also preserving the implicit Z/W
// defaults for shaders declaring a wider vertex input.
constexpr std::array<std::uint8_t, 4> zero_lightmap_attribute{0, 0, 0, 255};

void write_static_attribute(const render_detail::GpuVertex& vertex, StaticAttributeFormat format,
                            std::uint8_t* destination) noexcept
{
    using render_detail::GpuVertex;
    static_assert(offsetof(GpuVertex, padding) - offsetof(GpuVertex, normal) ==
                  StaticAttributeFormat{false, false}.stride());
    const auto* fields =
        reinterpret_cast<const std::uint8_t*>(&vertex) + offsetof(GpuVertex, normal);
    constexpr auto prefix = offsetof(GpuVertex, color) - offsetof(GpuVertex, normal);
    const auto color_end = prefix + (format.white ? 4U : sizeof(vertex.color));
    if (format.white)
    {
        std::memcpy(destination, fields, prefix);
        std::memset(destination + prefix, 0xff, 4);
    }
    else
    {
        std::memcpy(destination, fields, color_end);
    }
    if (format.zero_lightmap_uv)
    {
        std::memcpy(destination + color_end, zero_lightmap_attribute.data(), 4);
    }
    else
    {
        std::memcpy(destination + color_end, vertex.lightmap_texcoord,
                    sizeof(vertex.lightmap_texcoord));
    }
}

namespace
{
using Basis = std::array<float, 7>;

Basis source_basis(const schema::MeshDataT& mesh, std::size_t index)
{
    const auto& v = mesh.vertices[index];
    const auto t = tangent_count(mesh) ? tangent(mesh, index) : schema::Vec4{0, 0, 0, 1};
    return {v.nx(), v.ny(), v.nz(), float(t.x()), float(t.y()), float(t.z()), float(t.w())};
}

void append_corrections(const Basis& source, const render_detail::GpuVertex& vertex,
                        std::vector<std::uint8_t>& bytes)
{
    const auto header = bytes.size();
    bytes.push_back(0);
    for (unsigned i = 0; i < source.size(); ++i)
    {
        const float target = i < 3 ? vertex.normal[i] : vertex.tangent[i - 3];
        auto bits = std::bit_cast<std::uint32_t>(source[i]) ^ std::bit_cast<std::uint32_t>(target);
        if (bits)
        {
            bytes[header] |= static_cast<std::uint8_t>(1U << i);
            while (bits >= 128)
            {
                bytes.push_back(static_cast<std::uint8_t>((bits & 127) | 128));
                bits >>= 7;
            }
            bytes.push_back(static_cast<std::uint8_t>(bits));
        }
    }
}

bool apply_correction(std::span<const std::uint8_t>& bytes, float& component)
{
    std::uint32_t delta = 0;
    for (unsigned shift = 0; shift <= 28 && !bytes.empty(); shift += 7)
    {
        const auto byte = bytes.front();
        bytes = bytes.subspan(1);
        if (shift == 28 && byte > 15)
        {
            return false;
        }
        delta |= static_cast<std::uint32_t>(byte & 127) << shift;
        if (byte < 128)
        {
            // Flagged lanes encode nonzero values in their shortest unsigned LEB128 form.
            if (!byte)
            {
                return false;
            }
            component = std::bit_cast<float>(std::bit_cast<std::uint32_t>(component) ^ delta);
            return std::isfinite(component);
        }
    }
    return false;
}
} // namespace

bool unpack_static_attributes(const schema::MeshDataT& mesh, std::span<std::uint8_t> output,
                              std::size_t stride) noexcept
{
    const auto count = mesh.vertices.size();
    const auto format = static_attribute_format(mesh);
    const auto width = format.stride();
    const auto valid_count = [count](std::size_t size) { return !size || size == count; };
    if (!mesh.static_render || count == 0 || !valid_count(tangent_count(mesh)) ||
        !valid_count(texcoord_count(mesh)) || !valid_count(lightmap_texcoord_count(mesh)) ||
        !valid_count(mesh.colors.size()) ||
        (!output.empty() && (stride < width || output.size() < width ||
                             count - 1 > (output.size() - width) / stride)))
    {
        return false;
    }
    std::span<const std::uint8_t> cursor(mesh.static_render->basis_corrections);
    for (std::size_t i = 0; i < count; ++i)
    {
        if (cursor.empty() || (cursor.front() & 0x80))
        {
            return false;
        }
        const auto mask = cursor.front();
        cursor = cursor.subspan(1);
        auto basis = source_basis(mesh, i);
        for (unsigned channel = 0; channel < basis.size(); ++channel)
        {
            if (mask & (1U << channel))
            {
                if (!apply_correction(cursor, basis[channel]))
                {
                    return false;
                }
            }
            else if (!std::isfinite(basis[channel]))
            {
                return false;
            }
        }
        const auto uv = texcoord_count(mesh) ? texcoord(mesh, i) : schema::Vec2{};
        const auto uv1 = lightmap_texcoord_count(mesh) ? lightmap_texcoord(mesh, i) : schema::Vec2{};
        const std::array<float, 2> first{float(uv.x()), float(uv.y())};
        const std::array<float, 2> second{float(uv1.x()), float(uv1.y())};
        if (!std::isfinite(first[0]) || !std::isfinite(first[1]) ||
            !std::isfinite(second[0]) || !std::isfinite(second[1]))
        {
            return false;
        }
        if (!output.empty())
        {
            auto* dst = output.data() + i * stride;
            std::memcpy(dst, basis.data(), sizeof(basis));
            std::memcpy(dst + sizeof(basis), first.data(), sizeof(first));
            if (format.white)
            {
                std::memset(dst + sizeof(basis) + sizeof(first), 0xff, 4);
            }
            else
            {
                const auto& c = mesh.colors[i];
                const std::array<float, 4> rgba{c.r(), c.g(), c.b(), c.a()};
                std::memcpy(dst + sizeof(basis) + sizeof(first), rgba.data(), sizeof(rgba));
            }
            if (format.zero_lightmap_uv)
            {
                std::memcpy(dst + width - 4, zero_lightmap_attribute.data(), 4);
            }
            else
            {
                std::memcpy(dst + width - sizeof(second), second.data(), sizeof(second));
            }
        }
    }
    return cursor.empty();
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
    output.basis_corrections.reserve(packed.size());
    for (std::size_t i = 0; i < packed.size(); ++i)
    {
        append_corrections(source_basis(mesh, i), packed[i], output.basis_corrections);
    }
    output.minimum = std::make_unique<schema::Vec3>(minimum[0], minimum[1], minimum[2]);
    output.maximum = std::make_unique<schema::Vec3>(maximum[0], maximum[1], maximum[2]);
    return true;
}
} // namespace engine::mesh_storage
