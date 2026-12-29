#include "passes/lighting/CascadePreparePass.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>

#include <glm/ext/matrix_transform.hpp>
#include <glm/geometric.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <glm/mat4x4.hpp>
#include <glm/vec3.hpp>
#include <glm/vec4.hpp>

#include "render/graph/RenderGraph.h"

namespace ar::render {
namespace {

[[nodiscard]] core::Error invalidSdsmArg(const char* message) {
    return core::Error{
        core::ErrorCategory::InvalidArguments, core::ErrorStage::Validation, message, {}};
}

[[nodiscard]] bool isFiniteMat4(const glm::mat4& m) noexcept {
    const float* p = glm::value_ptr(m);
    for (int i = 0; i < 16; ++i) {
        if (!std::isfinite(p[i])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool isFiniteDMat4(const glm::dmat4& m) noexcept {
    const double* p = glm::value_ptr(m);
    for (int i = 0; i < 16; ++i) {
        if (!std::isfinite(p[i])) {
            return false;
        }
    }
    return true;
}

} // namespace

std::expected<gpu::CascadePrepareParamsGpu, core::Error>
buildCascadePrepareParamsGpu(const CascadePrepareCpuInput& input) {
    if (!input.settings.valid()) {
        return std::unexpected(invalidSdsmArg("CascadePrepare requires valid shadow settings"));
    }
    if (auto ok = validateDirectionalLight(input.light); !ok) {
        return std::unexpected(std::move(ok.error()));
    }
    if (!std::isfinite(input.camera.nearPlane) || !std::isfinite(input.camera.farPlane) ||
        !(input.camera.nearPlane > 0.0F) || !(input.camera.farPlane > input.camera.nearPlane)) {
        return std::unexpected(invalidSdsmArg("CascadePrepare requires 0 < nearPlane < farPlane"));
    }

    const glm::mat4 unjitteredProj = input.camera.effectiveUnjitteredProj();
    if (!isFiniteMat4(input.camera.view) || !isFiniteMat4(unjitteredProj)) {
        return std::unexpected(
            invalidSdsmArg("CascadePrepare camera view and unjitteredProj must be finite"));
    }
    const glm::dmat4 viewD(input.camera.view);
    const glm::dmat4 projD(unjitteredProj);
    const double viewDet = glm::determinant(viewD);
    const double projDet = glm::determinant(projD);
    if (!std::isfinite(viewDet) || std::abs(viewDet) <= 1e-12 || !std::isfinite(projDet) ||
        std::abs(projDet) <= 1e-12) {
        return std::unexpected(
            invalidSdsmArg("CascadePrepare camera view and unjitteredProj must be invertible"));
    }
    const glm::dmat4 invViewD = glm::inverse(viewD);
    const glm::dmat4 invProjD = glm::inverse(projD);
    if (!isFiniteDMat4(invViewD) || !isFiniteDMat4(invProjD)) {
        return std::unexpected(
            invalidSdsmArg("CascadePrepare inverse camera matrices must be finite"));
    }

    const glm::dvec3 dirRaw(
        static_cast<double>(input.light.direction[0]),
        static_cast<double>(input.light.direction[1]),
        static_cast<double>(input.light.direction[2]));
    const double dirLen = glm::length(dirRaw);
    if (!std::isfinite(dirLen) || dirLen <= 1e-12) {
        return std::unexpected(invalidSdsmArg("CascadePrepare light direction must be non-zero"));
    }
    const glm::dvec3 forward = dirRaw / dirLen;
    const glm::dvec3 upRef = std::abs(glm::dot(forward, glm::dvec3(0.0, 1.0, 0.0))) > 0.99
                                 ? glm::dvec3(0.0, 0.0, -1.0)
                                 : glm::dvec3(0.0, 1.0, 0.0);
    const glm::dmat4 lightBasisD = glm::lookAtRH(glm::dvec3(0.0), forward, upRef);
    const glm::dmat4 invLightBasisD = glm::transpose(lightBasisD);

    bool hasSceneBounds = false;
    double sceneMaxZ_LS = -std::numeric_limits<double>::infinity();
    if (input.sceneBounds.has_value()) {
        for (int axis = 0; axis < 3; ++axis) {
            if (!std::isfinite(input.sceneBounds->min[axis]) ||
                !std::isfinite(input.sceneBounds->max[axis]) ||
                input.sceneBounds->min[axis] > input.sceneBounds->max[axis]) {
                return std::unexpected(invalidSdsmArg("CascadePrepare sceneBounds is invalid"));
            }
        }
        for (int mask = 0; mask < 8; ++mask) {
            const glm::dvec4 corner(
                (mask & 1) ? static_cast<double>(input.sceneBounds->max[0])
                           : static_cast<double>(input.sceneBounds->min[0]),
                (mask & 2) ? static_cast<double>(input.sceneBounds->max[1])
                           : static_cast<double>(input.sceneBounds->min[1]),
                (mask & 4) ? static_cast<double>(input.sceneBounds->max[2])
                           : static_cast<double>(input.sceneBounds->min[2]),
                1.0);
            const glm::dvec4 ls = lightBasisD * corner;
            sceneMaxZ_LS = std::max(sceneMaxZ_LS, ls.z);
            hasSceneBounds = true;
        }
    }

    const float fixedFar = std::clamp(
        input.settings.maxDistance,
        std::min(
            input.camera.farPlane,
            input.camera.nearPlane +
                std::max(1e-4F, 0.01F * (input.camera.farPlane - input.camera.nearPlane))),
        input.camera.farPlane);
    const float minSpan = std::min(
        std::max(fixedFar - input.camera.nearPlane, 1e-3F), std::max(0.5F, 0.01F * fixedFar));

    float transMinZ = 0.0F;
    float transMaxZ = 0.0F;
    float hasTrans = 0.0F;
    if (input.transparentLinearDepthBounds.has_value()) {
        const float lo = input.transparentLinearDepthBounds->first;
        const float hi = input.transparentLinearDepthBounds->second;
        if (std::isfinite(lo) && std::isfinite(hi) && hi > 0.0F && hi >= lo) {
            transMinZ = std::max(lo, input.camera.nearPlane);
            transMaxZ = std::max(hi, transMinZ);
            hasTrans = 1.0F;
        }
    }

    std::uint32_t ctrlFlags = 0u;
    if (input.resetHistory) {
        ctrlFlags |= gpu::kSdsmCtrlResetHistory;
    }
    if (input.settings.freezeAdaptiveRange || input.settings.freezeFrustum) {
        ctrlFlags |= gpu::kSdsmCtrlFreezeRange;
    }
    if (input.settings.visualizeCascades) {
        ctrlFlags |= gpu::kSdsmCtrlVisualizeCascades;
    }
    if (input.camera.reverseZ) {
        ctrlFlags |= gpu::kSdsmCtrlReverseZ;
    }
    if (input.hasValidPrevHistory) {
        ctrlFlags |= gpu::kSdsmCtrlHasValidPrevHistory;
    }

    gpu::CascadePrepareParamsGpu out{};
    out.invView = glm::mat4(invViewD);
    out.invUnjitteredProj = glm::mat4(invProjD);
    out.lightBasisView = glm::mat4(lightBasisD);
    out.invLightBasisView = glm::mat4(invLightBasisD);
    out.lightDirAndSceneMaxZ = glm::vec4(
        static_cast<float>(forward.x),
        static_cast<float>(forward.y),
        static_cast<float>(forward.z),
        hasSceneBounds ? static_cast<float>(sceneMaxZ_LS) : 0.0F);
    out.cameraClipAndShadow = glm::vec4(
        input.camera.nearPlane,
        input.camera.farPlane,
        input.settings.maxDistance,
        input.settings.splitLambda);
    out.biasAndFilter = glm::vec4(
        input.settings.csmNormalBiasTexels,
        input.settings.depthBias,
        input.settings.pcfRadiusTexels,
        input.settings.cascadeBlendFraction);
    out.adaptiveAndFade = glm::vec4(
        input.settings.farFadeFraction,
        input.settings.adaptiveRangePadding,
        input.settings.adaptiveShrinkRate,
        minSpan);
    out.transparentBounds = glm::vec4(transMinZ, transMaxZ, hasSceneBounds ? 1.0F : 0.0F, hasTrans);
    out.configMeta = glm::uvec4(
        input.settings.cascadeCount,
        input.settings.resolution,
        input.settings.adaptiveHysteresisFrames,
        ctrlFlags);
    return out;
}

std::expected<void, core::Error> CascadePreparePass::prepare(PassPrepareContext& ctx) {
    auto nextPrep = ComputeProgram<gpu::RenderCascadePreparePushParams>{};
    auto nextVis = ComputeProgram<gpu::RenderSdsmDebugVisPushParams>{};

    if (auto ok = prepareComputeStages(
            ctx,
            {
                nextPrep.stage(
                    "render_cascade_prepare.comp",
                    ComputeStageOptions<gpu::RenderCascadePreparePushParams>{
                        .label = "CascadePrepare",
                        .variantLabel = "SDSM_CASCADE_PREPARE",
                        .workgroupSize = std::array<std::uint32_t, 3>{4u, 1u, 1u},
                    }),
                nextVis.stage(
                    "render_sdsm_debug_vis.comp",
                    ComputeStageOptions<gpu::RenderSdsmDebugVisPushParams>{
                        .label = "SdsmDebugVis",
                        .variantLabel = "SDSM_DEBUG_VIS",
                        .workgroupSize = std::array<std::uint32_t, 3>{8u, 8u, 1u},
                    }),
            });
        !ok) {
        return std::unexpected(std::move(ok.error()));
    }

    m_prepareProgram = std::move(nextPrep);
    m_debugVisProgram = std::move(nextVis);
    return {};
}

void CascadePreparePass::release(rhi::BindingSystem&) noexcept {
    m_prepareProgram.reset();
    m_debugVisProgram.reset();
}

std::expected<CascadePrepareGraphOutput, core::Error>
CascadePreparePass::addToGraph(RenderGraph& graph, const CascadePrepareGraphInput& input) const {
    if (!valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "CascadePreparePass requires successful prepare"});
    }
    if (!input.params.valid() || !input.depthRange.valid() || !input.prevHistory.valid()) {
        return std::unexpected(invalidSdsmArg(
            "CascadePreparePass requires valid params, depthRange, and prevHistory"));
    }

    auto out = buildEffect<CascadePrepareGraphOutput>(
        graph, "CascadePreparePass", {}, [&](RenderContext& ctx) -> CascadePrepareGraphOutput {
            auto outCascade = ctx.createBuffer<gpu::ShadowCascadeGpu>("SdsmShadowCascadeGpu", 1u);
            auto outStats = ctx.createBuffer<gpu::SdsmReadbackStatsGpu>("SdsmReadbackStats", 1u);
            BufferTarget nextHistTarget =
                input.nextHistory.valid()
                    ? ctx.borrowBufferTarget(input.nextHistory)
                    : ctx.createBuffer<gpu::ShadowRangeHistoryGpu>("SdsmNextHistory", 1u);

            constexpr std::array<const char*, kMaxShadowCascades> kFrameNames{
                "SdsmCascadeFrame0",
                "SdsmCascadeFrame1",
                "SdsmCascadeFrame2",
                "SdsmCascadeFrame3",
            };
            std::array<BufferTarget, kMaxShadowCascades> frameTargets{
                ctx.createBuffer<gpu::FrameGpu>(kFrameNames[0], 1u),
                ctx.createBuffer<gpu::FrameGpu>(kFrameNames[1], 1u),
                ctx.createBuffer<gpu::FrameGpu>(kFrameNames[2], 1u),
                ctx.createBuffer<gpu::FrameGpu>(kFrameNames[3], 1u),
            };
            if (ctx.failed()) {
                return {};
            }

            gpu::RenderCascadePreparePushParams push{};
            ctx.compute(m_prepareProgram)
                .label("CascadePrepare")
                .bindBuffer(
                    &gpu::RenderCascadePreparePushParams::paramsSlot, ctx.buffer(input.params))
                .bindBuffer(
                    &gpu::RenderCascadePreparePushParams::depthRangeSlot,
                    ctx.buffer(input.depthRange))
                .bindBuffer(
                    &gpu::RenderCascadePreparePushParams::prevHistorySlot,
                    ctx.buffer(input.prevHistory))
                .writeBuffer(
                    &gpu::RenderCascadePreparePushParams::nextHistorySlot,
                    nextHistTarget.overwrite())
                .writeBuffer(
                    &gpu::RenderCascadePreparePushParams::outCascadeSlot, outCascade.overwrite())
                .writeBuffer(
                    &gpu::RenderCascadePreparePushParams::outFrameSlot0,
                    frameTargets[0].overwrite())
                .writeBuffer(
                    &gpu::RenderCascadePreparePushParams::outFrameSlot1,
                    frameTargets[1].overwrite())
                .writeBuffer(
                    &gpu::RenderCascadePreparePushParams::outFrameSlot2,
                    frameTargets[2].overwrite())
                .writeBuffer(
                    &gpu::RenderCascadePreparePushParams::outFrameSlot3,
                    frameTargets[3].overwrite())
                .writeBuffer(
                    &gpu::RenderCascadePreparePushParams::outStatsSlot, outStats.overwrite())
                .pushConstants(push)
                .dispatchGroups(1u, 1u, 1u);

            CascadePrepareGraphOutput res{};
            res.shadowCascade = outCascade.current().rg();
            for (std::size_t i = 0u; i < kMaxShadowCascades; ++i) {
                res.cascadeFrames[i] = frameTargets[i].current().rg();
            }
            res.nextHistory = nextHistTarget.current().rg();
            res.stats = outStats.current().rg();
            return res;
        });
    if (!out) {
        return std::unexpected(std::move(out.error()));
    }
    return *out;
}

std::expected<RgTexture, core::Error> CascadePreparePass::addDebugVisToGraph(
    RenderGraph& graph, const SdsmDebugVisGraphInput& input) const {
    if (!valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "CascadePreparePass requires successful prepare"});
    }
    if (!input.finalDepth.valid() || !input.cameraFrame.valid() || !input.activeCascade.valid() ||
        !input.fixedCascade.valid() || !input.stats.valid() || input.outputExtent.width == 0u ||
        input.outputExtent.height == 0u || input.debugMode < 1u || input.debugMode > 5u) {
        return std::unexpected(invalidSdsmArg("SdsmDebugVis inputs are invalid"));
    }

    auto out = buildEffect<Texture>(graph, "SdsmDebugVisPass", {}, [&](RenderContext& ctx) {
        auto outTex = ctx.createTexture({
            .name = "SdsmDebugVis",
            .format = rhi::Format::Rgba16Float,
            .extent = input.outputExtent,
        });
        if (ctx.failed()) {
            return Texture{};
        }

        gpu::RenderSdsmDebugVisPushParams push{};
        push.width = input.outputExtent.width;
        push.height = input.outputExtent.height;
        push.debugMode = input.debugMode;
        ctx.compute(m_debugVisProgram)
            .label("SdsmDebugVis")
            .bindDepth(&gpu::RenderSdsmDebugVisPushParams::depthSlot, ctx.texture(input.finalDepth))
            .bindBuffer(
                &gpu::RenderSdsmDebugVisPushParams::frameSlot, ctx.buffer(input.cameraFrame))
            .bindBuffer(
                &gpu::RenderSdsmDebugVisPushParams::activeCascadeSlot,
                ctx.buffer(input.activeCascade))
            .bindBuffer(
                &gpu::RenderSdsmDebugVisPushParams::fixedCascadeSlot,
                ctx.buffer(input.fixedCascade))
            .bindBuffer(&gpu::RenderSdsmDebugVisPushParams::statsSlot, ctx.buffer(input.stats))
            .writeStorageTexture(&gpu::RenderSdsmDebugVisPushParams::outputSlot, outTex.overwrite())
            .pushConstants(push)
            .dispatchThreads(input.outputExtent.width, input.outputExtent.height, 1u);

        return outTex.current();
    });
    if (!out) {
        return std::unexpected(std::move(out.error()));
    }
    return out->rg();
}

} // namespace ar::render
