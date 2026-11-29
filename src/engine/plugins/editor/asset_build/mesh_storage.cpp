#include "plugins/editor/asset_build/mesh_storage.hpp"

#include "editor/asset_pipeline/asset_io.hpp"
#include "runtime/schema/mesh_generated.h"

#include <zstd.h>

namespace engine::plugins::asset_build
{
bool pack_mesh(schema::AssetEntryT& entry, ByteBuffer& entity, std::string& error)
{
    if (!entry.location || entry.header_size >= entity.size())
    {
        error = "Missing mesh payload: " + entry.path;
        return false;
    }
    const ByteView payload = ByteView(entity).subspan(entry.header_size);
    flatbuffers::Verifier verifier(reinterpret_cast<const std::uint8_t*>(payload.data()),
                                   payload.size());
    if (payload.size() > 64U * 1024U * 1024U || !schema::VerifyMeshDataBuffer(verifier))
    {
        error = "Invalid imported mesh: " + entry.path;
        return false;
    }
    ByteBuffer compressed(ZSTD_compressBound(payload.size()));
    const auto size =
        ZSTD_compress(compressed.data(), compressed.size(), payload.data(), payload.size(), 3);
    if (ZSTD_isError(size))
    {
        error = "Cannot compress mesh: " + entry.path;
        return false;
    }
    if (size >= payload.size())
    {
        return true;
    }
    ByteBuffer result;
    std::uint32_t header_size = 0;
    if (!ResourceSystem::encode_resource(entry.guid, entry.kind, ByteView(compressed).first(size),
                                         result, header_size))
    {
        error = "Cannot write compressed mesh: " + entry.path;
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
