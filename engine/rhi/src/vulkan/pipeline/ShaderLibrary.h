#pragma once

#include <memory>
#include <optional>

#include <volk.h>

#include "core/SlotPool.h"
#include "core/ThreadAffinity.h"
#include "rhi/Queue.h"
#include "rhi/Shader.h"
#include "vulkan/core/VulkanDevice.h"

namespace ar::rhi {

struct ResolvedShader {
    VkShaderModule module = VK_NULL_HANDLE;
    ShaderMeta meta{};
    RetireRecordId retireId = kInvalidRetireRecordId;
};

struct ShaderLibrary::Impl {
    struct Entry {
        VkShaderModule module = VK_NULL_HANDLE;
        ShaderMeta meta{};
        RetireRecordId retireId = kInvalidRetireRecordId;
    };

    core::ThreadOwnerGuard ownerThread;
    const detail::VulkanDevice* vulkan = nullptr;
    RetireQueue* retireQueue = nullptr;
    core::SlotPool<Entry, ShaderTag> pool;

    [[nodiscard]] static std::unique_ptr<ShaderLibrary>
    create(const detail::VulkanDevice& vulkan, RetireQueue& retireQueue);

    [[nodiscard]] std::optional<ResolvedShader> resolve(ShaderHandle handle) const noexcept;
    void destroyAll() noexcept;
};

} // namespace ar::rhi
