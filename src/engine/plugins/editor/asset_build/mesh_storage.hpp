#pragma once

#include "runtime/resource/resource_system.hpp"

namespace engine::plugins::asset_build
{
// Receives a validated imported or builtin entity. Publishes the new storage metadata on success.
[[nodiscard]] bool pack_mesh(schema::AssetEntryT& entry, ByteBuffer& entity, bool compress,
                             bool bake_static, std::string& error);
} // namespace engine::plugins::asset_build
