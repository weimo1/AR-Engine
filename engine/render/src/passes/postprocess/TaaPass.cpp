#include "passes/postprocess/TaaPass.h"

#include <array>
#include <string>
#include <utility>

#include "FrameGpu.h"
#include "TemporalGpu.h"
#include "passes/common/PassInputContracts.h"

namespace ar::render {

template <> struct ShaderPushContract<gpu::RenderTaaResolvePushParams> {
    using Push = gpu::RenderTaaResolvePushParams;
    static constexpr std::string_view kDefaultLabel = "TaaResolve";
    static constexpr std::array<std::uint32_t, 3> kDefaultWorkgroupSize{8u, 8u, 1u};
    static constexpr std::array<ShaderSlotSpec<Push>, 12> kSlots = {
        colorSlot(&Push::currentHdrSlot, "currentHdrSlot", rhi::Format::Rgba16Float),
        depthSlot(&Push::currentDepthSlot, "currentDepthSlot"),
        colorSlot(&Push::motionSlot, "motionSlot", rhi::Format::Rgba16Float),
        optionalColorSlot(&Push::prevHdrSlot, "prevHdrSlot", rhi::Format::Rgba16Float),
        optionalColorSlot(&Push::prevDepthSlot, "prevDepthSlot", rhi::Format::R32Float),
        optionalColorSlot(&Push::reactiveSlot, "reactiveSlot"),
        bufferSlot<gpu::FrameGpu>(&Push::frameSlot, "frameSlot"),
        bufferSlot<gpu::TemporalViewGpu>(&Push::temporalViewSlot, "temporalViewSlot"),
        samplerSlot(&Push::linearSamplerSlot, "linearSamplerSlot"),
        writeStorageTextureSlot(&Push::outHdrSlot, "outHdrSlot", rhi::Format::Rgba16Float),
        writeStorageTextureSlot(&Push::outDepthSlot, "outDepthSlot", rhi::Format::R32Float),
        optionalWriteStorageTextureSlot(
            &Push::outDebugSlot, "outDebugSlot", rhi::Format::Rgba16Float),
    };
};

namespace {

[[nodiscard]] std::uint32_t
packTaaModeFlags(const TaaSettings& settings, bool hasHistory, bool reactiveIsRevealage) noexcept {
    std::uint32_t flags = static_cast<std::uint32_t>(settings.clipMode) & 7u;
    flags |= (static_cast<std::uint32_t>(settings.velocityDilation) & 3u) << 3u;
    if (settings.historyFilter == TaaHistoryFilter::CatmullRom5Tap) {
        flags |= (1u << 5u);
    }
    if (settings.currentFilter == TaaCurrentFilter::BlackmanHarris3x3) {
        flags |= (1u << 6u);
    }
    if (settings.adaptiveWeight) {
        flags |= (1u << 7u);
    }
    if (settings.karisWeighting) {
        flags |= (1u << 8u);
    }
    if (settings.skyRotationReprojection) {
        flags |= (1u << 9u);
    }
    if (settings.depthDisocclusion) {
        flags |= (1u << 10u);
    }
    if (hasHistory) {
        flags |= (1u << 11u);
    }
    if (reactiveIsRevealage) {
        flags |= (1u << 12u);
    }
    flags |= (static_cast<std::uint32_t>(settings.debugView) & 31u) << 16u;
    return flags;
}

} // namespace

TaaSupport
evaluateTaaSupport(const rhi::DeviceCaps& caps, const MotionVectorSupport& motionSupport) {
    if (!motionSupport.supported) {
        return TaaSupport{
            false,
            motionSupport.reason.empty()
                ? std::string("Native TAA requires GBuffer motion vector support")
                : motionSupport.reason};
    }
    const auto hasStorage = [&](rhi::Format fmt) noexcept {
        const auto idx = static_cast<std::size_t>(fmt);
        return idx < caps.formatFeatures.size() &&
               (caps.formatFeatures[idx] & rhi::FormatFeatures::StorageImage) !=
                   rhi::FormatFeatures::None;
    };
    if (!hasStorage(rhi::Format::Rgba16Float)) {
        return TaaSupport{
            false, "Native TAA Compute resolve requires Vulkan StorageImage support for RGBA16F"};
    }
    if (!hasStorage(rhi::Format::R32Float)) {
        return TaaSupport{
            false, "Native TAA Compute resolve requires Vulkan StorageImage support for R32Float"};
    }
    return TaaSupport{true, {}};
}

std::expected<void, core::Error>
TaaPass::prepare(PassPrepareContext& ctx, const MotionVectorSupport& motionSupport) {
    const TaaSupport nextSupport = evaluateTaaSupport(ctx.caps(), motionSupport);
    if (!nextSupport.supported) {
        m_resolve.reset();
        m_support = nextSupport;
        m_prepared = true;
        return {};
    }

    ComputeProgram<gpu::RenderTaaResolvePushParams> nextResolve{};
    if (auto ok = prepareComputeStages(
            ctx,
            {nextResolve.stage(
                "render_taa_resolve.comp",
                {
                    .label = "TaaResolve",
                    .workgroupSize = std::array<std::uint32_t, 3>{8u, 8u, 1u},
                })});
        !ok) {
        m_resolve.reset();
        m_support = TaaSupport{false, "TAA compute pipeline unavailable: " + ok.error().message};
        m_prepared = true;
        return {};
    }

    m_resolve = std::move(nextResolve);
    m_support = nextSupport;
    m_prepared = true;
    return {};
}

void TaaPass::release() noexcept {
    m_resolve.reset();
    m_support = {};
    m_prepared = false;
}

std::expected<TaaOutputs, core::Error> TaaPass::addToGraph(
    RenderGraph& graph, const TaaInputs& inputs, const TaaSettings& settings) const {
    if (!m_prepared) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "TaaPass requires prepare before addToGraph"});
    }
    if (!m_support.supported || !m_resolve.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::RequestedApiUnsupported,
                core::ErrorStage::Capability,
                m_support.reason.empty() ? std::string("Native TAA is unsupported on this device")
                                         : m_support.reason});
    }
    if (!settings.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "TaaPass received invalid TaaSettings"});
    }
    if (inputs.extent.width == 0u || inputs.extent.height == 0u) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "TaaPass requires a non-empty render extent"});
    }
    if (!inputs.samplers.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "TaaPass requires valid shared samplers"});
    }

    const bool hasPrevHistory =
        inputs.prevHdrHistory.has_value() && inputs.prevHdrHistory->valid() &&
        inputs.prevDepthHistory.has_value() && inputs.prevDepthHistory->valid();
    const bool hasWriteHdr = inputs.writeHdrHistory.has_value() && inputs.writeHdrHistory->valid();
    const bool hasWriteDepth =
        inputs.writeDepthHistory.has_value() && inputs.writeDepthHistory->valid();
    const bool hasDebug = (settings.debugView != TaaDebugView::None);
    const bool hasReactive = inputs.reactiveMask.has_value() && inputs.reactiveMask->valid();

    auto result = buildEffect<TaaOutputs>(
        graph, "TaaResolve", inputs.samplers, [&](RenderContext& ctx) -> TaaOutputs {
            Texture curHdr = ctx.texture(inputs.currentHdr);
            Texture curDepth = ctx.texture(inputs.currentDepth);
            Texture motion = ctx.texture(inputs.motion);
            Buffer frameBuf = ctx.buffer(inputs.frame);
            Buffer tvBuf = ctx.buffer(inputs.temporalView);

            TextureTarget outHdrTarget = hasWriteHdr ? ctx.borrowTarget(*inputs.writeHdrHistory)
                                                     : ctx.createTexture({
                                                           .name = "PostProcess.TaaResolvedHdr",
                                                           .format = rhi::Format::Rgba16Float,
                                                           .extent = inputs.extent,
                                                       });
            TextureTarget outDepthTarget = hasWriteDepth
                                               ? ctx.borrowTarget(*inputs.writeDepthHistory)
                                               : ctx.createTexture({
                                                     .name = "PostProcess.TaaRefDepth",
                                                     .format = rhi::Format::R32Float,
                                                     .extent = inputs.extent,
                                                 });
            std::optional<TextureTarget> outDebugTarget;
            if (hasDebug) {
                outDebugTarget.emplace(ctx.createTexture({
                    .name = "PostProcess.TaaDebugVis",
                    .format = rhi::Format::Rgba16Float,
                    .extent = inputs.extent,
                }));
            }
            if (ctx.failed()) {
                return {};
            }

            using Push = gpu::RenderTaaResolvePushParams;
            Push params{};
            params.outputWidth = inputs.extent.width;
            params.outputHeight = inputs.extent.height;
            params.modeFlags =
                packTaaModeFlags(settings, hasPrevHistory, inputs.reactiveIsRevealage);
            params.historyAge = inputs.historyAge;
            params.baseHistoryWeight = settings.baseHistoryWeight;
            params.minHistoryWeight = settings.minHistoryWeight;
            params.varianceGamma = settings.varianceGamma;
            params.depthAbsTolerance = settings.depthAbsTolerance;
            params.depthRelTolerance = settings.depthRelTolerance;
            params.velocityRejectScale = settings.velocityRejectionScale;
            params.reactiveStrength = settings.reactiveStrength;

            auto dispatch = ctx.compute(m_resolve);
            dispatch.bindTexture(&Push::currentHdrSlot, curHdr);
            dispatch.bindDepth(&Push::currentDepthSlot, curDepth);
            dispatch.bindTexture(&Push::motionSlot, motion);
            if (hasPrevHistory) {
                dispatch.bindTexture(&Push::prevHdrSlot, ctx.texture(*inputs.prevHdrHistory));
                dispatch.bindTexture(&Push::prevDepthSlot, ctx.texture(*inputs.prevDepthHistory));
            }
            if (hasReactive) {
                dispatch.bindTexture(&Push::reactiveSlot, ctx.texture(*inputs.reactiveMask));
            }
            dispatch.bindBuffer(&Push::frameSlot, frameBuf);
            dispatch.bindBuffer(&Push::temporalViewSlot, tvBuf);
            dispatch.bindSampler(&Push::linearSamplerSlot, inputs.samplers.linearClamp);
            dispatch.writeStorageTexture(&Push::outHdrSlot, outHdrTarget.overwrite());
            dispatch.writeStorageTexture(&Push::outDepthSlot, outDepthTarget.overwrite());
            if (outDebugTarget.has_value()) {
                dispatch.writeStorageTexture(&Push::outDebugSlot, outDebugTarget->overwrite());
            }
            dispatch.pushConstants(params);
            dispatch.dispatchGroups(
                (inputs.extent.width + 7u) / 8u, (inputs.extent.height + 7u) / 8u, 1u);

            TaaOutputs out{};
            out.resolvedHdr = outHdrTarget.current().rg();
            out.refDepth = outDepthTarget.current().rg();
            if (outDebugTarget.has_value()) {
                out.debugVis = outDebugTarget->current().rg();
            }
            out.wroteHistoryImages = hasWriteHdr && hasWriteDepth;
            return out;
        });

    if (!result) {
        return std::unexpected(std::move(result.error()));
    }
    return *result;
}

} // namespace ar::render
