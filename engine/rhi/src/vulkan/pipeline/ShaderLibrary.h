#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>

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

    struct ManifestRecord {
        ShaderId id{};
        std::string debugId;
        ShaderStage stage = ShaderStage::Vertex;
        std::string entryPoint = "main";
        std::filesystem::path spvPath;
        std::filesystem::path metaPath;
        bool requireMeta = false;
    };

    struct ReloadCandidate {
        VkShaderModule module = VK_NULL_HANDLE;
        ShaderMeta meta{};
    };

    core::ThreadOwnerGuard ownerThread;
    const detail::VulkanDevice* vulkan = nullptr;
    RetireQueue* retireQueue = nullptr;
    core::SlotPool<Entry, ShaderTag> pool;
    std::unordered_map<std::uint64_t, ManifestRecord> manifestById;
    std::unordered_map<std::uint64_t, ShaderHandle> loadedById;

    [[nodiscard]] static std::unique_ptr<ShaderLibrary>
    create(const detail::VulkanDevice& vulkan, RetireQueue& retireQueue);

    [[nodiscard]] std::optional<ResolvedShader> resolve(ShaderHandle handle) const noexcept;

    [[nodiscard]] std::expected<ReloadCandidate, core::Error>
    createCandidate(std::span<const std::uint32_t> spirv, const ShaderMeta& meta) const;
    void discardCandidate(ReloadCandidate& candidate) const noexcept;
    [[nodiscard]] std::expected<void, core::Error>
    commitCandidate(ShaderHandle target, ReloadCandidate&& candidate);

    void destroyAll() noexcept;
};

} // namespace ar::rhi
