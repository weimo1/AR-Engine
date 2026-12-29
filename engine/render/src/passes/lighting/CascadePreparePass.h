#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <optional>
#include <utility>

#include "FrameGpu.h"
#include "SdsmGpu.h"
#include "ShadowCascadeGpu.h"
#include "core/Error.h"
#include "params/LightingParams.h"
#include "passes/common/ComputeDispatch.h"
#include "passes/common/RenderContext.h"
#include "render/View.h"
#include "render/graph/RenderGraphTypes.h"
#include "render/lighting/DirectionalShadow.h"

namespace ar::render {

template <> struct ShaderPushContract<gpu::RenderCascadePreparePushParams> {
    using Push = gpu::RenderCascadePreparePushParams;
    static constexpr std::string_view kDefaultLabel = "CascadePrepare";
    static constexpr std::array<std::uint32_t, 3> kDefaultWorkgroupSize{4u, 1u, 1u};
    static constexpr std::array<ShaderSlotSpec<Push>, 10> kSlots{{
        bufferSlot<gpu::CascadePrepareParamsGpu, Push>(&Push::paramsSlot, "paramsSlot"),
        bufferSlot<gpu::SceneDepthRangeGpu, Push>(&Push::depthRangeSlot, "depthRangeSlot"),
        bufferSlot<gpu::ShadowRangeHistoryGpu, Push>(&Push::prevHistorySlot, "prevHistorySlot"),
        writeBufferSlot<gpu::ShadowRangeHistoryGpu, Push>(
            &Push::nextHistorySlot, "nextHistorySlot"),
        writeBufferSlot<gpu::ShadowCascadeGpu, Push>(&Push::outCascadeSlot, "outCascadeSlot"),
        writeBufferSlot<gpu::FrameGpu, Push>(&Push::outFrameSlot0, "outFrameSlot0"),
        writeBufferSlot<gpu::FrameGpu, Push>(&Push::outFrameSlot1, "outFrameSlot1"),
        writeBufferSlot<gpu::FrameGpu, Push>(&Push::outFrameSlot2, "outFrameSlot2"),
        writeBufferSlot<gpu::FrameGpu, Push>(&Push::outFrameSlot3, "outFrameSlot3"),
        writeBufferSlot<gpu::SdsmReadbackStatsGpu, Push>(&Push::outStatsSlot, "outStatsSlot"),
    }};
    static std::string summarizePush(const Push&) {
        return "sdsm-cascade-prepare";
    }
};

template <> struct ShaderPushContract<gpu::RenderSdsmDebugVisPushParams> {
    using Push = gpu::RenderSdsmDebugVisPushParams;
    static constexpr std::string_view kDefaultLabel = "SdsmDebugVis";
    static constexpr std::array<std::uint32_t, 3> kDefaultWorkgroupSize{8u, 8u, 1u};
    static constexpr std::array<ShaderSlotSpec<Push>, 6> kSlots{{
        depthSlot<Push>(&Push::depthSlot, "depthSlot", true, false),
        bufferSlot<gpu::FrameGpu, Push>(&Push::frameSlot, "frameSlot"),
        bufferSlot<gpu::ShadowCascadeGpu, Push>(&Push::activeCascadeSlot, "activeCascadeSlot"),
        bufferSlot<gpu::ShadowCascadeGpu, Push>(&Push::fixedCascadeSlot, "fixedCascadeSlot"),
        bufferSlot<gpu::SdsmReadbackStatsGpu, Push>(&Push::statsSlot, "statsSlot"),
        writeStorageTextureSlot<Push>(&Push::outputSlot, "outputSlot", rhi::Format::Rgba16Float),
    }};
    static std::string summarizePush(const Push& p) {
        return "mode=" + std::to_string(p.debugMode) + " " + std::to_string(p.width) + "x" +
               std::to_string(p.height);
    }
};

struct CascadePrepareCpuInput {
    CameraData camera{};
    DirectionalLight light{};
    DirectionalShadowSettings settings{};
    std::optional<SceneWorldBounds> sceneBounds{};
    std::optional<std::pair<float, float>> transparentLinearDepthBounds{};
    bool hasValidPrevHistory = false;
    bool resetHistory = false;
};

struct CascadePrepareGraphInput {
    RgBuffer params{};
    RgBuffer depthRange{};
    RgBuffer prevHistory{};
    RgBuffer nextHistory{}; // Optional persistent history destination; transient created if empty.
};

struct CascadePrepareGraphOutput {
    RgBuffer shadowCascade{};
    std::array<RgBuffer, kMaxShadowCascades> cascadeFrames{};
    RgBuffer nextHistory{};
    RgBuffer stats{};
};

struct SdsmDebugVisGraphInput {
    RgTexture finalDepth{};
    RgBuffer cameraFrame{};
    RgBuffer activeCascade{};
    RgBuffer fixedCascade{};
    RgBuffer stats{};
    rhi::Extent2D outputExtent{};
    std::uint32_t debugMode = 0u;
};

// Validates and packs CPU inputs into the 352-byte CascadePrepareParamsGpu SSBO.
[[nodiscard]] std::expected<gpu::CascadePrepareParamsGpu, core::Error>
buildCascadePrepareParamsGpu(const CascadePrepareCpuInput& input);

// T145.2 & T145.5 GPU CascadePrepare + optional SDSM diagnostic visualization pass.
class CascadePreparePass {
public:
    CascadePreparePass() = default;
    ~CascadePreparePass() = default;
    CascadePreparePass(const CascadePreparePass&) = delete;
    CascadePreparePass& operator=(const CascadePreparePass&) = delete;

    [[nodiscard]] std::expected<void, core::Error> prepare(PassPrepareContext& ctx);
    void release(rhi::BindingSystem& binding) noexcept;
    [[nodiscard]] bool valid() const noexcept {
        return m_prepareProgram.valid() && m_debugVisProgram.valid();
    }

    [[nodiscard]] std::expected<CascadePrepareGraphOutput, core::Error>
    addToGraph(RenderGraph& graph, const CascadePrepareGraphInput& input) const;

    [[nodiscard]] std::expected<RgTexture, core::Error>
    addDebugVisToGraph(RenderGraph& graph, const SdsmDebugVisGraphInput& input) const;

private:
    ComputeProgram<gpu::RenderCascadePreparePushParams> m_prepareProgram{};
    ComputeProgram<gpu::RenderSdsmDebugVisPushParams> m_debugVisProgram{};
};

} // namespace ar::render
