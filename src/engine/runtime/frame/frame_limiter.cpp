#include "runtime/frame/frame_limiter.hpp"
#include "runtime/frame/frame_deadline.hpp"
#include "runtime/performance/function_profile.hpp"

#include <thread>

namespace engine
{

bool FrameLimiter::set_target_frame_rate(std::int32_t rate) noexcept
{
    ENGINE_PROFILE_FUNCTION_PROBE();
    if (rate != -1 && rate <= 0)
    {
        return false;
    }
    if (rate != target_frame_rate_)
    {
        previous_deadline_.reset();
        target_frame_rate_ = rate;
    }
    return true;
}

std::int32_t FrameLimiter::target_frame_rate() const noexcept
{
    ENGINE_PROFILE_FUNCTION_PROBE();
    return target_frame_rate_;
}

void FrameLimiter::begin_frame() noexcept
{
    ENGINE_PROFILE_FUNCTION_PROBE();
    if (frame_started_)
    {
        previous_deadline_.reset();
    }
    frame_start_ = std::chrono::steady_clock::now();
    frame_started_ = true;
}

void FrameLimiter::end_frame()
{
    ENGINE_PROFILE_FUNCTION_PROBE();
    if (!frame_started_)
    {
        return;
    }
    frame_started_ = false;
    if (target_frame_rate_ == -1)
    {
        return;
    }
    const auto duration = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        std::chrono::duration<double>(1.0 / static_cast<double>(target_frame_rate_)));
    previous_deadline_ = frame_detail::frame_deadline(
        frame_start_, std::chrono::steady_clock::now(), duration, previous_deadline_);
    if (previous_deadline_)
    {
        std::this_thread::sleep_until(*previous_deadline_);
    }
}

void FrameLimiter::reset() noexcept
{
    ENGINE_PROFILE_FUNCTION_PROBE();
    frame_start_ = {};
    previous_deadline_.reset();
    target_frame_rate_ = -1;
    frame_started_ = false;
}

} // namespace engine
