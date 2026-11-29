#include "plugins/editor/asset_build/mesh_storage.hpp"

#include "editor/asset_pipeline/asset_io.hpp"
#include "runtime/resource/mesh_render_data.hpp"
#include "runtime/schema/mesh_generated.h"

#include <zstd.h>

namespace engine::plugins::asset_build
{
bool pack_mesh(schema::AssetEntryT& entry, ByteBuffer& entity, bool compress, bool bake_static,
               std::string& error)
{
    constexpr std::size_t maximum = 64U * 1024U * 1024U;
    if (!entry.location || entry.header_size >= entity.size())
    {
        error = "Missing mesh payload: " + entry.path;
        return false;
    }
    const auto source = ByteView(entity).subspan(entry.header_size);
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(source.data());
    flatbuffers::Verifier verifier(bytes, source.size());
    if (source.size() > maximum || !schema::VerifyMeshDataBuffer(verifier))
    {
        error = "Invalid imported mesh: " + entry.path;
        return false;
    }
    ByteView payload = source;
    flatbuffers::FlatBufferBuilder builder;
    const auto* input = schema::GetMeshData(bytes);
    if (bake_static && (!input->skin() || input->skin()->size() == 0))
    {
        const auto count = input->vertices()->size();
        const auto stride =
            mesh_storage::static_attribute_stride(!input->colors() || input->colors()->size() == 0);
        if (count <= (maximum - source.size()) / stride)
        {
            const auto mesh = schema::UnPackMeshData(bytes);
            mesh->static_render = std::make_unique<schema::MeshStaticRenderDataT>();
            if (!mesh_storage::bake_static_render_data(*mesh, *mesh->static_render))
            {
                error = "Cannot bake static mesh render data: " + entry.path;
                return false;
            }
            schema::FinishMeshDataBuffer(builder, schema::MeshData::Pack(builder, mesh.get()));
            if (builder.GetSize() <= maximum)
            {
                payload = {reinterpret_cast<const std::byte*>(builder.GetBufferPointer()),
                           builder.GetSize()};
            }
        }
    }
    ByteBuffer compressed;
    if (compress)
    {
        compressed.resize(ZSTD_compressBound(payload.size()));
        const auto size = ZSTD_compress(compressed.data(), compressed.size(), payload.data(),
                                        payload.size(), 3);
        if (ZSTD_isError(size))
        {
            error = "Cannot compress mesh: " + entry.path;
            return false;
        }
        if (size < payload.size())
        {
            payload = ByteView(compressed).first(size);
        }
    }
    if (payload.data() == source.data())
    {
        return true;
    }
    ByteBuffer result;
    std::uint32_t header_size = 0;
    if (!ResourceSystem::encode_resource(entry.guid, entry.kind, payload, result, header_size))
    {
        error = "Cannot write mesh payload: " + entry.path;
        return false;
    }
    entry.header_size = header_size;
    entry.content_size = result.size();
    entry.location->length = result.size();
    entry.content_hash = engine::editor::asset_pipeline::hash_bytes(result);
    entity = std::move(result);
    return true;
}
} // namespace engine::plugins::asset_build
