#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include <volk.h>

#include "core/SlotPool.h"
#include "core/ThreadAffinity.h"
#include "rhi/Binding.h"
#include "rhi/Pipeline.h"
#include "rhi/Queue.h"
#include "rhi/Shader.h"
#include "vulkan/core/VulkanDevice.h"

namespace ar::rhi {

struct ResolvedPipeline {
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkPipelineBindPoint bindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    RetireRecordId retireId = kInvalidRetireRecordId;
};

struct PipelineCache::Impl {
    struct CanonicalComputeKey {
        std::uint64_t layoutHash = 0u;
        std::uint64_t shaderContentHash = 0u;
        std::string entryPoint;
        std::vector<SpecializationEntry> specs;

        bool operator==(const CanonicalComputeKey&) const noexcept = default;
    };

    struct CanonicalGraphicsKey {
        std::uint64_t layoutHash = 0u;
        std::uint64_t vertContentHash = 0u;
        std::string vertEntry;
        std::uint64_t fragContentHash = 0u;
        std::string fragEntry;
        std::vector<SpecializationEntry> vertSpecs;
        std::vector<SpecializationEntry> fragSpecs;
        VertexInputLayout vertexInput{};
        PrimitiveTopology topology = PrimitiveTopology::TriangleList;
        RasterState raster{};
        DepthStencilState depthStencil{};
        std::uint32_t colorFormatCount = 0u;
        std::array<Format, kMaxColorAttachments> colorFormats{};
        std::array<BlendState, kMaxColorAttachments> colorBlends{};
        Format depthFormat = Format::Undefined;
        Format stencilFormat = Format::Undefined;
        SampleCount samples = SampleCount::Count1;
        std::uint32_t viewMask = 0u;

        bool operator==(const CanonicalGraphicsKey&) const noexcept = default;
    };

    struct Entry {
        VkPipeline pipeline = VK_NULL_HANDLE;
        VkPipelineBindPoint bindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        RetireRecordId retireId = kInvalidRetireRecordId;
        std::uint64_t keyHash = 0u;
        bool isCompute = false;
        CanonicalComputeKey computeKey{};
        CanonicalGraphicsKey graphicsKey{};
    };

    core::ThreadOwnerGuard ownerThread;
    const detail::VulkanDevice* vulkan = nullptr;
    RetireQueue* retireQueue = nullptr;
    BindingSystem* binding = nullptr;
    ShaderLibrary* shaders = nullptr;
    core::SlotPool<Entry, PipelineTag> pool;
    std::unordered_map<std::uint64_t, std::vector<PipelineHandle>> computeBuckets;
    std::unordered_map<std::uint64_t, std::vector<PipelineHandle>> graphicsBuckets;

    [[nodiscard]] static std::unique_ptr<PipelineCache> create(
        const detail::VulkanDevice& vulkan,
        RetireQueue& retireQueue,
        BindingSystem& binding,
        ShaderLibrary& shaders);

    [[nodiscard]] std::optional<ResolvedPipeline> resolve(PipelineHandle handle) const noexcept;
    void destroyAll() noexcept;
};

} // namespace ar::rhi
