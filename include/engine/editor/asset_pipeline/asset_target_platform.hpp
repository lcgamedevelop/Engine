#pragma once

#include <string_view>

namespace engine::editor::asset_pipeline
{

// 空请求解析到宿主平台；不支持的标识返回空视图。
[[nodiscard]] std::string_view resolve_target_platform(std::string_view requested) noexcept;

} // namespace engine::editor::asset_pipeline
