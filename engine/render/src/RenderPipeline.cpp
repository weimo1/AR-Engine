#include "render/RenderPipeline.h"
#include "render/frame/DebugViewResolver.h"
#include "render/graph/PassContext.h"
#include "render/graph/RenderGraph.h"
#include "passes/common/FrameBlackboard.h"

#include <algorithm>
#include <array>
#include <string_view>
#include <utility>

#include "passes/atmosphere/SkyboxPass.h"
#include "passes/geometry/DepthPrepassPass.h"
#include "passes/geometry/GBufferPass.h"
#include "passes/geometry/GpuCullPass.h"
#include "passes/geometry/HzbPass.h"
#include "passes/lighting/CascadePreparePass.h"
#include "passes/lighting/DeferredLightingPass.h"
#include "passes/lighting/GtaoDepthPass.h"
#include "passes/lighting/GtaoPass.h"
#include "passes/lighting/SceneDepthRangePass.h"
#include "passes/lighting/ShadowPass.h"
#include "passes/output/DisplayPass.h"
#include "passes/output/OverlayPass.h"
#include "passes/postprocess/BloomPass.h"
#include "passes/postprocess/FxaaPass.h"
#include "passes/postprocess/ShaderLabPass.h"
#include "passes/postprocess/SharpenPass.h"
#include "passes/postprocess/TaaPass.h"
#include "passes/postprocess/TemporalHistoryExportPass.h"
#include "passes/transparency/OitPasses.h"
#include "passes/transparency/TransparentForwardPass.h"
#ifdef AR_ENABLE_TEST_HOOKS
#include <atomic>
#include "RenderTestHooks.h"
#endif

namespace ar::render {

#ifdef AR_ENABLE_TEST_HOOKS
namespace {
std::atomic<const char*> gForceNextOitUnsupportedReason{nullptr};
std::atomic<const char*> gFailNextPipelinePrepareStep{nullptr};

[[nodiscard]] std::expected<void, core::Error>
maybeFailPrepareStepForTesting(std::string_view stepName) {
    const char* target = gFailNextPipelinePrepareStep.load(std::memory_order_acquire);
    if (target != nullptr && stepName == target &&
        gFailNextPipelinePrepareStep.compare_exchange_strong(
            target, nullptr, std::memory_order_acq_rel)) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InitializationFailed,
                core::ErrorStage::Capability,
                "RenderPipeline injected prepare failure: " + std::string(stepName)});
    }
    return {};
}
} // namespace

namespace detail {
void forceNextOitUnsupportedForTesting(const char* reason) noexcept {
    gForceNextOitUnsupportedReason.store(reason, std::memory_order_release);
}

void failNextPipelinePrepareStepForTesting(const char* stepName) noexcept {
    gFailNextPipelinePrepareStep.store(stepName, std::memory_order_release);
}
} // namespace detail
#else
namespace {
[[nodiscard]] std::expected<void, core::Error>
maybeFailPrepareStepForTesting(std::string_view) noexcept {
    return {};
}
} // namespace
#endif

namespace {

std::unexpected<core::Error> invalidArg(const char* message) {
    return std::unexpected(
        core::Error{core::ErrorCategory::InvalidArguments, core::ErrorStage::Validation, message});
}

std::unexpected<core::Error> invalidState(const char* message) {
    return std::unexpected(
        core::Error{core::ErrorCategory::InvalidState, core::ErrorStage::Validation, message});
}

} // namespace

struct RenderPipeline::Impl {
    struct ViewBuilder;
    struct FormatOutputs {
        DisplayPass display;
        FxaaPass fxaa;
        OverlayPass overlay;
        bool prepared = false;
    };

    SharedSamplers samplers{};
    GpuCullPass cull;
    ShadowPass shadow;
    SceneDepthRangePass sceneDepthRange;
    CascadePreparePass cascadePrepare;
    DepthPrepassPass depthPrepass;
    GBufferPass gbuffer;
    HzbPass hzb;
    DeferredLightingPass lighting;
    SkyboxPass skybox;
    TransparentForwardPass transparentForward;
    OitAccumulationPass oitAccum;
    OitCompositePass oitComposite;
    OitSupport oitSupport{};
    ShaderLabPass shaderLab;
    GtaoPass gtao;
    BloomPass bloom;
    TaaPass taa;
    SharpenPass sharpen;
    TemporalHistoryExportPass temporalHistoryExport;
    std::array<std::unique_ptr<FormatOutputs>, rhi::kFormatCount> outputs{};
    bool coreReady = false;
    bool indirect = false;
    std::uint32_t maxIndirect = 0u;

    [[nodiscard]] std::expected<void, core::Error> prepareCore(PassPrepareContext& context);
    void releaseCore(rhi::BindingSystem& binding) noexcept;
};

void RenderPipeline::Impl::releaseCore(rhi::BindingSystem& binding) noexcept {
    temporalHistoryExport.release();
    sharpen.release();
    taa.release();
    oitComposite.release();
    oitAccum.release(binding);
    oitSupport = {};
    bloom.release();
    gtao.release();
    shaderLab.release();
    transparentForward.release(binding);
    skybox.release(binding);
    lighting.release(binding);
    hzb.release();
    gbuffer.release(binding);
    depthPrepass.release(binding);
    cascadePrepare.release(binding);
    sceneDepthRange.release(binding);
    shadow.release(binding);
    cull.release();
    samplers.release(binding);
    coreReady = false;
    indirect = false;
    maxIndirect = 0u;
}

std::expected<void, core::Error> RenderPipeline::Impl::prepareCore(PassPrepareContext& context) {
    if (coreReady) {
        return {};
    }

    if (auto ok = samplers.prepare(context); !ok) {
        return std::unexpected(std::move(ok.error()));
    }

    // releaseCore tolerates unprepared passes. Use one teardown order on failure and shutdown.
    struct PreparationGuard {
        Impl& pipeline;
        rhi::BindingSystem& bindings;
        ~PreparationGuard() {
            if (!pipeline.coreReady) {
                pipeline.releaseCore(bindings);
            }
        }
    } rollback{*this, context.binding()};

    PassPrepareContext sharedCtx = context.withSharedSamplers(samplers.slots());
    const auto preparePass = [&](std::string_view name,
                                 auto& pass) -> std::expected<void, core::Error> {
        if (auto injected = maybeFailPrepareStepForTesting(name); !injected) {
            return injected;
        }
        return pass.prepare(sharedCtx);
    };
    if (auto ok = preparePass("Cull", cull); !ok) {
        return ok;
    }
    if (auto ok = preparePass("Shadow", shadow); !ok) {
        return ok;
    }
    if (auto ok = preparePass("SceneDepthRange", sceneDepthRange); !ok) {
        return ok;
    }
    if (auto ok = preparePass("CascadePrepare", cascadePrepare); !ok) {
        return ok;
    }
    if (auto ok = preparePass("DepthPrepass", depthPrepass); !ok) {
        return ok;
    }
    if (auto ok = preparePass("GBuffer", gbuffer); !ok) {
        return ok;
    }
    if (auto ok = preparePass("Hzb", hzb); !ok) {
        return ok;
    }
    if (auto ok = preparePass("Lighting", lighting); !ok) {
        return ok;
    }
    if (auto ok = preparePass("Skybox", skybox); !ok) {
        return ok;
    }
    if (auto ok = preparePass("TransparentForward", transparentForward); !ok) {
        return ok;
    }
    if (auto ok = preparePass("ShaderLab", shaderLab); !ok) {
        return ok;
    }
    if (auto ok = maybeFailPrepareStepForTesting("Gtao"); !ok) {
        return ok;
    }
    if (auto ok = gtao.prepare(sharedCtx, gbuffer.motionVectorSupport()); !ok) {
        return ok;
    }
    if (auto ok = preparePass("Bloom", bloom); !ok) {
        return ok;
    }
    if (auto ok = preparePass("TemporalHistoryExport", temporalHistoryExport); !ok) {
        return ok;
    }
    if (auto ok = maybeFailPrepareStepForTesting("Taa"); !ok) {
        return ok;
    }
    if (auto ok = taa.prepare(sharedCtx, gbuffer.motionVectorSupport()); !ok) {
        return ok;
    }
    if (auto ok = preparePass("Sharpen", sharpen); !ok) {
        return ok;
    }

    oitSupport = evaluateOitSupport(context.caps());
#ifdef AR_ENABLE_TEST_HOOKS
    if (const char* forced =
            gForceNextOitUnsupportedReason.exchange(nullptr, std::memory_order_acq_rel);
        forced != nullptr) {
        oitSupport = OitSupport{false, forced};
    }
#endif
    if (oitSupport.supported) {
        auto accumOk = preparePass("OitAccum", oitAccum);
        if (!accumOk) {
            oitAccum.release(context.binding());
            oitSupport = OitSupport{false, accumOk.error().message};
        } else {
            auto compOk = preparePass("OitComposite", oitComposite);
            if (!compOk) {
                oitComposite.release();
                oitAccum.release(context.binding());
                oitSupport = OitSupport{false, compOk.error().message};
            }
        }
    }

    indirect = context.caps().supportsMultiDrawIndirect &&
               context.caps().supportsMultiDrawIndirectCount &&
               context.caps().supportsDrawIndirectFirstInstance;
    maxIndirect = context.caps().maxDrawIndirectCount;
    coreReady = true;
    return {};
}

RenderPipeline::RenderPipeline() : m_impl(std::make_unique<Impl>()) {}
RenderPipeline::~RenderPipeline() = default;
static_assert(!std::is_move_constructible_v<RenderPipeline>);
static_assert(!std::is_move_assignable_v<RenderPipeline>);

bool RenderPipeline::supportsIndirect() const noexcept {
    return m_impl->indirect;
}

std::uint32_t RenderPipeline::maxDrawIndirectCount() const noexcept {
    return m_impl->maxIndirect;
}

const OitSupport& RenderPipeline::oitSupport() const noexcept {
    return m_impl->oitSupport;
}

const GtaoDepthComputeSupport& RenderPipeline::gtaoDepthComputeSupport() const noexcept {
    return m_impl->gtao.depthComputeSupport();
}

const GtaoComputeSupport& RenderPipeline::gtaoComputeSupport() const noexcept {
    return m_impl->gtao.aoComputeSupport();
}

const GtaoComputeSupport& RenderPipeline::gtaoTemporalSupport() const noexcept {
    return m_impl->gtao.temporalSupport();
}

const MotionVectorSupport& RenderPipeline::motionVectorSupport() const noexcept {
    return m_impl->gbuffer.motionVectorSupport();
}

const TaaSupport& RenderPipeline::taaSupport() const noexcept {
    return m_impl->taa.support();
}

const SharpenSupport& RenderPipeline::sharpenSupport() const noexcept {
    return m_impl->sharpen.support();
}

const HzbSupport& RenderPipeline::hzbSupport() const noexcept {
    return m_impl->hzb.support();
}

std::expected<void, core::Error>
RenderPipeline::prepare(PassPrepareContext& context, rhi::Format outputFormat) {
    const auto index = static_cast<std::size_t>(outputFormat);
    if (outputFormat == rhi::Format::Undefined || index >= m_impl->outputs.size()) {
        return invalidArg("RenderPipeline invalid output format");
    }
    if (auto coreReady = m_impl->prepareCore(context); !coreReady) {
        return std::unexpected(std::move(coreReady.error()));
    }
    if (m_impl->outputs[index] && m_impl->outputs[index]->prepared) {
        return {};
    }

    PassPrepareContext sharedCtx = context.withSharedSamplers(m_impl->samplers.slots());
    auto out = std::make_unique<Impl::FormatOutputs>();

    if (auto injected = maybeFailPrepareStepForTesting("Display"); !injected) {
        return std::unexpected(std::move(injected.error()));
    }
    if (auto display = out->display.prepare(sharedCtx, outputFormat); !display) {
        out->display.release(context.binding());
        return std::unexpected(std::move(display.error()));
    }

    if (auto injected = maybeFailPrepareStepForTesting("Fxaa"); !injected) {
        out->display.release(context.binding());
        return std::unexpected(std::move(injected.error()));
    }
    if (auto fxaa = out->fxaa.prepare(sharedCtx, outputFormat); !fxaa) {
        out->fxaa.release(context.binding());
        out->display.release(context.binding());
        return std::unexpected(std::move(fxaa.error()));
    }

    if (auto injected = maybeFailPrepareStepForTesting("Overlay"); !injected) {
        out->fxaa.release(context.binding());
        out->display.release(context.binding());
        return std::unexpected(std::move(injected.error()));
    }
    if (auto overlay = out->overlay.prepare(sharedCtx, outputFormat); !overlay) {
        out->overlay.release(context.binding());
        out->fxaa.release(context.binding());
        out->display.release(context.binding());
        return std::unexpected(std::move(overlay.error()));
    }

    out->prepared = true;
    m_impl->outputs[index] = std::move(out);
    return {};
}

bool RenderPipeline::isOutputPrepared(rhi::Format format) const noexcept {
    const auto index = static_cast<std::size_t>(format);
    return m_impl->coreReady && format != rhi::Format::Undefined &&
           index < m_impl->outputs.size() && m_impl->outputs[index] &&
           m_impl->outputs[index]->prepared;
}

void RenderPipeline::release(rhi::BindingSystem& binding) noexcept {
    for (auto& out : m_impl->outputs) {
        if (out) {
            out->overlay.release(binding);
            out->fxaa.release(binding);
            out->display.release(binding);
            out.reset();
        }
    }
    m_impl->releaseCore(binding);
}

// One stack-local build per view. The pipeline owns prepared passes, the graph owns
// recorded work, and no callback borrows this builder after addToGraph returns.
struct RenderPipeline::Impl::ViewBuilder {
    Impl& passes;
    RenderGraph& graph;
    const ViewDesc& view;
    const RenderPipelineInputs& inputs;
    FrameBlackboard bb{};
    RenderPipelineOutputs result{};
    ResolvedDebugView resolvedDebug{};
    bool gtaoDebugVis = false;
    bool gtaoEncodedDebugVis = false;
    bool motionDebugVis = false;
    bool taaActive = false;
    bool taaDebugVis = false;
    bool sharpenDebugVis = false;
    bool hzbDebugVis = false;
    bool sdsmDebugVis = false;

    using Status = std::expected<void, core::Error>;

    Status cullIfEnabled(
        SceneGeometryInputs& batch,
        RgBuffer camera,
        const char* message,
        std::string_view labelPrefix = {}) {
        if (!view.config.enableGpuCull || !passes.indirect) {
            return {};
        }
        batch.capacity = (std::min)(batch.capacity, batch.instanceCount);
        if (batch.capacity > passes.maxIndirect) {
            return std::unexpected(
                core::Error{
                    core::ErrorCategory::InvalidArguments, core::ErrorStage::Capability, message});
        }
        batch.indirectDrawCount.reset();
        auto culled = passes.cull.addToGraph(
            graph, {batch.instances, camera, batch.instanceCount, batch.capacity, labelPrefix});
        if (!culled) {
            return std::unexpected(culled.error());
        }
        batch.indirect = *culled;
        return {};
    }

    Status addGeometry() {
        bb.samplers = passes.samplers.slots();
        bb.cameraFrameBuffer = inputs.geometry.frame;
        bb.directionalLightBuffer = inputs.light;
        bb.localLightsBuffer = inputs.localLights;
        bb.localLightCount = inputs.localLightCount;
        auto geometry = inputs.geometry;
        const RgBuffer cullCamera = inputs.cullFrame.valid() ? inputs.cullFrame : geometry.frame;
        const OcclusionCullingMode occMode = view.config.hzb.cullingMode;
        result.usedOcclusionMode = occMode;

        const bool useGpuIndirect = view.config.enableGpuCull && passes.indirect;
        if (occMode != OcclusionCullingMode::FrustumOnly && useGpuIndirect &&
            geometry.instanceCount > 0u) {
            if (geometry.instanceCount > passes.maxIndirect) {
                return std::unexpected(
                    core::Error{
                        core::ErrorCategory::InvalidArguments,
                        core::ErrorStage::Capability,
                        "RenderPipeline occlusion culling instanceCount exceeds device "
                        "maxDrawIndirectCount"});
            }
            if (geometry.capacity < geometry.instanceCount) {
                return std::unexpected(
                    core::Error{
                        core::ErrorCategory::InvalidArguments,
                        core::ErrorStage::Validation,
                        "RenderPipeline occlusion culling requires indirect capacity >= "
                        "instanceCount to prevent ghost prepass depth"});
            }
        }

        // Shadow cascades / single shadow always cull independently from main camera occlusion.
        // Fixed CSM & Single Shadow execute here (exact pre-T145 order, zero extra
        // passes/barriers). AdaptiveRange CSM (T145) executes AFTER final GBufferPass depth is
        // produced below.
        const DirectionalShadowMode shadowMode = view.config.effectiveShadowMode();
        const bool adaptiveCsm =
            (shadowMode == DirectionalShadowMode::Csm) && view.config.shadow.usesAdaptiveRange();
        if (shadowMode == DirectionalShadowMode::Csm && !adaptiveCsm) {
            const auto& csm = *inputs.shadowCascades;
            const std::uint32_t count = csm.cascadeCount;
            constexpr std::array<std::string_view, kMaxShadowCascades> kCullLabels{
                "CullCascade0", "CullCascade1", "CullCascade2", "CullCascade3"};
            constexpr std::array<std::string_view, kMaxShadowCascades> kMaskCullLabels{
                "CullMaskCascade0", "CullMaskCascade1", "CullMaskCascade2", "CullMaskCascade3"};

            std::array<SceneGeometryInputs, kMaxShadowCascades> cascadeCasters{};
            std::array<std::optional<SceneGeometryInputs>, kMaxShadowCascades> cascadeMaskCasters{};
            for (std::uint32_t c = 0u; c < count; ++c) {
                cascadeCasters[c] = inputs.shadowCascadeCasters[c].has_value()
                                        ? *inputs.shadowCascadeCasters[c]
                                        : *inputs.shadowCasters;
                if (auto ok = cullIfEnabled(
                        cascadeCasters[c],
                        inputs.shadowCascadeFrames[c],
                        "RenderPipeline cascade shadow GPU-cull capacity exceeds device "
                        "maxDrawIndirectCount",
                        kCullLabels[c]);
                    !ok) {
                    return ok;
                }
                result.shadowCascadeVisible[c] = cascadeCasters[c].indirect;

                const std::optional<SceneGeometryInputs>& srcMask =
                    inputs.shadowCascadeMaskCasters[c].has_value()
                        ? inputs.shadowCascadeMaskCasters[c]
                        : inputs.shadowMaskCasters;
                if (srcMask.has_value() && srcMask->instanceCount != 0u) {
                    cascadeMaskCasters[c] = *srcMask;
                    if (auto ok = cullIfEnabled(
                            *cascadeMaskCasters[c],
                            inputs.shadowCascadeFrames[c],
                            "RenderPipeline mask cascade shadow GPU-cull capacity exceeds device "
                            "maxDrawIndirectCount",
                            kMaskCullLabels[c]);
                        !ok) {
                        return ok;
                    }
                    result.shadowCascadeMaskVisible[c] = cascadeMaskCasters[c]->indirect;
                }
            }

            auto depthArray = passes.shadow.addCascadesToGraph(
                graph,
                csm,
                std::span<const SceneGeometryInputs>{cascadeCasters.data(), count},
                std::span<const std::optional<SceneGeometryInputs>>{
                    cascadeMaskCasters.data(), count});
            if (!depthArray) {
                return std::unexpected(depthArray.error());
            }
            result.shadow = *depthArray;
            result.ranCsm = true;
            result.shadowCascadeCount = count;
            bb.shadow.directionalDepth = *depthArray;
            bb.shadow.cascadeBuffer = inputs.shadowCascadeBuffer;
            bb.shadow.isCsm = true;
            bb.shadow.cascadeCount = count;
            bb.shadow.visualizeCascades = view.config.shadow.visualizeCascades;
        } else if (shadowMode == DirectionalShadowMode::Single) {
            auto casters = *inputs.shadowCasters;
            if (auto ok = cullIfEnabled(
                    casters,
                    inputs.shadowFrame,
                    "RenderPipeline shadow GPU-cull capacity exceeds device maxDrawIndirectCount");
                !ok) {
                return ok;
            }
            result.shadowVisible = casters.indirect;
            std::optional<SceneGeometryInputs> maskCasters;
            if (inputs.shadowMaskCasters && inputs.shadowMaskCasters->instanceCount != 0u) {
                maskCasters = *inputs.shadowMaskCasters;
                if (auto ok = cullIfEnabled(
                        *maskCasters,
                        inputs.shadowFrame,
                        "RenderPipeline mask shadow GPU-cull capacity exceeds device "
                        "maxDrawIndirectCount");
                    !ok) {
                    return ok;
                }
                result.shadowMaskVisible = maskCasters->indirect;
            }
            auto depth = passes.shadow.addToGraph(graph, casters, inputs.shadowView, maskCasters);
            if (!depth) {
                return std::unexpected(depth.error());
            }
            result.shadow = *depth;
            result.ranCsm = false;
            result.shadowCascadeCount = 1u;
            bb.shadow.directionalDepth = *depth;
            bb.shadow.isCsm = false;
            bb.shadow.cascadeCount = 1u;
            bb.shadow.visualizeCascades = false;
        }

        // Main-view visibility & geometry modes (A: FrustumOnly, B: DepthPrepass,
        // C: HzbCurrentFrame, D: HzbTwoPass).
        const bool buildClosest = view.config.hzb.needsClosestPyramid();
        const bool emitPerInstanceDiag = view.config.hzb.needsPerInstanceDiag();
        std::optional<RgTexture> prepassDepth{};

        if (occMode == OcclusionCullingMode::HzbTwoPass && useGpuIndirect) {
            // Mode D (T142): Stage 1 Classify -> Main DepthPrepass -> Current HZB ->
            // Stage 3 Post Retest -> Single Final GBuffer (Load Depth).
            geometry.capacity = (std::min)(geometry.capacity, geometry.instanceCount);
            geometry.indirectDrawCount.reset();
            auto classified = passes.hzb.addTwoPassClassifyToGraph(
                graph,
                HzbTwoPassClassifyGraphInput{
                    .instances = geometry.instances,
                    .cullFrame = cullCamera,
                    .prevSlotMap = inputs.occlusionPrevSlotMap,
                    .prevVisibility = inputs.occlusionPrevVisibility,
                    .curVisibility = inputs.occlusionCurVisibility,
                    .instanceCount = geometry.instanceCount,
                    .capacity = geometry.capacity,
                    .prevVisibilityCount = inputs.occlusionPrevVisibilityCount,
                    .hasValidHistory = inputs.occlusionHasValidHistory,
                    .emitDiagnostics = emitPerInstanceDiag,
                });
            if (!classified) {
                return std::unexpected(std::move(classified.error()));
            }
            SceneGeometryInputs mainBatch = geometry;
            mainBatch.indirect = classified->mainList;

            auto preDepth =
                passes.depthPrepass.addToGraph(graph, mainBatch, view.renderExtent, "DepthPrepass");
            if (!preDepth) {
                return std::unexpected(std::move(preDepth.error()));
            }
            prepassDepth = *preDepth;
            result.ranDepthPrepass = true;

            auto hzbOut = passes.hzb.addPyramidToGraph(graph, *prepassDepth, buildClosest);
            if (!hzbOut) {
                return std::unexpected(std::move(hzbOut.error()));
            }
            bb.visibility.hzbFurthest = hzbOut->furthest;
            bb.visibility.hzbClosest = hzbOut->closest;
            result.hzbFurthest = hzbOut->furthest;
            result.hzbClosest = hzbOut->closest;
            result.ranHzbPass = true;
            result.additionalHzbMemoryBytes +=
                estimateHzbPyramidBytes(view.renderExtent, buildClosest) +
                inputs.occlusionHistoryVramBytes;

            auto retested = passes.hzb.addTwoPassRetestToGraph(
                graph,
                HzbTwoPassRetestGraphInput{
                    .instances = geometry.instances,
                    .rasterFrame = bb.cameraFrameBuffer,
                    .furthestHzb = hzbOut->furthest,
                    .mainList = classified->mainList,
                    .curVisibility = classified->curVisibility,
                    .stats = classified->stats,
                    .diagResults = classified->diagResults,
                    .instanceCount = geometry.instanceCount,
                    .capacity = geometry.capacity,
                    .rectGuardPixels = view.config.hzb.rectGuardPixels,
                    .depthBias = view.config.hzb.depthBias,
                    .flippedYViewport = true,
                });
            if (!retested) {
                return std::unexpected(std::move(retested.error()));
            }
            geometry.indirect = retested->finalList;
            result.visible = geometry.indirect;
            result.gpuCulled = true;
            result.ranHzbCullPass = true;
            result.ranTwoPassRetest = true;
            result.hzbCullStats = retested->stats;
            result.occlusionVisibilityOut = retested->curVisibility;
            result.hzbOcclusionDiag = retested->diagResults;
            bb.visibility.occlusionStats = retested->stats;
            bb.visibility.occlusionDiag = retested->diagResults;
        } else if (occMode == OcclusionCullingMode::HzbCurrentFrame && useGpuIndirect) {
            // Mode C (T141): Frustum Cull -> DepthPrepass -> Current HZB -> GPU Occlusion Cull ->
            // GBuffer (Load Depth).
            if (auto ok = cullIfEnabled(
                    geometry,
                    cullCamera,
                    "RenderPipeline GPU-cull capacity exceeds device maxDrawIndirectCount");
                !ok) {
                return ok;
            }
            auto preDepth =
                passes.depthPrepass.addToGraph(graph, geometry, view.renderExtent, "DepthPrepass");
            if (!preDepth) {
                return std::unexpected(std::move(preDepth.error()));
            }
            prepassDepth = *preDepth;
            result.ranDepthPrepass = true;

            auto hzbOut = passes.hzb.addPyramidToGraph(graph, *prepassDepth, buildClosest);
            if (!hzbOut) {
                return std::unexpected(std::move(hzbOut.error()));
            }
            bb.visibility.hzbFurthest = hzbOut->furthest;
            bb.visibility.hzbClosest = hzbOut->closest;
            result.hzbFurthest = hzbOut->furthest;
            result.hzbClosest = hzbOut->closest;
            result.ranHzbPass = true;
            result.additionalHzbMemoryBytes +=
                estimateHzbPyramidBytes(view.renderExtent, buildClosest);

            auto occCulled = passes.hzb.addCullToGraph(
                graph,
                HzbCullGraphInput{
                    .instances = geometry.instances,
                    .cullFrame = cullCamera,
                    .rasterFrame = bb.cameraFrameBuffer,
                    .furthestHzb = hzbOut->furthest,
                    .instanceCount = geometry.instanceCount,
                    .capacity = geometry.capacity,
                    .rectGuardPixels = view.config.hzb.rectGuardPixels,
                    .depthBias = view.config.hzb.depthBias,
                    .flippedYViewport = true,
                    .emitDiagnostics = emitPerInstanceDiag,
                });
            if (!occCulled) {
                return std::unexpected(std::move(occCulled.error()));
            }
            geometry.indirect = occCulled->drawList;
            result.visible = geometry.indirect;
            result.gpuCulled = true;
            result.ranHzbCullPass = true;
            result.hzbCullStats = occCulled->stats;
            result.hzbOcclusionDiag = occCulled->diagResults;
            bb.visibility.occlusionStats = occCulled->stats;
            bb.visibility.occlusionDiag = occCulled->diagResults;
        } else {
            // Mode A (FrustumOnly) or Mode B (DepthPrepass): standard frustum cull first.
            if (auto ok = cullIfEnabled(
                    geometry,
                    cullCamera,
                    "RenderPipeline GPU-cull capacity exceeds device maxDrawIndirectCount");
                !ok) {
                return ok;
            }
            result.visible = geometry.indirect;
            result.gpuCulled = useGpuIndirect;

            if (occMode == OcclusionCullingMode::DepthPrepass) {
                auto preDepth = passes.depthPrepass.addToGraph(
                    graph, geometry, view.renderExtent, "DepthPrepass");
                if (!preDepth) {
                    return std::unexpected(std::move(preDepth.error()));
                }
                prepassDepth = *preDepth;
                result.ranDepthPrepass = true;
            }
        }

        // Opaque + Alpha-Mask G-Buffer geometry pass (Loads Prepass Depth when active; never double
        // clears).
        auto gbufferOutputs =
            passes.gbuffer.addToGraph(graph, geometry, view.renderExtent, prepassDepth);
        if (!gbufferOutputs) {
            return std::unexpected(gbufferOutputs.error());
        }
        result.gbuffer = *gbufferOutputs;
        result.wroteMotionVectors = gbufferOutputs->motion.valid();
        bb.gbuffer = *gbufferOutputs;

        // T139–T140 diagnostic HZB pyramid & query when not already built in Mode C/D.
        if (!result.ranHzbPass && view.config.hzb.needsHzbPyramid()) {
            auto hzbOut = passes.hzb.addPyramidToGraph(graph, bb.gbuffer.depth, buildClosest);
            if (!hzbOut) {
                return std::unexpected(std::move(hzbOut.error()));
            }
            bb.visibility.hzbFurthest = hzbOut->furthest;
            bb.visibility.hzbClosest = hzbOut->closest;
            result.hzbFurthest = hzbOut->furthest;
            result.hzbClosest = hzbOut->closest;
            result.ranHzbPass = true;
            result.additionalHzbMemoryBytes +=
                estimateHzbPyramidBytes(view.renderExtent, buildClosest);
        }

        if (view.config.hzb.mode == HzbDiagnosticMode::PyramidAndQuery &&
            !result.hzbOcclusionSummary.valid() && result.hzbFurthest.valid() &&
            geometry.instanceCount > 0u) {
            auto queryOut = passes.hzb.addQueryToGraph(
                graph,
                HzbQueryGraphInput{
                    .instances = geometry.instances,
                    .frame = bb.cameraFrameBuffer,
                    .furthestHzb = result.hzbFurthest,
                    .instanceCount = geometry.instanceCount,
                    .rectGuardPixels = view.config.hzb.rectGuardPixels,
                    .depthBias = view.config.hzb.depthBias,
                    .flippedYViewport = true,
                });
            if (!queryOut) {
                return std::unexpected(std::move(queryOut.error()));
            }
            bb.visibility.occlusionDiag = queryOut->results;
            bb.visibility.occlusionSummary = queryOut->summary;
            result.hzbOcclusionDiag = queryOut->results;
            result.hzbOcclusionSummary = queryOut->summary;
            result.ranHzbQueryPass = true;
        } else if (
            emitPerInstanceDiag && !result.hzbOcclusionDiag.valid() && result.hzbFurthest.valid() &&
            geometry.instanceCount > 0u) {
            auto queryOut = passes.hzb.addQueryToGraph(
                graph,
                HzbQueryGraphInput{
                    .instances = geometry.instances,
                    .frame = bb.cameraFrameBuffer,
                    .furthestHzb = result.hzbFurthest,
                    .instanceCount = geometry.instanceCount,
                    .rectGuardPixels = view.config.hzb.rectGuardPixels,
                    .depthBias = view.config.hzb.depthBias,
                    .flippedYViewport = true,
                });
            if (!queryOut) {
                return std::unexpected(std::move(queryOut.error()));
            }
            bb.visibility.occlusionDiag = queryOut->results;
            bb.visibility.occlusionSummary = queryOut->summary;
            result.hzbOcclusionDiag = queryOut->results;
            result.hzbOcclusionSummary = queryOut->summary;
            result.ranHzbQueryPass = true;
        }

        // T143 optional HZB diagnostic visualization texture for DisplayPass (only when
        // DebugViewResolver actually selects an HZB view).
        if (resolvedDebug.usesHzbDebugVis && result.hzbFurthest.valid()) {
            const RgTexture srcHzb =
                (view.config.hzb.debugView == HzbDebugView::ClosestMip && result.hzbClosest.valid())
                    ? result.hzbClosest
                    : result.hzbFurthest;
            auto visTex = passes.hzb.addDebugVisToGraph(
                graph,
                HzbDebugVisGraphInput{
                    .hzbSource = srcHzb,
                    .diagResults = result.hzbOcclusionDiag,
                    .outputExtent = view.renderExtent,
                    .debugView = view.config.hzb.debugView,
                    .mipLevel = view.config.hzb.debugMipLevel,
                    .instanceCount = geometry.instanceCount,
                    .inspectedInstanceIndex = view.config.hzb.inspectedInstanceIndex,
                });
            if (!visTex) {
                return std::unexpected(std::move(visTex.error()));
            }
            bb.visibility.hzbDebugVis = *visTex;
            result.hzbDebugVis = *visTex;
            hzbDebugVis = true;
        }

        // T145.3 AdaptiveRange CSM: consumes final GBuffer Reverse-Z depth (never intermediate
        // Mode D prepass depth), builds GPU ShadowCascadeGpu + 4x FrameGpu, culls per cascade,
        // and renders the 4-layer shadow array before DeferredLighting / Transparent / OIT.
        if (adaptiveCsm) {
            auto depthRangeBuf = passes.sceneDepthRange.addToGraph(graph, bb.gbuffer.depth);
            if (!depthRangeBuf) {
                return std::unexpected(std::move(depthRangeBuf.error()));
            }
            auto prepOut = passes.cascadePrepare.addToGraph(
                graph,
                CascadePrepareGraphInput{
                    .params = inputs.sdsmPrepareParams,
                    .depthRange = *depthRangeBuf,
                    .prevHistory = inputs.sdsmPrevHistory,
                    .nextHistory = inputs.sdsmNextHistory,
                });
            if (!prepOut) {
                return std::unexpected(std::move(prepOut.error()));
            }

            const std::uint32_t count = view.config.shadow.cascadeCount;
            const std::uint32_t resolution = view.config.shadow.resolution;
            constexpr std::array<std::string_view, kMaxShadowCascades> kCullLabels{
                "CullCascade0", "CullCascade1", "CullCascade2", "CullCascade3"};
            constexpr std::array<std::string_view, kMaxShadowCascades> kMaskCullLabels{
                "CullMaskCascade0", "CullMaskCascade1", "CullMaskCascade2", "CullMaskCascade3"};

            std::array<SceneGeometryInputs, kMaxShadowCascades> cascadeCasters{};
            std::array<std::optional<SceneGeometryInputs>, kMaxShadowCascades> cascadeMaskCasters{};
            for (std::uint32_t c = 0u; c < count; ++c) {
                cascadeCasters[c] = inputs.shadowCascadeCasters[c].has_value()
                                        ? *inputs.shadowCascadeCasters[c]
                                        : *inputs.shadowCasters;
                if (auto ok = cullIfEnabled(
                        cascadeCasters[c],
                        prepOut->cascadeFrames[c],
                        "RenderPipeline adaptive cascade shadow GPU-cull capacity exceeds device "
                        "maxDrawIndirectCount",
                        kCullLabels[c]);
                    !ok) {
                    return ok;
                }
                result.shadowCascadeVisible[c] = cascadeCasters[c].indirect;

                const std::optional<SceneGeometryInputs>& srcMask =
                    inputs.shadowCascadeMaskCasters[c].has_value()
                        ? inputs.shadowCascadeMaskCasters[c]
                        : inputs.shadowMaskCasters;
                if (srcMask.has_value() && srcMask->instanceCount != 0u) {
                    cascadeMaskCasters[c] = *srcMask;
                    if (auto ok = cullIfEnabled(
                            *cascadeMaskCasters[c],
                            prepOut->cascadeFrames[c],
                            "RenderPipeline adaptive mask cascade shadow GPU-cull capacity exceeds "
                            "device maxDrawIndirectCount",
                            kMaskCullLabels[c]);
                        !ok) {
                        return ok;
                    }
                    result.shadowCascadeMaskVisible[c] = cascadeMaskCasters[c]->indirect;
                }
            }

            auto depthArray = passes.shadow.addGpuCascadesToGraph(
                graph,
                prepOut->shadowCascade,
                count,
                resolution,
                std::span<const SceneGeometryInputs>{cascadeCasters.data(), count},
                std::span<const std::optional<SceneGeometryInputs>>{
                    cascadeMaskCasters.data(), count});
            if (!depthArray) {
                return std::unexpected(std::move(depthArray.error()));
            }
            result.shadow = *depthArray;
            result.ranCsm = true;
            result.ranSdsm = true;
            result.shadowCascadeCount = count;
            result.sdsmDepthRange = *depthRangeBuf;
            result.sdsmStats = prepOut->stats;
            result.sdsmCascadeBuffer = prepOut->shadowCascade;
            result.additionalSdsmMemoryBytes =
                sizeof(gpu::SceneDepthRangeGpu) + sizeof(gpu::CascadePrepareParamsGpu) +
                sizeof(gpu::ShadowCascadeGpu) + kMaxShadowCascades * sizeof(gpu::FrameGpu) +
                sizeof(gpu::SdsmReadbackStatsGpu) + inputs.sdsmHistoryVramBytes;

            bb.shadow.directionalDepth = *depthArray;
            bb.shadow.cascadeBuffer = prepOut->shadowCascade;
            bb.shadow.sdsmDepthRange = *depthRangeBuf;
            bb.shadow.sdsmStats = prepOut->stats;
            bb.shadow.isCsm = true;
            bb.shadow.isAdaptiveRange = true;
            bb.shadow.cascadeCount = count;
            bb.shadow.visualizeCascades = view.config.shadow.visualizeCascades;

            // T145.5 optional SDSM diagnostic visualization texture (pruned when unselected).
            if (resolvedDebug.usesSdsmDebugVis && inputs.shadowCascadeBuffer.valid()) {
                auto sdsmVis = passes.cascadePrepare.addDebugVisToGraph(
                    graph,
                    SdsmDebugVisGraphInput{
                        .finalDepth = bb.gbuffer.depth,
                        .cameraFrame = bb.cameraFrameBuffer,
                        .activeCascade = prepOut->shadowCascade,
                        .fixedCascade = inputs.shadowCascadeBuffer,
                        .stats = prepOut->stats,
                        .outputExtent = view.renderExtent,
                        .debugMode = static_cast<std::uint32_t>(view.config.shadow.debugView),
                    });
                if (!sdsmVis) {
                    return std::unexpected(std::move(sdsmVis.error()));
                }
                bb.shadow.sdsmDebugVis = *sdsmVis;
                result.sdsmDebugVis = *sdsmVis;
                sdsmDebugVis = true;
            }
        }
        if (inputs.historyReadHdr.has_value()) {
            bb.history.prevHdrColor = *inputs.historyReadHdr;
        }
        if (inputs.historyReadDepth.has_value()) {
            bb.history.prevSceneDepth = *inputs.historyReadDepth;
        }
        if (inputs.historyReadAo.has_value()) {
            bb.history.prevAo = *inputs.historyReadAo;
        }
        motionDebugVis = resolvedDebug.usesMotionVectors;

        return {};
    }

    Status addLighting() {
        const bool runGtao =
            view.config.debugView == DebugViewMode::Final && view.config.postProcess.gtao.active();
        if (runGtao) {
            GtaoInput gtaoIn{};
            gtaoIn.surface = SurfaceInput::fromHandles(
                bb.gbuffer.depth, bb.gbuffer.normal, bb.cameraFrameBuffer);
            gtaoIn.settings = view.config.postProcess.gtao;
            gtaoIn.bindingEpoch = bb.samplers.bindingEpoch;
            gtaoIn.temporalPhase = inputs.aoTemporalPhase;
            if (gtaoIn.settings.usesTemporalAccumulation()) {
                GtaoTemporalInput tempIn{};
                tempIn.motion = bb.gbuffer.motion;
                tempIn.temporalView = inputs.geometry.temporalView;
                tempIn.samplers = bb.samplers;
                tempIn.prevAoHistory = inputs.historyReadAo;
                tempIn.prevDepthHistory = inputs.historyReadDepth;
                tempIn.writeAoHistory = inputs.historyWriteAo;
                // Single-writer invariant on shared NextHistoryDepth: write here ONLY when TAA is
                // inactive; when TAA is active, TaaPass writes NextHistoryDepth cleanly.
                if (!taaActive && inputs.historyWriteDepth.has_value() &&
                    inputs.historyWriteDepth->valid()) {
                    tempIn.writeDepthHistory = inputs.historyWriteDepth;
                }
                tempIn.aoHistoryAge = inputs.aoHistoryAge;
                gtaoIn.temporal = std::move(tempIn);
            }
            auto aoOut = passes.gtao.addToGraphDetailed(graph, gtaoIn);
            if (!aoOut) {
                return std::unexpected(std::move(aoOut.error()));
            }
            bb.post.screenSpaceAo = aoOut->ao;
            bb.post.gtaoDebugVis = aoOut->debugVis;
            result.ranGtaoTemporalPass = aoOut->ranTemporal;
            if (aoOut->wroteAoHistory && inputs.historyWriteAo.has_value()) {
                result.historyAo = *inputs.historyWriteAo;
                result.wroteHistoryImages = true;
            }
            if (aoOut->wroteRefDepth) {
                result.historyDepth = aoOut->refDepth;
                result.wroteHistoryImages = true;
            }
        }
        const GtaoDebugView gtaoDebug =
            runGtao ? view.config.postProcess.gtao.resolvedDebugView() : GtaoDebugView::None;
        gtaoEncodedDebugVis = runGtao && bb.post.gtaoDebugVis.valid();
        gtaoDebugVis =
            runGtao && !gtaoEncodedDebugVis &&
            (gtaoDebug == GtaoDebugView::RawAo || gtaoDebug == GtaoDebugView::SpatialAo ||
             gtaoDebug == GtaoDebugView::TemporalAo);

        // Deferred PBR + IBL + shadow lighting -> bb.post.hdrSceneColor.
        auto hdr = passes.lighting.addToGraph(
            graph,
            bb,
            view.renderExtent,
            view.config.enableIbl ? inputs.environment : std::nullopt,
            view.config.enableShadows ? inputs.shadowView.depthBias : 0.0005F,
            view.config.enableShadows ? inputs.shadowView.pcfRadiusTexels : 1.0F,
            gtaoDebugVis);
        if (!hdr) {
            return std::unexpected(hdr.error());
        }
        result.hdr = bb.post.hdrSceneColor;

        // Background skybox composited behind opaque geometry.
        if (view.config.enableSkybox && !gtaoDebugVis) {
            auto sky = passes.skybox.addToGraph(
                graph, bb, *inputs.skybox, inputs.environmentIntensity, inputs.environmentRotation);
            if (!sky) {
                return std::unexpected(sky.error());
            }
            result.hdr = bb.post.hdrSceneColor;
        }

        return {};
    }

    Status addTransparency() {
        result.usedTransparencyMode = view.config.transparencyMode;
        result.transparentInstanceCount =
            inputs.transparentGeometry ? inputs.transparentGeometry->instanceCount : 0u;
        result.transparentDrawCount = static_cast<std::uint32_t>(inputs.transparentDraws.size());
        if (!gtaoDebugVis && inputs.transparentGeometry.has_value() &&
            !inputs.transparentDraws.empty()) {
            if (view.config.transparencyMode == TransparencyMode::WeightedBlendedOIT) {
                auto accum = passes.oitAccum.addToGraph(
                    graph,
                    bb,
                    *inputs.transparentGeometry,
                    inputs.transparentDraws,
                    view.config.enableIbl ? inputs.environment : std::nullopt,
                    view.config.enableShadows ? inputs.shadowView.depthBias : 0.0005F,
                    view.config.enableShadows ? inputs.shadowView.pcfRadiusTexels : 1.0F);
                if (!accum) {
                    return std::unexpected(accum.error());
                }
                auto comp = passes.oitComposite.addToGraph(graph, bb);
                if (!comp) {
                    return std::unexpected(comp.error());
                }
                result.hdr = bb.post.hdrSceneColor;
                result.ranTransparentPass = true;
                result.ranOitPass = true;
            } else {
                auto transHdr = passes.transparentForward.addToGraph(
                    graph,
                    bb,
                    *inputs.transparentGeometry,
                    inputs.transparentDraws,
                    view.config.enableIbl ? inputs.environment : std::nullopt,
                    view.config.enableShadows ? inputs.shadowView.depthBias : 0.0005F,
                    view.config.enableShadows ? inputs.shadowView.pcfRadiusTexels : 1.0F,
                    taaActive);
                if (!transHdr) {
                    return std::unexpected(transHdr.error());
                }
                result.hdr = bb.post.hdrSceneColor;
                result.ranTransparentPass = true;
            }
        }

        return {};
    }

    bool postEnabled() const noexcept {
        return resolvedDebug.isLit;
    }
    Status addPostProcessing() {
        // TA-04..TA-08: Native Resolution TAA Resolve (after Transparency/OIT, before Sharpen/
        // ShaderLab/Bloom/Display). Writes unsharpened fixed-grid resolved HDR directly into
        // historyWriteHdr and representative depth into historyWriteDepth.
        if (taaActive && bb.post.hdrSceneColor.valid() && bb.gbuffer.depth.valid() &&
            bb.gbuffer.motion.valid()) {
            TaaInputs taaIn{};
            taaIn.currentHdr = bb.post.hdrSceneColor;
            taaIn.currentDepth = bb.gbuffer.depth;
            taaIn.motion = bb.gbuffer.motion;
            taaIn.frame = bb.cameraFrameBuffer;
            taaIn.temporalView = inputs.geometry.temporalView;
            taaIn.samplers = bb.samplers;
            taaIn.prevHdrHistory = inputs.historyReadHdr;
            taaIn.prevDepthHistory = inputs.historyReadDepth;
            taaIn.writeHdrHistory = inputs.historyWriteHdr;
            taaIn.writeDepthHistory = inputs.historyWriteDepth;
            if (result.ranOitPass && bb.transparent.oitRevealage.valid()) {
                taaIn.reactiveMask = bb.transparent.oitRevealage;
                taaIn.reactiveIsRevealage = true;
            } else if (bb.transparent.reactiveMask.valid()) {
                taaIn.reactiveMask = bb.transparent.reactiveMask;
                taaIn.reactiveIsRevealage = false;
            }
            taaIn.historyAge = inputs.historyAge;
            taaIn.extent = view.renderExtent;

            auto resolved = passes.taa.addToGraph(graph, taaIn, view.config.postProcess.taa);
            if (!resolved) {
                return std::unexpected(std::move(resolved.error()));
            }
            bb.post.hdrSceneColor = resolved->resolvedHdr;
            bb.post.taaDebugVis = resolved->debugVis;
            result.hdr = resolved->resolvedHdr;
            result.historyHdr = resolved->resolvedHdr;
            result.historyDepth = resolved->refDepth;
            result.wroteHistoryImages = resolved->wroteHistoryImages || result.wroteHistoryImages;
            result.ranTaaPass = true;
        } else {
            const bool needExportHdr =
                inputs.historyWriteHdr.has_value() && inputs.historyWriteHdr->valid();
            const bool needExportDepth = inputs.historyWriteDepth.has_value() &&
                                         inputs.historyWriteDepth->valid() &&
                                         !result.historyDepth.valid();
            if (needExportHdr || needExportDepth) {
                // Non-TAA TA-03 debug history export (skips RefDepth if GtaoTemporal already wrote
                // it, and never overwrites TAA resolved history).
                auto exported = passes.temporalHistoryExport.addToGraph(
                    graph,
                    TemporalHistoryExportInputs{
                        .hdrSceneColor = bb.post.hdrSceneColor,
                        .mainDepth = bb.gbuffer.depth,
                        .cameraFrameBuffer = bb.cameraFrameBuffer,
                        .samplers = bb.samplers,
                        .extent = view.renderExtent,
                        .writeHdrHistory = needExportHdr ? inputs.historyWriteHdr : std::nullopt,
                        .writeDepthHistory =
                            needExportDepth ? inputs.historyWriteDepth : std::nullopt,
                    });
                if (!exported) {
                    return std::unexpected(std::move(exported.error()));
                }
                if (exported->historyHdr.valid()) {
                    result.historyHdr = exported->historyHdr;
                }
                if (exported->historyDepth.valid()) {
                    result.historyDepth = exported->historyDepth;
                }
                result.wroteHistoryImages =
                    exported->wroteHistoryImages || result.wroteHistoryImages;
            }
        }

        // TA-09: Optional display-branch Adaptive Sharpening (strictly AFTER TaaPass and BEFORE
        // ShaderLab/Bloom/Display; writes a fresh transient HDR texture and NEVER mutates
        // result.historyHdr / NextHistoryHdr).
        if ((resolvedDebug.isLit || resolvedDebug.usesSharpenDebugVis) &&
            view.config.postProcess.sharpen.active()) {
            auto sharpened = passes.sharpen.addToGraph(
                graph,
                SharpenInputs{
                    .sourceHdr = bb.post.hdrSceneColor,
                    .extent = view.renderExtent,
                },
                view.config.postProcess.sharpen);
            if (!sharpened) {
                return std::unexpected(std::move(sharpened.error()));
            }
            bb.post.hdrSceneColor = sharpened->sharpenedHdr;
            bb.post.sharpenDebugVis = sharpened->debugVis;
            result.hdr = sharpened->sharpenedHdr;
            result.ranSharpenPass = true;
            sharpenDebugVis = sharpened->debugVis.valid();
        }

        // Optional Shader Lab HDR experiment pass (before Bloom; zero passes when disabled).
        if (postEnabled() && view.config.postProcess.shaderLab.enabled) {
            auto labOut = passes.shaderLab.addToGraph(
                graph, bb.post.hdrSceneColor, view.config.postProcess.shaderLab, bb.samplers);
            if (!labOut) {
                return std::unexpected(std::move(labOut.error()));
            }
            bb.post.hdrSceneColor = *labOut;
            result.hdr = bb.post.hdrSceneColor;
        }

        // HDR multi-mip Bloom -> bb.post.bloom.
        if (postEnabled() && view.config.postProcess.bloom.active()) {
            auto bloomResult = passes.bloom.addToGraph(
                graph,
                BloomInputs{.hdr = bb.post.hdrSceneColor, .bindingEpoch = bb.samplers.bindingEpoch},
                view.config.postProcess.bloom);
            if (!bloomResult) {
                return std::unexpected(bloomResult.error());
            }
            bb.post.bloom = bloomResult->bloom;
        }

        return {};
    }

    Status addOutput(RgTexture output, const RgTextureDesc& target) {
        auto& formatOut = *passes.outputs[static_cast<std::size_t>(view.output.format)];
        // Tone-mapping / DebugView -> mutually exclusive FXAA (skipped when TAA is active).
        if (postEnabled() && view.config.postProcess.usesFxaa()) {
            RgTextureDesc ldrDesc{};
            ldrDesc.type = rhi::ImageType::Image2D;
            ldrDesc.format = view.output.format;
            ldrDesc.width = target.width;
            ldrDesc.height = target.height;
            ldrDesc.mipLevels = 1u;
            ldrDesc.arrayLayers = 1u;
            ldrDesc.samples = rhi::SampleCount::Count1;
            const RgTexture displayLdr = graph.createTexture("PostProcess.DisplayLdr", ldrDesc);
            if (auto displayed = formatOut.display.addToGraph(graph, view, bb, displayLdr);
                !displayed) {
                return std::unexpected(std::move(displayed.error()));
            }
            auto fxaaOut = formatOut.fxaa.addToGraph(
                graph, bb.post.ldrTonemapped, output, view.config.postProcess.fxaa, bb.samplers);
            if (!fxaaOut) {
                return std::unexpected(std::move(fxaaOut.error()));
            }
            result.color = *fxaaOut;
        } else {
            auto displayed = formatOut.display.addToGraph(graph, view, bb, output);
            if (!displayed) {
                return std::unexpected(std::move(displayed.error()));
            }
            result.color = *displayed;
        }

        // Editor/UI overlay.
        if (view.config.enableOverlay) {
            auto overlaid = formatOut.overlay.addToGraph(
                graph, *inputs.overlay, result.color, false, view.output.isSrgbFormat);
            if (!overlaid) {
                return std::unexpected(std::move(overlaid.error()));
            }
            result.color = *overlaid;
        }
        return {};
    }
};

std::expected<RenderPipelineOutputs, core::Error> RenderPipeline::addToGraph(
    RenderGraph& graph,
    const ViewDesc& view,
    const RenderPipelineInputs& inputs,
    RgTexture output) {
    if (!isOutputPrepared(view.output.format)) {
        return invalidState("RenderPipeline requires prepare for output format");
    }
    auto target = graph.textureDesc(output);
    if (!target || target->format != view.output.format || view.renderExtent.width == 0u ||
        view.renderExtent.height == 0u) {
        return invalidArg("RenderPipeline output or render extent mismatch");
    }
    const DirectionalShadowMode shadowMode = view.config.effectiveShadowMode();
    if (shadowMode != DirectionalShadowMode::Off && !inputs.shadowCasters) {
        return invalidArg("RenderPipeline requires separate shadow casters");
    }
    if (shadowMode == DirectionalShadowMode::Csm) {
        if (view.config.shadow.usesAdaptiveRange()) {
            if (!inputs.sdsmPrepareParams.valid() || !inputs.sdsmPrevHistory.valid() ||
                !inputs.shadowCascadeBuffer.valid()) {
                return invalidArg(
                    "RenderPipeline AdaptiveRange CSM requires valid SDSM params, history, and "
                    "fixed reference cascade buffer");
            }
        } else {
            if (!inputs.shadowCascades.has_value() || inputs.shadowCascades->cascadeCount < 1u ||
                inputs.shadowCascades->cascadeCount > kMaxShadowCascades ||
                !inputs.shadowCascadeBuffer.valid()) {
                return invalidArg(
                    "RenderPipeline CSM requires valid CascadeShadowSet and GPU buffer");
            }
            for (std::uint32_t c = 0u; c < inputs.shadowCascades->cascadeCount; ++c) {
                if (!inputs.shadowCascadeFrames[c].valid()) {
                    return invalidArg(
                        "RenderPipeline CSM requires per-cascade shadow FrameGpu buffer");
                }
            }
        }
    }
    if (view.config.enableIbl && !inputs.environment) {
        return invalidArg("RenderPipeline requires IBL inputs");
    }
    if (view.config.enableSkybox && !inputs.skybox) {
        return invalidArg("RenderPipeline requires skybox input");
    }
    if (view.config.enableOverlay && !inputs.overlay) {
        return invalidArg("RenderPipeline requires overlay input");
    }
    if (!isValidTransparencyMode(view.config.transparencyMode)) {
        return invalidArg("RenderPipeline invalid transparency mode");
    }
    if (view.config.transparencyMode == TransparencyMode::WeightedBlendedOIT &&
        !m_impl->oitSupport.supported) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::RequestedApiUnsupported,
                core::ErrorStage::Capability,
                m_impl->oitSupport.reason.empty()
                    ? std::string("Weighted Blended OIT is unsupported on this device")
                    : m_impl->oitSupport.reason});
    }
    if (view.config.postProcess.gtao.active() && view.config.postProcess.gtao.depthMips &&
        view.config.postProcess.gtao.depthBackend == GtaoDepthBackend::Compute &&
        !m_impl->gtao.depthComputeSupport().supported) {
        const auto& support = m_impl->gtao.depthComputeSupport();
        return std::unexpected(
            core::Error{
                core::ErrorCategory::RequestedApiUnsupported,
                core::ErrorStage::Capability,
                support.reason.empty()
                    ? std::string("GTAO Compute depth prefilter is unsupported on this device")
                    : support.reason});
    }

    if (view.config.postProcess.usesTaa() && !m_impl->taa.support().supported) {
        const auto& support = m_impl->taa.support();
        return std::unexpected(
            core::Error{
                core::ErrorCategory::RequestedApiUnsupported,
                core::ErrorStage::Capability,
                support.reason.empty() ? std::string("Native TAA is unsupported on this device")
                                       : support.reason});
    }
    if (view.config.postProcess.gtao.usesTemporalAccumulation() &&
        !m_impl->gtao.temporalSupport().supported) {
        const auto& support = m_impl->gtao.temporalSupport();
        return std::unexpected(
            core::Error{
                core::ErrorCategory::RequestedApiUnsupported,
                core::ErrorStage::Capability,
                support.reason.empty() ? std::string("Temporal GTAO is unsupported on this device")
                                       : support.reason});
    }
    if (view.config.postProcess.sharpen.active() && !m_impl->sharpen.support().supported) {
        const auto& support = m_impl->sharpen.support();
        return std::unexpected(
            core::Error{
                core::ErrorCategory::RequestedApiUnsupported,
                core::ErrorStage::Capability,
                support.reason.empty()
                    ? std::string("Adaptive Sharpen is unsupported on this device")
                    : support.reason});
    }

    if (view.config.hzb.active()) {
        if (!view.config.hzb.valid()) {
            return invalidArg("RenderPipeline received invalid HzbSettings");
        }
        if (view.config.hzb.needsHzbPyramid() && !m_impl->hzb.support().supported) {
            const auto& support = m_impl->hzb.support();
            return std::unexpected(
                core::Error{
                    core::ErrorCategory::RequestedApiUnsupported,
                    core::ErrorStage::Capability,
                    support.reason.empty()
                        ? std::string("HZB depth pyramid is unsupported on this device")
                        : support.reason});
        }
        if (view.config.hzb.usesHzbCulling() && (!view.config.enableGpuCull || !m_impl->indirect)) {
            return std::unexpected(
                core::Error{
                    core::ErrorCategory::RequestedApiUnsupported,
                    core::ErrorStage::Capability,
                    "HZB GPU occlusion culling requires GPU indirect draw support"});
        }
    }

    Impl::ViewBuilder build{*m_impl, graph, view, inputs};
    DebugViewCapabilities dbgCaps{};
    dbgCaps.shadowsEnabled = view.config.enableShadows;
    dbgCaps.lightCastsShadows = inputs.shadowCasters.has_value();
    dbgCaps.hzbSupported = m_impl->hzb.support().supported;
    dbgCaps.gtaoTemporalSupported = m_impl->gtao.temporalSupport().supported;
    dbgCaps.sharpenSupported = m_impl->sharpen.support().supported;
    dbgCaps.motionValid = inputs.geometry.temporalView.valid();
    build.resolvedDebug = resolveDebugView(view.config, dbgCaps);
    build.taaActive = view.config.postProcess.usesTaa() &&
                      view.config.debugView == DebugViewMode::Final &&
                      !build.resolvedDebug.usesMotionVectors;
    build.taaDebugVis = build.resolvedDebug.usesTaaDebugVis;
    if (auto ok = build.addGeometry(); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    if (auto ok = build.addLighting(); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    if (auto ok = build.addTransparency(); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    if (auto ok = build.addPostProcessing(); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    if (auto ok = build.addOutput(output, *target); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    return std::move(build.result);
}

std::expected<RgTexture, core::Error> RenderPipeline::addOverlayToGraph(
    RenderGraph& graph,
    const RenderOutputTarget& target,
    const OverlayPassInputs& overlay,
    RgTexture output) const {
    if (!isOutputPrepared(target.format)) {
        return invalidState("RenderPipeline requires prepare for overlay output format");
    }
    const auto desc = graph.textureDesc(output);
    if (!desc || desc->format != target.format || desc->width == 0u || desc->height == 0u) {
        return invalidArg("RenderPipeline overlay output target mismatch");
    }
    const auto& formatOut = *m_impl->outputs[static_cast<std::size_t>(target.format)];
    return formatOut.overlay.addToGraph(
        graph, overlay, output, target.clearBeforeOverlay, target.isSrgbFormat);
}

} // namespace ar::render
