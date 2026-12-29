#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "FrameGpu.h"
#include "HzbOcclusionGpu.h"
#include "InstanceGpu.h"
#include "core/Error.h"
#include "params/GeometryParams.h"
#include "passes/common/RenderContext.h"
#include "passes/geometry/GpuCullPass.h"
#include "render/View.h"
#include "render/frame/RenderPipelineTypes.h"
#include "render/graph/RenderGraph.h"
#include "rhi/Types.h"

namespace ar::render {

// ============================================================================
// Typed shader push contracts for T139–T143 HZB build, query, cull & debug vis
// ============================================================================

template <> struct ShaderPushContract<gpu::RenderHzbCopyPushParams> {
    using Push = gpu::RenderHzbCopyPushParams;
    static constexpr std::string_view kDefaultLabel = "HzbCopyMip0";
    static constexpr std::array<std::uint32_t, 3> kDefaultWorkgroupSize{8u, 8u, 1u};
    static constexpr std::array<ShaderSlotSpec<Push>, 2> kSlots{{
        depthSlot<Push>(&Push::depthSlot, "depthSlot"),
        writeStorageTextureSlot<Push>(&Push::dstSlot, "dstSlot", rhi::Format::R32Float),
    }};
    static std::string summarizePush(const Push& p) {
        return std::string(
                   (p.modeFlags & gpu::kHzbBuildFlagClosest) != 0u ? "closest" : "furthest") +
               " " + std::to_string(p.width) + "x" + std::to_string(p.height);
    }
};

template <> struct ShaderPushContract<gpu::RenderHzbReducePushParams> {
    using Push = gpu::RenderHzbReducePushParams;
    static constexpr std::string_view kDefaultLabel = "HzbReduce";
    static constexpr std::array<std::uint32_t, 3> kDefaultWorkgroupSize{8u, 8u, 1u};
    static constexpr std::array<ShaderSlotSpec<Push>, 2> kSlots{{
        colorSlot<Push>(&Push::srcSlot, "srcSlot", rhi::Format::R32Float, false),
        writeStorageTextureSlot<Push>(&Push::dstSlot, "dstSlot", rhi::Format::R32Float),
    }};
    static std::string summarizePush(const Push& p) {
        return std::string(
                   (p.modeFlags & gpu::kHzbBuildFlagClosest) != 0u ? "closest " : "furthest ") +
               std::to_string(p.srcWidth) + "x" + std::to_string(p.srcHeight) + "->" +
               std::to_string(p.dstWidth) + "x" + std::to_string(p.dstHeight);
    }
};

template <> struct ShaderPushContract<gpu::RenderHzbQueryPushParams> {
    using Push = gpu::RenderHzbQueryPushParams;
    static constexpr std::string_view kDefaultLabel = "HzbOcclusionQuery";
    static constexpr std::array<std::uint32_t, 3> kDefaultWorkgroupSize{64u, 1u, 1u};
    static constexpr std::array<ShaderSlotSpec<Push>, 5> kSlots{{
        bufferSlot<gpu::InstanceGpu, Push>(&Push::instancesSlot, "instancesSlot"),
        bufferSlot<gpu::FrameGpu, Push>(&Push::frameSlot, "frameSlot"),
        colorSlot<Push>(&Push::hzbSlot, "hzbSlot", rhi::Format::R32Float, true),
        writeBufferSlot<gpu::HzbOcclusionResultGpu, Push>(&Push::resultsSlot, "resultsSlot"),
        readWriteBufferSlot<gpu::HzbOcclusionSummaryGpu, Push>(&Push::summarySlot, "summarySlot"),
    }};
    static std::string summarizePush(const Push& p) {
        return "instances=" + std::to_string(p.instanceCount) +
               " mips=" + std::to_string(p.mipCount) +
               " guard=" + std::to_string(p.rectGuardPixels);
    }
};

template <> struct ShaderPushContract<gpu::RenderHzbCullPushParams> {
    using Push = gpu::RenderHzbCullPushParams;
    static constexpr std::string_view kDefaultLabel = "HzbOcclusionCull";
    static constexpr std::array<std::uint32_t, 3> kDefaultWorkgroupSize{64u, 1u, 1u};
    static constexpr std::array<ShaderSlotSpec<Push>, 8> kSlots{{
        bufferSlot<gpu::InstanceGpu, Push>(&Push::instancesSlot, "instancesSlot"),
        bufferSlot<gpu::FrameGpu, Push>(&Push::cullFrameSlot, "cullFrameSlot"),
        bufferSlot<gpu::FrameGpu, Push>(&Push::rasterFrameSlot, "rasterFrameSlot"),
        colorSlot<Push>(&Push::hzbSlot, "hzbSlot", rhi::Format::R32Float, true),
        writeBufferSlot<SceneDrawCommand, Push>(&Push::commandsSlot, "commandsSlot"),
        readWriteBufferSlot<CullCounts, Push>(&Push::countsSlot, "countsSlot"),
        readWriteBufferSlot<gpu::HzbCullStatsGpu, Push>(&Push::statsSlot, "statsSlot"),
        writeBufferSlot<gpu::HzbOcclusionResultGpu, Push>(
            &Push::diagResultsSlot, "diagResultsSlot", false),
    }};
    static std::string summarizePush(const Push& p) {
        return "instances=" + std::to_string(p.instanceCount) +
               " cap=" + std::to_string(p.capacity) + " mips=" + std::to_string(p.mipCount);
    }
};

template <> struct ShaderPushContract<gpu::RenderHzbTwoPassClassifyPushParams> {
    using Push = gpu::RenderHzbTwoPassClassifyPushParams;
    static constexpr std::string_view kDefaultLabel = "TwoPassClassify";
    static constexpr std::array<std::uint32_t, 3> kDefaultWorkgroupSize{64u, 1u, 1u};
    static constexpr std::array<ShaderSlotSpec<Push>, 9> kSlots{{
        bufferSlot<gpu::InstanceGpu, Push>(&Push::instancesSlot, "instancesSlot"),
        bufferSlot<gpu::FrameGpu, Push>(&Push::cullFrameSlot, "cullFrameSlot"),
        optionalBufferSlot<std::uint32_t, Push>(&Push::prevSlotMapSlot, "prevSlotMapSlot"),
        optionalBufferSlot<std::uint32_t, Push>(&Push::prevVisibilitySlot, "prevVisibilitySlot"),
        writeBufferSlot<SceneDrawCommand, Push>(&Push::mainCommandsSlot, "mainCommandsSlot"),
        readWriteBufferSlot<CullCounts, Push>(&Push::mainCountsSlot, "mainCountsSlot"),
        writeBufferSlot<std::uint32_t, Push>(&Push::curVisibilitySlot, "curVisibilitySlot"),
        readWriteBufferSlot<gpu::HzbCullStatsGpu, Push>(&Push::statsSlot, "statsSlot"),
        writeBufferSlot<gpu::HzbOcclusionResultGpu, Push>(
            &Push::diagResultsSlot, "diagResultsSlot", false),
    }};
    static std::string summarizePush(const Push& p) {
        return "instances=" + std::to_string(p.instanceCount) + " hist=" +
               std::to_string((p.flags & gpu::kHzbTwoPassFlagHasValidHistory) != 0u ? 1u : 0u);
    }
};

template <> struct ShaderPushContract<gpu::RenderHzbTwoPassRetestPushParams> {
    using Push = gpu::RenderHzbTwoPassRetestPushParams;
    static constexpr std::string_view kDefaultLabel = "TwoPassRetest";
    static constexpr std::array<std::uint32_t, 3> kDefaultWorkgroupSize{64u, 1u, 1u};
    static constexpr std::array<ShaderSlotSpec<Push>, 8> kSlots{{
        bufferSlot<gpu::InstanceGpu, Push>(&Push::instancesSlot, "instancesSlot"),
        bufferSlot<gpu::FrameGpu, Push>(&Push::rasterFrameSlot, "rasterFrameSlot"),
        colorSlot<Push>(&Push::hzbSlot, "hzbSlot", rhi::Format::R32Float, true),
        readWriteBufferSlot<SceneDrawCommand, Push>(&Push::finalCommandsSlot, "finalCommandsSlot"),
        readWriteBufferSlot<CullCounts, Push>(&Push::finalCountsSlot, "finalCountsSlot"),
        readWriteBufferSlot<std::uint32_t, Push>(&Push::curVisibilitySlot, "curVisibilitySlot"),
        readWriteBufferSlot<gpu::HzbCullStatsGpu, Push>(&Push::statsSlot, "statsSlot"),
        readWriteBufferSlot<gpu::HzbOcclusionResultGpu, Push>(
            &Push::diagResultsSlot, "diagResultsSlot", false),
    }};
    static std::string summarizePush(const Push& p) {
        return "instances=" + std::to_string(p.instanceCount) +
               " mips=" + std::to_string(p.mipCount);
    }
};

template <> struct ShaderPushContract<gpu::RenderHzbDebugVisPushParams> {
    using Push = gpu::RenderHzbDebugVisPushParams;
    static constexpr std::string_view kDefaultLabel = "HzbDebugVis";
    static constexpr std::array<std::uint32_t, 3> kDefaultWorkgroupSize{8u, 8u, 1u};
    static constexpr std::array<ShaderSlotSpec<Push>, 3> kSlots{{
        colorSlot<Push>(&Push::hzbSlot, "hzbSlot", rhi::Format::R32Float, true),
        optionalBufferSlot<gpu::HzbOcclusionResultGpu, Push>(
            &Push::diagResultsSlot, "diagResultsSlot"),
        writeStorageTextureSlot<Push>(
            &Push::outDebugSlot, "outDebugSlot", rhi::Format::Rgba16Float),
    }};
    static std::string summarizePush(const Push& p) {
        return "mode=" + std::to_string(p.debugMode) + " mip=" + std::to_string(p.mipLevel);
    }
};

// ============================================================================
// HZB pyramid geometry helpers
// ============================================================================

[[nodiscard]] std::uint32_t computeHzbMipCount(rhi::Extent2D extent) noexcept;
[[nodiscard]] rhi::Extent2D
computeHzbMipExtent(rhi::Extent2D baseExtent, std::uint32_t level) noexcept;
[[nodiscard]] std::uint64_t
estimateHzbPyramidBytes(rhi::Extent2D extent, bool withClosest) noexcept;

// ============================================================================
// Private RenderGraph pass: T139–T143 HZB pyramid, query, cull & two-pass
// ============================================================================

struct HzbPyramidOutput {
    Texture furthest{};
    Texture closest{};
    std::uint32_t mipCount = 0u;
};

struct HzbPyramidGraphOutput {
    RgTexture furthest{};
    RgTexture closest{};
    std::uint32_t mipCount = 0u;
};

struct HzbQueryInput {
    Buffer instances{};
    Buffer frame{};
    Texture furthestHzb{};
    std::uint32_t instanceCount = 0u;
    std::uint32_t rectGuardPixels = 1u;
    float depthBias = 0.0F;
    bool flippedYViewport = true;
};

struct HzbQueryOutput {
    Buffer results{};
    Buffer summary{};
};

struct HzbQueryGraphInput {
    RgBuffer instances{};
    RgBuffer frame{};
    RgTexture furthestHzb{};
    std::uint32_t instanceCount = 0u;
    std::uint32_t rectGuardPixels = 1u;
    float depthBias = 0.0F;
    bool flippedYViewport = true;
};

struct HzbQueryGraphOutput {
    RgBuffer results{};
    RgBuffer summary{};
};

// T141 current-frame frustum + HZB occlusion cull input/output.
struct HzbCullGraphInput {
    RgBuffer instances{};
    RgBuffer cullFrame{};
    RgBuffer rasterFrame{};
    RgTexture furthestHzb{};
    std::uint32_t instanceCount = 0u;
    std::uint32_t capacity = 0u;
    std::uint32_t rectGuardPixels = 1u;
    float depthBias = 0.0F;
    bool flippedYViewport = true;
    bool emitDiagnostics = false;
};

struct HzbCullGraphOutput {
    GpuCullOutputs drawList{};
    RgBuffer stats{};
    RgBuffer diagResults{};
};

// T142 Stage 1 two-pass classify input/output.
struct HzbTwoPassClassifyGraphInput {
    RgBuffer instances{};
    RgBuffer cullFrame{};
    RgBuffer prevSlotMap{};
    RgBuffer prevVisibility{};
    RgBuffer curVisibility{}; // Imported persistent buffer (or transient when no key)
    std::uint32_t instanceCount = 0u;
    std::uint32_t capacity = 0u;
    std::uint32_t prevVisibilityCount = 0u;
    bool hasValidHistory = false;
    bool emitDiagnostics = false;
};

struct HzbTwoPassClassifyGraphOutput {
    GpuCullOutputs mainList{};
    RgBuffer curVisibility{};
    RgBuffer stats{};
    RgBuffer diagResults{};
};

// T142 Stage 3 two-pass post-retest input/output.
struct HzbTwoPassRetestGraphInput {
    RgBuffer instances{};
    RgBuffer rasterFrame{};
    RgTexture furthestHzb{};
    GpuCullOutputs mainList{};
    RgBuffer curVisibility{};
    RgBuffer stats{};
    RgBuffer diagResults{};
    std::uint32_t instanceCount = 0u;
    std::uint32_t capacity = 0u;
    std::uint32_t rectGuardPixels = 1u;
    float depthBias = 0.0F;
    bool flippedYViewport = true;
};

struct HzbTwoPassRetestGraphOutput {
    GpuCullOutputs finalList{};
    RgBuffer curVisibility{};
    RgBuffer stats{};
    RgBuffer diagResults{};
};

// T143 diagnostic visualization input.
struct HzbDebugVisGraphInput {
    RgTexture hzbSource{};
    RgBuffer diagResults{};
    rhi::Extent2D outputExtent{};
    HzbDebugView debugView = HzbDebugView::None;
    std::uint32_t mipLevel = 0u;
    std::uint32_t instanceCount = 0u;
    std::optional<std::uint32_t> inspectedInstanceIndex{};
};

class HzbPass {
public:
    HzbPass() = default;
    ~HzbPass() = default;
    HzbPass(const HzbPass&) = delete;
    HzbPass& operator=(const HzbPass&) = delete;

    [[nodiscard]] std::expected<void, core::Error> prepare(PassPrepareContext& ctx);
    void release() noexcept;

    [[nodiscard]] const HzbSupport& support() const noexcept {
        return m_support;
    }

    [[nodiscard]] HzbPyramidOutput
    renderPyramid(RenderContext& ctx, Texture depth, bool buildClosest) const;

    [[nodiscard]] HzbQueryOutput
    renderDiagnosticQuery(RenderContext& ctx, const HzbQueryInput& input) const;

    [[nodiscard]] std::expected<HzbPyramidGraphOutput, core::Error>
    addPyramidToGraph(RenderGraph& graph, RgTexture depth, bool buildClosest) const;

    [[nodiscard]] std::expected<HzbQueryGraphOutput, core::Error>
    addQueryToGraph(RenderGraph& graph, const HzbQueryGraphInput& inputs) const;

    [[nodiscard]] std::expected<HzbCullGraphOutput, core::Error>
    addCullToGraph(RenderGraph& graph, const HzbCullGraphInput& inputs) const;

    [[nodiscard]] std::expected<HzbTwoPassClassifyGraphOutput, core::Error>
    addTwoPassClassifyToGraph(RenderGraph& graph, const HzbTwoPassClassifyGraphInput& inputs) const;

    [[nodiscard]] std::expected<HzbTwoPassRetestGraphOutput, core::Error>
    addTwoPassRetestToGraph(RenderGraph& graph, const HzbTwoPassRetestGraphInput& inputs) const;

    [[nodiscard]] std::expected<RgTexture, core::Error>
    addDebugVisToGraph(RenderGraph& graph, const HzbDebugVisGraphInput& inputs) const;

private:
    void buildChain(RenderContext& ctx, Texture depth, MipChain& chain, bool closest) const;

    ComputeProgram<gpu::RenderHzbCopyPushParams> m_copyMip0{};
    ComputeProgram<gpu::RenderHzbReducePushParams> m_reduceMip{};
    ComputeProgram<gpu::RenderHzbQueryPushParams> m_query{};
    ComputeProgram<gpu::RenderHzbCullPushParams> m_cull{};
    ComputeProgram<gpu::RenderHzbTwoPassClassifyPushParams> m_twoPassClassify{};
    ComputeProgram<gpu::RenderHzbTwoPassRetestPushParams> m_twoPassRetest{};
    ComputeProgram<gpu::RenderHzbDebugVisPushParams> m_debugVis{};
    HzbSupport m_support{};
};

} // namespace ar::render
