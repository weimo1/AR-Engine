#pragma once

#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include <volk.h>

#include "core/Error.h"
#include "core/SlotPool.h"
#include "core/ThreadAffinity.h"
#include "rhi/Binding.h"
#include "rhi/Pipeline.h"
#include "rhi/Queue.h"
#include "rhi/Shader.h"
#include "vulkan/core/VulkanDevice.h"
#include "vulkan/pipeline/DriverPipelineCache.h"
#include "vulkan/pipeline/PipelineKey.h"

namespace ar::rhi {

struct ResolvedPipeline {
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkPipelineBindPoint bindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    RetireRecordId retireId = kInvalidRetireRecordId;
};

struct PipelineCache::Impl {
    struct Entry {
        VkPipeline pipeline = VK_NULL_HANDLE;
        VkPipelineBindPoint bindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        RetireRecordId retireId = kInvalidRetireRecordId;
        std::uint64_t keyHash = 0u;
        bool isCompute = false;
        detail::CanonicalComputeKey computeKey{};
        detail::CanonicalGraphicsKey graphicsKey{};

        // Retained source descriptors for transactional hot-reload rebuilds.
        ShaderHandle computeShader{};
        ShaderHandle vertexShader{};
        ShaderHandle fragmentShader{};
        ComputePipelineDesc computeDesc{};
        GraphicsPipelineDesc graphicsDesc{};
        std::string ownedDebugName;
    };

    struct PreparedPipelineSwap {
        PipelineHandle handle{};
        VkPipeline newPipeline = VK_NULL_HANDLE;
        std::uint64_t newKeyHash = 0u;
        bool isCompute = false;
        detail::CanonicalComputeKey newComputeKey{};
        detail::CanonicalGraphicsKey newGraphicsKey{};
    };

    struct PreparedShaderReload {
        std::vector<PreparedPipelineSwap> swaps;
    };

    core::ThreadOwnerGuard ownerThread;
    const detail::VulkanDevice* vulkan = nullptr;
    RetireQueue* retireQueue = nullptr;
    BindingSystem* binding = nullptr;
    ShaderLibrary* shaders = nullptr;
    const detail::DriverPipelineCache* driverCache = nullptr;
    core::SlotPool<Entry, PipelineTag> pool;
    std::unordered_map<std::uint64_t, std::vector<PipelineHandle>> computeBuckets;
    std::unordered_map<std::uint64_t, std::vector<PipelineHandle>> graphicsBuckets;
    std::uint64_t hitCount = 0u;
    std::uint64_t missCount = 0u;

    [[nodiscard]] static std::unique_ptr<PipelineCache> create(
        const detail::VulkanDevice& vulkan,
        RetireQueue& retireQueue,
        BindingSystem& binding,
        ShaderLibrary& shaders,
        const detail::DriverPipelineCache* driverCache = nullptr);

    [[nodiscard]] std::optional<ResolvedPipeline> resolve(PipelineHandle handle) const noexcept;

    [[nodiscard]] std::expected<VkPipeline, core::Error> buildComputeVkPipeline(
        VkShaderModule shaderModule,
        const ShaderMeta& shaderMeta,
        std::span<const SpecializationEntry> sortedSpecs,
        std::string_view debugName) const;

    [[nodiscard]] std::expected<VkPipeline, core::Error> buildGraphicsVkPipeline(
        VkShaderModule vertModule,
        const ShaderMeta& vertMeta,
        VkShaderModule fragModule,
        const ShaderMeta* fragMeta,
        const GraphicsPipelineDesc& desc,
        std::span<const SpecializationEntry> sortedVertSpecs,
        std::span<const SpecializationEntry> sortedFragSpecs,
        std::string_view debugName) const;

    [[nodiscard]] std::expected<PreparedShaderReload, core::Error> prepareShaderReload(
        ShaderHandle targetShader, VkShaderModule candidateModule, const ShaderMeta& candidateMeta);
    void discardPreparedReload(PreparedShaderReload& prepared) const noexcept;
    std::size_t commitShaderReload(PreparedShaderReload&& prepared);

    void destroyAll() noexcept;
};

} // namespace ar::rhi
