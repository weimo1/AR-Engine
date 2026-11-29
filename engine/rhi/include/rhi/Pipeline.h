#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include "core/Error.h"
#include "rhi/Handles.h"
#include "rhi/Types.h"

namespace ar::rhi {

namespace detail {
struct RhiAccess;
}

struct SpecializationEntry {
    std::uint32_t constantId = 0u;
    std::uint32_t valueBits = 0u;

    constexpr bool operator==(const SpecializationEntry&) const noexcept = default;
};

enum class VertexInputRate : std::uint8_t {
    PerVertex = 0u,
    PerInstance = 1u,
};

struct VertexBindingDesc {
    std::uint32_t binding = 0u;
    std::uint32_t stride = 0u;
    VertexInputRate inputRate = VertexInputRate::PerVertex;

    constexpr bool operator==(const VertexBindingDesc&) const noexcept = default;
};

struct VertexAttributeDesc {
    std::uint32_t location = 0u;
    std::uint32_t binding = 0u;
    Format format = Format::Undefined;
    std::uint32_t offset = 0u;

    constexpr bool operator==(const VertexAttributeDesc&) const noexcept = default;
};

struct VertexInputLayout {
    std::vector<VertexBindingDesc> bindings;
    std::vector<VertexAttributeDesc> attributes;

    bool operator==(const VertexInputLayout&) const noexcept = default;
};

struct RasterState {
    CullMode cullMode = CullMode::Back;
    FrontFace frontFace = FrontFace::CounterClockwise;
    PolygonMode polygonMode = PolygonMode::Fill;
    bool depthClampEnable = false;
    bool depthBiasEnable = false;
    bool dynamicDepthBias = false;
    float depthBiasConstantFactor = 0.0F;
    float depthBiasSlopeFactor = 0.0F;

    constexpr bool operator==(const RasterState&) const noexcept = default;
};

struct DepthStencilState {
    bool depthTestEnable = false;
    bool depthWriteEnable = false;
    CompareOp depthCompare = CompareOp::GreaterOrEqual; // Reverse-Z default

    constexpr bool operator==(const DepthStencilState&) const noexcept = default;
};

struct BlendState {
    bool enable = false;
    BlendFactor srcColor = BlendFactor::One;
    BlendFactor dstColor = BlendFactor::Zero;
    BlendOp colorOp = BlendOp::Add;
    BlendFactor srcAlpha = BlendFactor::One;
    BlendFactor dstAlpha = BlendFactor::Zero;
    BlendOp alphaOp = BlendOp::Add;
    std::uint8_t colorWriteMask = 0xFu;

    constexpr bool operator==(const BlendState&) const noexcept = default;
};

inline constexpr std::uint32_t kMaxColorAttachments = 8u;

// Value-semantic Graphics PSO descriptor (replaces legacy PipelineKind).
// Viewport, scissor, load/store ops, and clear values are dynamic and excluded from PSO identity.
struct GraphicsPipelineDesc {
    ShaderHandle vertexShader{};
    ShaderHandle fragmentShader{};
    std::vector<SpecializationEntry> vertexSpecs;
    std::vector<SpecializationEntry> fragmentSpecs;

    VertexInputLayout vertexInput{};
    PrimitiveTopology topology = PrimitiveTopology::TriangleList;
    RasterState raster{};
    DepthStencilState depthStencil{};
    std::array<BlendState, kMaxColorAttachments> colorBlends{};
    std::array<Format, kMaxColorAttachments> colorFormats{};
    std::uint32_t colorFormatCount = 0u;
    Format depthFormat = Format::Undefined;
    Format stencilFormat = Format::Undefined;
    SampleCount samples = SampleCount::Count1;
    std::uint32_t viewMask = 0u;
    std::string_view debugName;
};

struct ComputePipelineDesc {
    ShaderHandle computeShader{};
    std::vector<SpecializationEntry> specs;
    std::string_view debugName;
};

struct DriverCacheStatus {
    bool persistenceEnabled = false;
    bool loadedFromDisk = false;
    bool fellBackToEmpty = false;
    std::size_t loadedPayloadBytes = 0u;
};

// Device-owned value-keyed PSO cache supporting both Vulkan 1.3 Descriptor Set and Vulkan 1.4
// Descriptor Heap pipelines from identical SPIR-V modules, backed by optional persistent disk
// VkPipelineCache.
// Threading: device owner thread only.
class PipelineCache {
public:
    struct Impl;

    ~PipelineCache();

    PipelineCache(const PipelineCache&) = delete;
    PipelineCache& operator=(const PipelineCache&) = delete;
    PipelineCache(PipelineCache&&) = delete;
    PipelineCache& operator=(PipelineCache&&) = delete;

    [[nodiscard]] std::expected<PipelineHandle, core::Error>
    getOrCreateGraphicsPipeline(const GraphicsPipelineDesc& desc);

    [[nodiscard]] std::expected<PipelineHandle, core::Error>
    getOrCreateComputePipeline(const ComputePipelineDesc& desc);

    // Pre-warms a batch of graphics and compute pipelines, returning total newly compiled PSOs.
    [[nodiscard]] std::expected<std::size_t, core::Error> prewarm(
        std::span<const GraphicsPipelineDesc> graphicsDescs,
        std::span<const ComputePipelineDesc> computeDescs = {});

    void destroy(PipelineHandle handle);

    [[nodiscard]] std::size_t cachedPipelineCount() const noexcept;
    [[nodiscard]] std::uint64_t cacheHits() const noexcept;
    [[nodiscard]] std::uint64_t cacheMisses() const noexcept;
    [[nodiscard]] DriverCacheStatus driverCacheStatus() const noexcept;

private:
    friend struct detail::RhiAccess;

    explicit PipelineCache(std::unique_ptr<Impl> impl) noexcept;

    [[nodiscard]] Impl& impl() noexcept {
        return *m_impl;
    }
    [[nodiscard]] const Impl& impl() const noexcept {
        return *m_impl;
    }

    std::unique_ptr<Impl> m_impl;
};

} // namespace ar::rhi
