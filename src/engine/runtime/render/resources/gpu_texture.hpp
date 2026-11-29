#pragma once

#include "runtime/performance/function_profile.hpp"

#include "runtime/performance/memory_profiling.hpp"
#include "runtime/render/gpu_memory_tracker.hpp"
#include "runtime/resource/resource_reference.hpp"
#include "runtime/resource/types/texture_resource.hpp"

#include <bgfx/bgfx.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <unordered_map>
#include <vector>

namespace engine
{
class Resource;
}

namespace engine::render_detail
{

struct TextureStagingPixels
{
    TextureStagingPixels() = default;
    TextureStagingPixels(TextureStagingPixels&&) noexcept = default;
    TextureStagingPixels& operator=(TextureStagingPixels&& other) noexcept;
    void resize(std::size_t size);

    std::vector<std::uint8_t> bytes;

private:
    [[no_unique_address]] memory_profile::Allocation allocation_;
};

struct TextureRegion
{
    const schema::TextureDataT* data = nullptr;
    bgfx::TextureFormat::Enum format = bgfx::TextureFormat::RGBA8;
    std::size_t bytes = 0;
    std::uint32_t mip = 0;
    std::uint32_t face = 0;
    std::uint64_t byte_offset = 0;

    // Consume this upload range and describe the remainder or the next mip/face.
    void advance() noexcept;
};

[[nodiscard]] std::size_t texture_region_bytes(const TextureRegion& part, std::uint64_t offset,
                                               std::size_t maximum) noexcept;

struct PreparedTexture : TextureRegion
{
    [[nodiscard]] bool describe(ResourceLoader* loader, ResourceHandle source,
                                const bgfx::Caps& caps, std::size_t max_bytes);
    // Select a complete raw mip chain or a bounded batch of individual upload ranges.
    [[nodiscard]] std::size_t batch_size(std::size_t available) noexcept;
    // Reads only the retained source; one buffer holds the batch in upload order.
    [[nodiscard]] bool prepare(std::size_t total_bytes);

    ResourceReference resource;
    std::uint64_t flags = 0;
    bool initial_image = false;
    TextureStagingPixels pixels;
    std::span<const std::uint8_t> view;
};

// SceneGpuResources 独占纹理句柄，源资源共享引用随 GPU 纹理一起释放。
// 创建、移动和释放仅在 bgfx API 所属主线程且 bgfx 生命周期内执行。
struct GpuTexture
{
    GpuTexture() = default;
    ~GpuTexture() noexcept;
    GpuTexture(const GpuTexture&) = delete;
    GpuTexture& operator=(const GpuTexture&) = delete;
    GpuTexture(GpuTexture&& other) noexcept;
    GpuTexture& operator=(GpuTexture&& other) noexcept;

    // 调用前释放旧句柄；失败后的部分初始化由 release 或析构清理。
    [[nodiscard]] bool create(PreparedTexture& prepared, GpuMemoryTracker* tracker = nullptr,
                              SceneScopeId scope = {}, std::uint64_t scene = 0,
                              const std::shared_ptr<std::atomic_uint64_t>& queued_bytes = {});
    [[nodiscard]] bool upload(const PreparedTexture& part);
    void release() noexcept;
    [[nodiscard]] bool matches(ResourceHandle source) const noexcept
    {
        ENGINE_PROFILE_FUNCTION_PROBE();
        const Resource* value = nullptr;
        return resource.loader() && resource.loader()->get(source, value) == ResourceError::none &&
               value == resource.get();
    }

    ResourceReference resource;
    bgfx::TextureHandle handle = BGFX_INVALID_HANDLE;
    std::uint32_t sampler_flags = 0;
    [[no_unique_address]] GpuMemoryAllocation memory;
};

using TextureTable = std::unordered_map<const Resource*, GpuTexture>;

// 同一个场景表中的获取均由宿主注入的同一加载器发放。
[[nodiscard]] inline const GpuTexture* find_texture(const TextureTable& textures,
                                                    ResourceHandle handle) noexcept
{
    ENGINE_PROFILE_FUNCTION_PROBE();
    if (textures.empty())
    {
        return nullptr;
    }
    const auto* loader = textures.begin()->second.resource.loader();
    const Resource* source = nullptr;
    if (!loader || loader->get(handle, source) != ResourceError::none)
    {
        return nullptr;
    }
    const auto found = textures.find(source);
    return found == textures.end() ? nullptr : &found->second;
}

} // namespace engine::render_detail
