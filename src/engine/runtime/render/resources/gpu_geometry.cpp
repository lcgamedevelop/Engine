#include "runtime/render/resources/gpu_geometry.hpp"

#include "runtime/performance/function_profile.hpp"
#include "runtime/performance/profiling.hpp"
#include "runtime/resource/mesh_render_data.hpp"
#include "runtime/resource/types/mesh_resource.hpp"
#include "runtime/scene/mesh_renderer.hpp"
#include "runtime/scene/node.hpp"
#include "runtime/utils/mesh_utils.hpp"
#include "runtime/world/world_system.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <limits>

namespace engine::render_detail
{
struct StaticVertexSource
{
    const schema::MeshDataT& mesh;
    std::span<const GpuVertex> packed;
    const schema::MeshStaticRenderDataT* baked = nullptr;
    mesh_storage::StaticAttributeFormat format;
};

namespace
{
bool equal_indices(mesh_storage::MeshIndexView left, mesh_storage::MeshIndexView right)
{
    if (left.size() != right.size())
    {
        return false;
    }
    if (!left.narrow.empty())
    {
        return right.narrow.empty() ? std::ranges::equal(left.narrow, right.wide)
                                    : std::ranges::equal(left.narrow, right.narrow);
    }
    return right.narrow.empty() ? std::ranges::equal(left.wide, right.wide)
                                : std::ranges::equal(left.wide, right.narrow);
}

bool shares_meshlet_indices(const schema::MeshletDataT& meshlets,
                            mesh_storage::MeshIndexView regular)
{
    ENGINE_PROFILE_FUNCTION_PROBE();
    return meshlets.uses_parent_indices ||
           equal_indices(mesh_storage::meshlet_indices(meshlets, regular), regular);
}

bgfx::VertexLayout make_vertex_layout(const mesh_storage::StaticAttributeFormat* format,
                                      bool include_position = true)
{
    ENGINE_PROFILE_FUNCTION();
    bgfx::VertexLayout layout;
    layout.begin();
    if (include_position)
    {
        layout.add(bgfx::Attrib::Position, 3, bgfx::AttribType::Float);
    }
    layout.add(bgfx::Attrib::Normal, 3, bgfx::AttribType::Float)
        .add(bgfx::Attrib::Tangent, 4, bgfx::AttribType::Float)
        .add(bgfx::Attrib::TexCoord0, 2, bgfx::AttribType::Float);
    const bool white = format && format->white;
    const bool zero_lightmap = format && format->zero_lightmap_uv;
    layout
        .add(bgfx::Attrib::Color0, 4, white ? bgfx::AttribType::Uint8 : bgfx::AttribType::Float,
             white)
        .add(bgfx::Attrib::TexCoord1, zero_lightmap ? 4 : 2,
             zero_lightmap ? bgfx::AttribType::Uint8 : bgfx::AttribType::Float, zero_lightmap);
    if (!format)
    {
        layout.skip(sizeof(GpuVertex::padding));
    }
    layout.end();
    return layout;
}

bool write_static_vertices(const StaticVertexSource& source,
                           std::uint8_t* positions, std::size_t position_stride,
                           std::uint8_t* attributes, std::size_t attribute_stride)
{
    ENGINE_PROFILE_FUNCTION();
    const auto count = source.mesh.vertices.size();
    for (std::size_t index = 0; index < count; ++index)
    {
        const auto& input = source.mesh.vertices[index];
        const float position[]{input.x(), input.y(), input.z()};
        std::memcpy(positions + index * position_stride, position, sizeof(position));
        if (!source.baked)
        {
            mesh_storage::write_static_attribute(source.packed[index], source.format,
                                                 attributes + index * attribute_stride);
        }
    }
    const auto width = source.format.stride();
    return !source.baked || (count && mesh_storage::unpack_static_attributes(
        source.mesh, {attributes, (count - 1) * attribute_stride + width}, attribute_stride));
}

const bgfx::Memory* transfer_vertices(std::unique_ptr<std::uint8_t[]> data, std::uint32_t bytes)
{
    return bgfx::makeRef(data.release(), bytes,
                         [](void* address, void*) { delete[] static_cast<std::uint8_t*>(address); });
}

bgfx::VertexLayout position_layout()
{
    ENGINE_PROFILE_FUNCTION();
    bgfx::VertexLayout layout;
    layout.begin().add(bgfx::Attrib::Position, 3, bgfx::AttribType::Float).end();
    return layout;
}

const bgfx::Memory* copy_vertex_data(const StaticVertexSource& source, bool aligned,
                                     std::uint16_t stride, std::uint32_t attribute_offset)
{
    ENGINE_PROFILE_FUNCTION();
    if (aligned)
    {
        return bgfx::copy(source.packed.data(), static_cast<std::uint32_t>(source.mesh.vertices.size() * stride));
    }
    constexpr auto position_bytes = sizeof(GpuVertex::position);
    const bool separate = attribute_offset != 0;
    const auto attribute_bytes = stride - position_bytes;
    const auto bytes =
        separate ? attribute_offset + source.mesh.vertices.size() * attribute_bytes : source.mesh.vertices.size() * stride;
    auto memory = std::make_unique_for_overwrite<std::uint8_t[]>(bytes);
    if (separate)
    {
        const auto end = source.mesh.vertices.size() * position_bytes;
        std::memset(memory.get() + end, 0, attribute_offset - end);
    }
    if (!write_static_vertices(source, memory.get(),
                               separate ? position_bytes : stride,
                               memory.get() + (separate ? attribute_offset : position_bytes),
                               separate ? attribute_bytes : stride))
    {
        return nullptr;
    }
    return transfer_vertices(std::move(memory), static_cast<std::uint32_t>(bytes));
}
} // namespace

GpuGeometry::StaticVertexPage::~StaticVertexPage() noexcept
{
    ENGINE_PROFILE_FUNCTION();
    for (const auto buffer : {positions, attributes})
    {
        if (bgfx::isValid(buffer))
        {
            bgfx::destroy(buffer);
        }
    }
    memory.reset();
}

bool GpuGeometry::StaticVertexPage::create(GpuMemoryTracker* tracker, SceneScopeId scope,
                                            std::uint64_t scene)
{
    ENGINE_PROFILE_FUNCTION();
    const auto layout = make_vertex_layout(&format, false);
    positions =
        bgfx::createDynamicVertexBuffer(capacity, position_layout(), BGFX_BUFFER_COMPUTE_READ);
    if (!bgfx::isValid(positions))
    {
        return false;
    }
    // The read-only flag requests a dedicated bgfx allocation for this persistent stream.
    attributes = bgfx::createDynamicVertexBuffer(capacity, layout, BGFX_BUFFER_COMPUTE_READ);
    attribute_stride_ = layout.getStride();
    if (!bgfx::isValid(attributes))
    {
        return false;
    }
    if (tracker)
    {
        GpuMemoryEntry entry;
        entry.kind = GpuMemoryKind::static_vertex_page;
        entry.creation_scope = scope;
        entry.creation_scene = scene;
        entry.shared_backing_bytes = byte_size();
        memory.track(tracker, std::move(entry));
    }
    return true;
}

bool GpuGeometry::StaticVertexPage::store(const StaticVertexSource& source, std::uint32_t& first)
{
    ENGINE_PROFILE_FUNCTION();
    const auto range = std::ranges::find_if(free_ranges_, [&](const auto& free)
                                            {
        ENGINE_PROFILE_FUNCTION_PROBE();
        return free.count >= source.mesh.vertices.size();
    });
    if (range == free_ranges_.end())
    {
        return false;
    }
    first = range->first;
    const auto count = static_cast<std::uint32_t>(source.mesh.vertices.size());
    constexpr auto position_stride = sizeof(GpuVertex::position);
    auto points = std::make_unique_for_overwrite<std::uint8_t[]>(count * position_stride);
    auto values = std::make_unique_for_overwrite<std::uint8_t[]>(count * attribute_stride_);
    if (!write_static_vertices(source, points.get(), position_stride,
                               values.get(), attribute_stride_))
    {
        return false;
    }
    bgfx::update(positions, first, transfer_vertices(std::move(points), count * position_stride));
    bgfx::update(attributes, first, transfer_vertices(std::move(values), count * attribute_stride_));
    range->first += count;
    range->count -= count;
    if (!range->count)
    {
        free_ranges_.erase(range);
    }
    return true;
}

void GpuGeometry::StaticVertexPage::release_range(std::uint32_t first, std::uint32_t count) noexcept
{
    ENGINE_PROFILE_FUNCTION();
    auto next = std::ranges::lower_bound(free_ranges_, first, {}, &Range::first);
    if (next != free_ranges_.end() && next->first == first + count)
    {
        count += next->count;
        next = free_ranges_.erase(next);
    }
    if (next != free_ranges_.begin() && (next - 1)->first + (next - 1)->count == first)
    {
        (next - 1)->count += count;
    }
    else
    {
        free_ranges_.insert(next, {first, count});
    }
}

std::uint64_t GpuGeometry::StaticVertexPage::byte_size() const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    return std::uint64_t{capacity} * (sizeof(GpuVertex::position) + attribute_stride_);
}

GpuGeometry::~GpuGeometry() noexcept
{
    ENGINE_PROFILE_FUNCTION();
    release();
}

bool GpuGeometry::IndexBuffer::upload(mesh_storage::MeshIndexView source)
{
    ENGINE_PROFILE_FUNCTION();
    if (source.empty() || source.size() > UINT32_MAX / sizeof(std::uint16_t))
    {
        return false;
    }
    const bool compact =
        !source.narrow.empty() || *std::ranges::max_element(source.wide) <= UINT16_MAX;
    // Debug shaders read uint32 words, including the final pair of packed indices.
    const std::uint64_t padded_count = source.size() + (compact && source.size() % 2 != 0);
    const auto element_size = compact ? sizeof(std::uint16_t) : sizeof(std::uint32_t);
    const auto byte_count = padded_count * element_size;
    if (byte_count > UINT32_MAX)
    {
        return false;
    }
    const auto size = static_cast<std::uint32_t>(byte_count);
    const bgfx::Memory* memory;
    if (compact)
    {
        memory = bgfx::alloc(size);
        auto* packed = reinterpret_cast<std::uint16_t*>(memory->data);
        if (!source.narrow.empty())
        {
            std::memcpy(packed, source.narrow.data(), source.narrow.size_bytes());
        }
        else
        {
            std::ranges::transform(source.wide, packed,
                                   [](std::uint32_t index)
                                   {
                                       ENGINE_PROFILE_FUNCTION_PROBE();
                                       return static_cast<std::uint16_t>(index);
                                   });
        }
        if (padded_count != source.size())
        {
            packed[source.size()] = 0;
        }
    }
    else
    {
        memory = bgfx::copy(source.wide.data(), size);
    }
    handle = bgfx::createIndexBuffer(memory, BGFX_BUFFER_COMPUTE_READ |
                                                 (compact ? 0 : BGFX_BUFFER_INDEX32));
    if (!bgfx::isValid(handle))
    {
        return false;
    }
    bytes = size;
    count = static_cast<std::uint32_t>(source.size());
    index16 = compact;
    return true;
}

bool GpuGeometry::IndexBuffer::acquire(mesh_storage::MeshIndexView source,
                                       const std::shared_ptr<StaticIndexPool>& cache,
                                       std::uint64_t key)
{
    if (!cache)
    {
        return upload(source);
    }
    const auto [first, last] = cache->entries.equal_range(key);
    for (auto it = first; it != last; ++it)
    {
        const auto& entry = it->second;
        if (equal_indices(source, entry.source))
        {
            handle = entry.handle;
            index16 = entry.index16;
            count = static_cast<std::uint32_t>(source.size());
            bytes = entry.bytes;
            break;
        }
    }
    if (!bgfx::isValid(handle))
    {
        if (!upload(source))
        {
            return false;
        }
        ++cache->buffers;
        cache->bytes += bytes;
    }
    pool = cache;
    registration = pool->entries.emplace(key, StaticIndexPool::Entry{source, handle, bytes, index16});
    return true;
}

void GpuGeometry::IndexBuffer::release() noexcept
{
    ENGINE_PROFILE_FUNCTION();
    if (pool)
    {
        const auto key = registration->first;
        pool->entries.erase(registration);
        const auto [first, last] = pool->entries.equal_range(key);
        const bool retained = std::any_of(first, last, [&](const auto& other)
        {
            return other.second.handle.idx == handle.idx;
        });
        if (retained)
        {
            *this = {};
            return;
        }
        --pool->buffers;
        pool->bytes -= bytes;
    }
    if (bgfx::isValid(handle))
    {
        bgfx::destroy(handle);
    }
    *this = {};
}

bool GpuGeometry::create_base_indices(mesh_storage::MeshIndexView source,
                                      const std::shared_ptr<StaticIndexPool>& pool, std::uint64_t key)
{
    ENGINE_PROFILE_FUNCTION();
    return !bgfx::isValid(indices_.handle) && indices_.acquire(source, pool, key);
}

bgfx::VertexLayout GpuGeometry::vertex_layout()
{
    ENGINE_PROFILE_FUNCTION();
    return make_vertex_layout(nullptr);
}

bool GpuGeometry::vertices_ready() const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    return page_ || bgfx::isValid(vertices);
}

void GpuGeometry::bind_vertices(bool positions_only, bool whole_page) const
{
    ENGINE_PROFILE_FUNCTION();
    if (page_)
    {
        const auto first = whole_page ? 0U : first_vertex_;
        const auto count = whole_page ? StaticVertexPage::capacity : vertex_count;
        bgfx::setVertexBuffer(0, page_->positions, first, count);
        if (!positions_only)
        {
            bgfx::setVertexBuffer(1, page_->attributes, first, count);
        }
        return;
    }
    bgfx::setVertexBuffer(0, vertices, 0, vertex_count);
    if (!positions_only && bgfx::isValid(attributes_layout_))
    {
        bgfx::setVertexBuffer(1, vertices, first_attribute_vertex_, vertex_count,
                              attributes_layout_);
    }
}

void GpuGeometry::bind_position_buffer(std::uint8_t stage) const
{
    ENGINE_PROFILE_FUNCTION();
    if (page_)
    {
        bgfx::setBuffer(stage, page_->positions, bgfx::Access::Read);
    }
    else
    {
        bgfx::setBuffer(stage, vertices, bgfx::Access::Read);
    }
}

std::uint16_t GpuGeometry::position_buffer_index() const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    return page_ ? page_->positions.idx : vertices.idx;
}

bgfx::VertexLayout GpuGeometry::vector_layout()
{
    ENGINE_PROFILE_FUNCTION();
    bgfx::VertexLayout layout;
    layout.begin().add(bgfx::Attrib::TexCoord0, 4, bgfx::AttribType::Float).end();
    return layout;
}

bool GpuGeometry::store_vertices(VertexPages& pages, const StaticVertexSource& source,
                                 GpuMemoryTracker* tracker, SceneScopeId scope,
                                 std::uint64_t scene)
{
    ENGINE_PROFILE_FUNCTION();
    std::erase_if(pages, [](const auto& page)
    {
        ENGINE_PROFILE_FUNCTION_PROBE();
        return page.expired();
    });
    for (const auto& candidate : pages)
    {
        auto page = candidate.lock();
        if (page && page->format == source.format && page->store(source, first_vertex_))
        {
            page_ = std::move(page);
            return true;
        }
    }
    auto page = std::make_shared<StaticVertexPage>(source.format);
    if (!page->create(tracker, scope, scene) || !page->store(source, first_vertex_))
    {
        return false;
    }
    pages.emplace_back(page);
    page_ = std::move(page);
    return true;
}

bool GpuGeometry::create(const MeshRenderer& renderer, VertexPages* pages,
                         const std::shared_ptr<StaticIndexPool>& index_pool,
                         GpuMemoryTracker* tracker, SceneScopeId scope, std::uint64_t scene)
{
    ENGINE_PROFILE_ZONE("Render.geometryCreate");
    release();
    const auto* data = renderer.mesh_data();
    if (!data)
    {
        return false;
    }
    const auto* baked = data->static_render.get();
    if (baked)
    {
        const auto* loader = renderer.node().world()->resource_loader();
        const Resource* file = nullptr;
        if (!loader || loader->get(renderer.mesh_resource(), file) != ResourceError::none ||
            !file || !file->info().header_size || !data->skin.empty())
        {
            baked = nullptr;
        }
    }
    std::vector<GpuVertex> packed;
    if (baked)
    {
        if (!baked->minimum || !baked->maximum ||
            baked->basis_corrections.size() < data->vertices.size())
        {
            return false;
        }
        minimum = {float(baked->minimum->x()), float(baked->minimum->y()), float(baked->minimum->z())};
        maximum = {float(baked->maximum->x()), float(baked->maximum->y()), float(baked->maximum->z())};
    }
    else
    {
        std::vector<schema::Vec4> tangents;
        if (!MeshUtils::build_tangents(*data, tangents) ||
            !mesh_storage::pack_render_vertices(*data, data->vertices, tangents, packed, minimum, maximum))
        {
            return false;
        }
    }
    const auto pool = baked && baked->index_keys.size() == data->lods.size() + 1
                          ? index_pool : nullptr;
    const StaticVertexSource source{*data, packed, baked, mesh_storage::static_attribute_format(*data)};
    const bool aligned = !data->skin.empty();
    auto layout = make_vertex_layout(aligned ? nullptr : &source.format);
    const auto stride = layout.getStride();
    const auto vertex_bytes = std::uint64_t{data->vertices.size()} * stride;
    if (vertex_bytes > std::numeric_limits<std::uint32_t>::max())
    {
        return false;
    }
    std::vector<std::array<float, 4>> skin;
    if (!data->skin.empty())
    {
        if (data->skin.size() != data->vertices.size())
        {
            return false;
        }
        std::size_t count = 0;
        for (const auto& influence : data->skin)
        {
            count = std::max(count, std::size_t{1} + std::max({influence.j0(), influence.j1(),
                                                               influence.j2(), influence.j3()}));
        }
        joint_bounds_.resize(count);
        skin.reserve(data->vertices.size() * 2);
        for (std::size_t vertex = 0; vertex < data->vertices.size(); ++vertex)
        {
            const auto& input = data->skin[vertex];
            const std::array<std::uint16_t, 4> joints = {input.j0(), input.j1(), input.j2(),
                                                         input.j3()};
            std::array<float, 4> weights = {input.w0(), input.w1(), input.w2(), input.w3()};
            const float sum = weights[0] + weights[1] + weights[2] + weights[3];
            if (!std::isfinite(sum) || std::abs(sum - 1.0F) > 0.0001F)
            {
                return false;
            }
            for (std::size_t item = 0; item < weights.size(); ++item)
            {
                if (!std::isfinite(weights[item]) || weights[item] < 0 || weights[item] > 1)
                {
                    return false;
                }
                weights[item] /= sum;
                if (weights[item] == 0)
                {
                    continue;
                }
                auto& bounds = joint_bounds_[joints[item]];
                for (std::size_t axis = 0; axis < 3; ++axis)
                {
                    const auto value = packed[vertex].position[axis];
                    bounds.minimum[axis] =
                        bounds.used ? std::min(bounds.minimum[axis], value) : value;
                    bounds.maximum[axis] =
                        bounds.used ? std::max(bounds.maximum[axis], value) : value;
                }
                bounds.used = true;
            }
            skin.push_back({static_cast<float>(joints[0]), static_cast<float>(joints[1]),
                            static_cast<float>(joints[2]), static_cast<float>(joints[3])});
            skin.push_back(weights);
        }
        influences = bgfx::createVertexBuffer(
            bgfx::copy(skin.data(), static_cast<std::uint32_t>(skin.size() * sizeof(skin[0]))),
            vector_layout(), BGFX_BUFFER_COMPUTE_READ);
        if (!bgfx::isValid(influences))
        {
            return false;
        }
    }
    {
        // 这里只采集 CPU 拷贝与提交；GPU 执行时间由 GPU 时间戳表示。
        ENGINE_PROFILE_ZONE("Render.geometryBuffersSubmit");
        vertex_count = static_cast<std::uint32_t>(data->vertices.size());
        const auto* caps = bgfx::getCaps();
        const bool split_streams = !aligned && !data->vertices.empty() &&
                                   caps->limits.maxVertexStreams >= 2;
        const bool use_page =
            split_streams && pages && data->meshlets &&
            data->vertices.size() <= StaticVertexPage::capacity &&
            store_vertices(*pages, source, tracker, scope, scene);
        std::uint32_t attribute_offset = 0;
        if (!use_page && split_streams)
        {
            const auto attributes = make_vertex_layout(&source.format, false);
            const auto attribute_stride = attributes.getStride();
            const auto position_bytes = data->vertices.size() * sizeof(GpuVertex::position);
            const auto first = (position_bytes + attribute_stride - 1) / attribute_stride;
            const auto offset = first * attribute_stride;
            const auto padding = offset - position_bytes;
            if (vertex_bytes + padding <= std::numeric_limits<std::uint32_t>::max())
            {
                attributes_layout_ = bgfx::createVertexLayout(attributes);
            }
            if (bgfx::isValid(attributes_layout_))
            {
                layout = position_layout();
                attribute_offset = static_cast<std::uint32_t>(offset);
                first_attribute_vertex_ = static_cast<std::uint32_t>(first);
                vertex_padding_ = static_cast<std::uint16_t>(padding);
            }
        }
        if (!use_page)
        {
            const auto* bytes = copy_vertex_data(source, aligned, stride, attribute_offset);
            if (!bytes)
            {
                release();
                return false;
            }
            vertices = bgfx::createVertexBuffer(bytes, layout, BGFX_BUFFER_COMPUTE_READ);
        }
        if (!vertices_ready() || !create_base_indices(mesh_storage::indices(*data), pool,
                                                    pool ? baked->index_keys.front() : 0))
        {
            release();
            return false;
        }
    }
    submeshes_ = data->submeshes;
    for (const auto& level : data->lods)
    {
        Lod lod;
        lod.submeshes = level->submeshes;
        if (!lod.indices.acquire(mesh_storage::indices(*level), pool,
                                 pool ? baked->index_keys[lods_.size() + 1] : 0))
        {
            release();
            return false;
        }
        lods_.push_back(std::move(lod));
    }
    if (!resource.retain(renderer.node().world()->resource_loader(), renderer.mesh_resource()))
    {
        release();
        return false;
    }
    vertex_stride_ = stride;
    if (tracker)
    {
        GpuMemoryEntry entry;
        entry.kind = GpuMemoryKind::mesh_geometry;
        entry.guid = resource.get()->info().guid;
        entry.creation_scope = scope;
        entry.creation_scene = scene;
        const auto geometry_vertex_bytes =
            page_ ? (page_->byte_size() / StaticVertexPage::capacity) * vertex_count
                  : vertex_buffer_bytes();
        entry.logical_bytes =
            geometry_vertex_bytes + index_buffer_bytes(true) + skin.size() * sizeof(skin[0]);
        entry.shared_backing_id = page_ ? page_->memory.id() : 0;
        memory_.track(tracker, std::move(entry));
    }
    return true;
}

std::array<float, 3> GpuGeometry::transparent_center(const schema::MeshDataT& mesh,
                                                     std::size_t submesh)
{
    if (transparent_centers_.empty())
    {
        transparent_centers_.resize(std::max<std::size_t>(1, mesh.submeshes.size()));
    }
    auto& cached = transparent_centers_[submesh];
    if (!cached)
    {
        ENGINE_PROFILE_ZONE("Render.buildTransparentSortCenter");
        const auto indices = mesh_storage::indices(mesh);
        const auto first = mesh.submeshes.empty() ? 0U : mesh.submeshes[submesh].first_index();
        const auto count =
            mesh.submeshes.empty() ? indices.size() : mesh.submeshes[submesh].index_count();
        std::array<float, 3> low, high;
        low.fill(std::numeric_limits<float>::max());
        high.fill(std::numeric_limits<float>::lowest());
        for (std::size_t offset = first; offset < first + count; ++offset)
        {
            const auto& vertex = mesh.vertices[indices[offset]];
            const std::array point{vertex.x(), vertex.y(), vertex.z()};
            for (std::size_t axis = 0; axis < 3; ++axis)
            {
                low[axis] = std::min(low[axis], point[axis]);
                high[axis] = std::max(high[axis], point[axis]);
            }
        }
        cached = std::array{(low[0] + high[0]) * .5F, (low[1] + high[1]) * .5F,
                            (low[2] + high[2]) * .5F};
    }
    return *cached;
}

bool GpuGeometry::skinning_bounds(std::span<const std::array<float, 16>> palette,
                                  std::array<float, 3>& output_minimum,
                                  std::array<float, 3>& output_maximum) const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    output_minimum = {};
    output_maximum = {};
    if (joint_bounds_.empty() || palette.size() < joint_bounds_.size())
    {
        return false;
    }
    std::array<double, 3> low;
    std::array<double, 3> high;
    low.fill(std::numeric_limits<double>::max());
    high.fill(std::numeric_limits<double>::lowest());
    for (std::size_t joint = 0; joint < joint_bounds_.size(); ++joint)
    {
        const auto& bounds = joint_bounds_[joint];
        if (!bounds.used)
        {
            continue;
        }
        const auto& matrix = palette[joint];
        for (unsigned int corner = 0; corner < 8; ++corner)
        {
            const double x = (corner & 1) ? bounds.maximum[0] : bounds.minimum[0];
            const double y = (corner & 2) ? bounds.maximum[1] : bounds.minimum[1];
            const double z = (corner & 4) ? bounds.maximum[2] : bounds.minimum[2];
            for (std::size_t axis = 0; axis < 3; ++axis)
            {
                const double value = matrix[axis] * x + matrix[axis + 4] * y +
                                     matrix[axis + 8] * z + matrix[axis + 12];
                if (!std::isfinite(value) || std::abs(value) > std::numeric_limits<float>::max())
                {
                    return false;
                }
                low[axis] = std::min(low[axis], value);
                high[axis] = std::max(high[axis], value);
            }
        }
    }
    for (std::size_t axis = 0; axis < 3; ++axis)
    {
        // 留出浮点混合误差，边界必须保守覆盖 GPU 计算结果。
        const double margin = 1.0e-5 * std::max({1.0, std::abs(low[axis]), std::abs(high[axis])});
        if (low[axis] - margin < -std::numeric_limits<float>::max() ||
            high[axis] + margin > std::numeric_limits<float>::max())
        {
            return false;
        }
        output_minimum[axis] = static_cast<float>(low[axis] - margin);
        output_maximum[axis] = static_cast<float>(high[axis] + margin);
    }
    return true;
}

std::uint32_t GpuGeometry::resource_count() const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    std::uint32_t meshlet_count = 0;
    for (const auto& buffers : meshlets_)
    {
        meshlet_count +=
            bgfx::isValid(buffers.indices.handle) + bgfx::isValid(buffers.debug_offsets);
    }
    return meshlet_count + static_cast<std::uint32_t>(bgfx::isValid(vertices)) +
           static_cast<std::uint32_t>(bgfx::isValid(indices_.handle) && !indices_.pool) +
           static_cast<std::uint32_t>(bgfx::isValid(influences)) +
           static_cast<std::uint32_t>(std::ranges::count_if(lods_, [](const Lod& lod)
           { return !lod.indices.pool; }));
}

const GpuGeometry::IndexBuffer* GpuGeometry::index_storage(std::size_t level) const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    return level == 0 ? &indices_ : level <= lods_.size() ? &lods_[level - 1].indices : nullptr;
}

bgfx::IndexBufferHandle GpuGeometry::index_buffer(std::size_t level) const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    const auto* storage = index_storage(level);
    return storage ? storage->handle : bgfx::IndexBufferHandle{bgfx::kInvalidHandle};
}

std::uint32_t GpuGeometry::index_count(std::size_t level) const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    const auto* storage = index_storage(level);
    return storage ? storage->count : 0;
}

bool GpuGeometry::index_uses_16_bits(std::size_t level, bool meshlet) const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    const auto* storage = meshlet ? meshlet_index_storage(level) : index_storage(level);
    return storage && storage->index16;
}

std::uint64_t GpuGeometry::index_buffer_bytes(bool include_shared) const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    std::uint64_t bytes = include_shared || !indices_.pool ? indices_.bytes : 0;
    for (const auto& lod : lods_)
    {
        bytes += include_shared || !lod.indices.pool ? lod.indices.bytes : 0;
    }
    for (const auto& buffers : meshlets_)
    {
        bytes += buffers.indices.bytes;
    }
    return bytes;
}

std::span<const schema::MeshSubmesh> GpuGeometry::submeshes(std::size_t level) const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    if (level == 0)
    {
        return submeshes_;
    }
    return level <= lods_.size() ? std::span<const schema::MeshSubmesh>(lods_[level - 1].submeshes)
                                 : std::span<const schema::MeshSubmesh>{};
}

std::size_t GpuGeometry::lod_count() const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    return lods_.size() + 1;
}

void GpuGeometry::release() noexcept
{
    ENGINE_PROFILE_FUNCTION();
    release_meshlets();
    for (auto& lod : lods_)
    {
        lod.indices.release();
    }
    lods_.clear();
    submeshes_.clear();
    transparent_centers_.clear();
    for (auto* handle : {&vertices, &influences})
    {
        if (bgfx::isValid(*handle))
        {
            bgfx::destroy(*handle);
            *handle = BGFX_INVALID_HANDLE;
        }
    }
    if (bgfx::isValid(attributes_layout_))
    {
        bgfx::destroy(attributes_layout_);
        attributes_layout_ = BGFX_INVALID_HANDLE;
    }
    if (page_)
    {
        page_->release_range(first_vertex_, vertex_count);
        page_.reset();
    }
    first_vertex_ = 0;
    indices_.release();
    memory_.reset();
    resource.reset();
    joint_bounds_.clear();
    vertex_count = 0;
    first_attribute_vertex_ = 0;
    vertex_stride_ = sizeof(GpuVertex);
    vertex_padding_ = 0;
}

std::uint64_t GpuGeometry::meshlet_upload_bytes(bool debug) const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    const auto* mesh = resource.data<MeshResource>();
    if (!mesh)
    {
        return 0;
    }
    const auto bytes =
        [&](mesh_storage::MeshIndexView regular, const schema::MeshletDataT* meshlets)
    {
        ENGINE_PROFILE_FUNCTION_PROBE();
        if (!meshlets)
        {
            return std::uint64_t{0};
        }
        const auto index_bytes =
            meshlets_.empty() && !shares_meshlet_indices(*meshlets, regular)
                ? mesh_storage::meshlet_indices(*meshlets, regular).size() * sizeof(std::uint32_t)
                : 0;
        const auto debug_bytes =
            debug && !meshlet_debug_ready_ ? meshlets->meshlets.size() * sizeof(std::uint32_t) : 0;
        return static_cast<std::uint64_t>(index_bytes) + debug_bytes;
    };
    auto total = bytes(mesh_storage::indices(*mesh), mesh->meshlets.get());
    for (const auto& lod : mesh->lods)
    {
        total += bytes(mesh_storage::indices(*lod), lod->meshlets.get());
    }
    return total;
}

bool GpuGeometry::meshlets_ready(bool debug) const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    return !meshlets_.empty() && (!debug || meshlet_debug_ready_);
}

bool GpuGeometry::prepare_meshlets(bool debug)
{
    ENGINE_PROFILE_FUNCTION();
    if (meshlets_ready(debug))
    {
        return true;
    }
    const auto* data = resource.data<MeshResource>();
    if (!data)
    {
        return false;
    }
    const bool needs_indices = meshlets_.empty();
    meshlets_.resize(data->lods.size() + 1);
    for (std::size_t level = 0; level < meshlets_.size(); ++level)
    {
        const auto* source =
            level == 0 ? data->meshlets.get() : data->lods[level - 1]->meshlets.get();
        if (!source)
        {
            continue;
        }
        auto& buffers = meshlets_[level];
        const auto regular = level == 0 ? mesh_storage::indices(*data)
                                        : mesh_storage::indices(*data->lods[level - 1]);
        if (needs_indices && !shares_meshlet_indices(*source, regular) &&
            !buffers.indices.upload(mesh_storage::meshlet_indices(*source, regular)))
        {
            release_meshlets();
            return false;
        }
        buffers.ready = true;
    }
    if (!debug)
    {
        return true;
    }

    bgfx::VertexLayout layout;
    layout.begin().add(bgfx::Attrib::TexCoord0, 1, bgfx::AttribType::Float).end();
    for (std::size_t level = 0; level < meshlets_.size(); ++level)
    {
        const auto* source =
            level == 0 ? data->meshlets.get() : data->lods[level - 1]->meshlets.get();
        if (!source)
        {
            continue;
        }
        const auto size = source->meshlets.size() * sizeof(std::uint32_t);
        if (size > UINT32_MAX)
        {
            release_meshlet_debug();
            return false;
        }
        const auto* memory = bgfx::alloc(static_cast<std::uint32_t>(size));
        auto* offsets = reinterpret_cast<std::uint32_t*>(memory->data);
        std::ranges::transform(source->meshlets, offsets,
                               [](const auto& cluster)
                               {
                                   ENGINE_PROFILE_FUNCTION_PROBE();
                                   return cluster.first_index();
                               });
        auto& handle = meshlets_[level].debug_offsets;
        handle = bgfx::createVertexBuffer(memory, layout, BGFX_BUFFER_COMPUTE_READ);
        if (!bgfx::isValid(handle))
        {
            release_meshlet_debug();
            return false;
        }
    }
    meshlet_debug_ready_ = true;
    return true;
}

void GpuGeometry::release_meshlet_debug() noexcept
{
    ENGINE_PROFILE_FUNCTION();
    for (auto& buffers : meshlets_)
    {
        if (bgfx::isValid(buffers.debug_offsets))
        {
            bgfx::destroy(buffers.debug_offsets);
            buffers.debug_offsets = BGFX_INVALID_HANDLE;
        }
    }
    meshlet_debug_ready_ = false;
}

void GpuGeometry::release_meshlets() noexcept
{
    ENGINE_PROFILE_FUNCTION();
    release_meshlet_debug();
    for (auto& buffers : meshlets_)
    {
        buffers.indices.release();
    }
    meshlets_.clear();
}

const GpuGeometry::IndexBuffer* GpuGeometry::meshlet_index_storage(std::size_t level) const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    if (level >= meshlets_.size() || !meshlets_[level].ready)
    {
        return nullptr;
    }
    const auto& storage = meshlets_[level].indices;
    return bgfx::isValid(storage.handle) ? &storage : index_storage(level);
}

bgfx::IndexBufferHandle GpuGeometry::meshlet_indices(std::size_t level) const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    const auto* storage = meshlet_index_storage(level);
    return storage ? storage->handle : bgfx::IndexBufferHandle{bgfx::kInvalidHandle};
}

bgfx::VertexBufferHandle GpuGeometry::meshlet_debug_offsets(std::size_t level) const noexcept
{
    ENGINE_PROFILE_FUNCTION();
    return level < meshlets_.size() ? meshlets_[level].debug_offsets
                                    : bgfx::VertexBufferHandle{bgfx::kInvalidHandle};
}

} // namespace engine::render_detail
