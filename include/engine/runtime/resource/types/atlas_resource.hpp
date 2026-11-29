#pragma once

#include "runtime/resource/resource.hpp"
#include "runtime/schema/atlas_generated.h"

#include <string_view>

namespace engine
{
namespace resource_detail
{
template <> struct Payload<schema::AssetKind::atlas>
{
    using Type = schema::AtlasDataT;
};
} // namespace resource_detail

using AtlasResource = ResourceValue<schema::AtlasDataT, schema::AssetKind::atlas>;

// 返回由图集持有的只读区域；未匹配键时返回空指针。
[[nodiscard]] const schema::AtlasRegionT* find_atlas_region(const schema::AtlasDataT& atlas,
                                                            std::string_view key) noexcept;
// 资源名与子图键均可含 #，按文档已声明的最长图集名确定分隔位置。
template <class AtlasMap>
[[nodiscard]] auto find_atlas_reference(const AtlasMap& atlases, std::string_view reference)
{
    auto match = atlases.end();
    for (auto it = atlases.begin(); it != atlases.end(); ++it)
    {
        const auto& name = it->first;
        if (reference.size() > name.size() && reference[name.size()] == '#' &&
            reference.starts_with(name) &&
            (match == atlases.end() || name.size() > match->first.size()))
        {
            match = it;
        }
    }
    return match;
}
} // namespace engine
