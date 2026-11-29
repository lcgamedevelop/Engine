#pragma once

#include <chrono>
#include <optional>

namespace engine::frame_detail
{

using Clock = std::chrono::steady_clock;

[[nodiscard]] constexpr std::optional<Clock::time_point>
frame_deadline(Clock::time_point start, Clock::time_point now, Clock::duration period,
               std::optional<Clock::time_point> previous) noexcept
{
    auto origin = start;
    // Limit phase correction to one eighth of a frame after a delayed wake.
    if (previous && start >= *previous && start - *previous <= period / 8)
    {
        origin = *previous;
    }
    const auto deadline = origin + period;
    if (now >= deadline)
    {
        return std::nullopt;
    }
    return deadline;
}

} // namespace engine::frame_detail
