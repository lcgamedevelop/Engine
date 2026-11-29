#pragma once

#include "runtime/render/resources/gpu_vertex.hpp"
#include "runtime/schema/mesh_generated.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace engine::mesh_storage
{
// Attribute order matches the static vertex layout: normal, tangent, UV0, color, UV1.
constexpr std::size_t static_attribute_stride(bool white) noexcept
{
    return white ? 48 : 60;
}

[[nodiscard]] bool pack_render_vertices(const schema::MeshDataT& mesh,
                                        std::span<const schema::MeshVertex> positions,
                                        std::span<const schema::Vec4> tangents,
                                        std::vector<render_detail::GpuVertex>& output,
                                        std::array<float, 3>& minimum,
                                        std::array<float, 3>& maximum);
void write_static_attribute(const render_detail::GpuVertex& vertex, bool white,
                            std::uint8_t* destination) noexcept;
// Empty output checks the entire correction stream without allocating an attribute buffer.
// Otherwise write each native vertex attribute directly to its destination stride.
[[nodiscard]] bool unpack_static_attributes(const schema::MeshDataT& mesh,
                                             std::span<std::uint8_t> output = {},
                                             std::size_t stride = 0) noexcept;
[[nodiscard]] bool bake_static_render_data(const schema::MeshDataT& mesh,
                                           schema::MeshStaticRenderDataT& output);
} // namespace engine::mesh_storage
