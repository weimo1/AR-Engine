#include "render/PresentationGraph.h"

#include <array>
#include <string>
#include <utility>
#include <vector>

#include "passes/DeferredLightingPass.h"
#include "passes/DisplayPass.h"
#include "passes/FramePassResources.h"
#include "passes/GBufferPass.h"
#include "passes/OverlayPass.h"
#include "passes/ShadowPass.h"
#include "passes/SkyboxPass.h"
#include "render/RenderGraph.h"

namespace ar::render {

std::expected<PresentationGraphInspection, core::Error>
planPresentationGraphDetailed(const rhi::PresentationGraphInput& input) {
    if (input.shadows && !input.lighting) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "presentation graph shadows require deferred lighting to be enabled",
                {}});
    }
    if (input.debugView != rhi::DebugViewMode::Final && !input.lighting) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "debug display views require deferred lighting to be enabled",
                {}});
    }
    if (input.editorViewport && !input.lighting) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "editor offscreen viewport requires deferred lighting to be enabled",
                {}});
    }
    if (input.debugView == rhi::DebugViewMode::ShadowDepth && !input.shadows) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "shadow depth debug view requires directional shadows to be enabled",
                {}});
    }
    if (input.skybox && !input.lighting) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "presentation graph skybox requires deferred lighting to be enabled",
                {}});
    }
    if (input.environment &&
        (input.environmentSpecularMipCount == 0u ||
         input.environmentSpecularMipCount > rhi::kMaxEnvironmentSpecularMipCount)) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "presentation graph environment specular mip count must be in [1, " +
                    std::to_string(rhi::kMaxEnvironmentSpecularMipCount) + "]",
                {}});
    }

    // Top-level frame pass toggles & fallback data flow:
    //   1. ShadowPass          -> writes ShadowDepth (when disabled, Lighting/Display skip it)
    //   2. GBufferPass         -> writes Albedo/Normal/Material/EmissiveAo + Reverse-Z Depth
    //                             (when lighting is off, writes Output directly)
    //   3. DeferredLightingPass-> reads GBuffer[4]+Depth[+Shadow+IBL], writes linear Hdr
    //   4. SkyboxPass          -> loads Hdr, writes background sky where Depth==0
    //                             (when disabled, DisplayPass directly consumes Lighting's Hdr)
    //   5. DisplayPass         -> reads Hdr+GBuffer+Depth, writes ViewportColor or Output
    //   6. OverlayPass         -> reads optional ViewportColor, writes swapchain Output
    //   7. Copy (Readback)     -> copies Output (+ GBuffer/Depth/Hdr probes when sceneActive)
    //   8. Present             -> transitions Output to Present
    const bool sceneActive = !input.editorViewport || input.viewportActive;
    const bool shadowsActive = input.shadows && sceneActive;
    const bool lightingActive = input.lighting && sceneActive;
    const bool skyboxActive = input.skybox && input.environment && lightingActive;
    const auto graphImages = passes::makePresentationGraphImages(
        input.environment ? input.environmentSpecularMipCount : 1u);

    std::vector<GraphSubresourceState> imports;
    for (std::uint32_t image = 0u; image < input.states.size(); ++image) {
        const auto state = input.states[image];
        if (state.layout != GraphLayout::Undefined) {
            imports.push_back({image, 0u, 0u, state.layout, state.usages});
        }
    }

    const auto shadowPass = passes::declareShadowPass(shadowsActive);
    const auto gbufferPass = passes::declareGBufferPass(sceneActive, input.lighting);
    const auto lightingPass = passes::declareDeferredLightingPass(
        lightingActive, shadowsActive, input.environment, graphImages, imports);
    const auto skyboxPass = passes::declareSkyboxPass(skyboxActive, graphImages, imports);
    const auto displayPass =
        passes::declareDisplayPass(lightingActive, shadowsActive, input.editorViewport);
    const auto overlayPass =
        passes::declareOverlayPass(input.editorViewport, input.viewportActive, input.overlay);

    using Image = rhi::PresentationImage;
    using Pass = rhi::PresentationPass;
    const std::array readback{
        passes::makeAccess(Image::Output, GraphUsage::CopyRead),
        passes::makeAccess(Image::Albedo, GraphUsage::CopyRead),
        passes::makeAccess(Image::Normal, GraphUsage::CopyRead),
        passes::makeAccess(Image::Material, GraphUsage::CopyRead),
        passes::makeAccess(Image::EmissiveAo, GraphUsage::CopyRead),
        passes::makeAccess(Image::Depth, GraphUsage::CopyRead),
        passes::makeAccess(Image::Hdr, GraphUsage::CopyRead),
    };
    const std::size_t readbackCount =
        !input.capture ? 0u : (!sceneActive ? 1u : (input.lighting ? 7u : 6u));
    const std::array present{passes::makeAccess(Image::Output, GraphUsage::Present)};

    const std::array graphPasses{
        shadowPass.asGraphPass(),
        gbufferPass.asGraphPass(),
        lightingPass.asGraphPass(),
        skyboxPass.asGraphPass(),
        displayPass.asGraphPass(),
        overlayPass.asGraphPass(),
        GraphPass{std::span(readback).first(readbackCount)},
        GraphPass{present},
    };
    static_assert(std::tuple_size_v<decltype(graphPasses)> == std::to_underlying(Pass::Count));

    const auto plan = planRenderGraph({graphImages, graphPasses, imports});
    if (!plan) {
        const auto& error = plan.error();
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Capability,
                "presentation graph rejected pass " + std::to_string(error.pass) + ", image " +
                    std::to_string(error.image) + ", mip " + std::to_string(error.mip) +
                    ", layer " + std::to_string(error.layer) + ", reason " +
                    std::to_string(std::to_underlying(error.code)),
                {}});
    }

    PresentationGraphInspection inspection{};
    passes::planGBufferIndirectBarriers(
        sceneActive,
        input.indirectProducer,
        input.capture,
        input.readIndirectCounts,
        inspection.plan);
    for (std::size_t pass = 0u; pass < graphPasses.size(); ++pass) {
        for (const auto& barrier : plan->beforePass[pass]) {
            inspection.plan.barriers[pass].push_back(
                {static_cast<Image>(barrier.target.image),
                 barrier.previousLayout,
                 barrier.nextLayout,
                 barrier.priorUsages,
                 barrier.nextUsages,
                 barrier.target.discardContents});
        }
    }
    for (const auto& resource : plan->finalStates) {
        if (resource.image < inspection.plan.finalStates.size()) {
            inspection.plan.finalStates[resource.image] = {resource.layout, resource.usages};
        } else {
            inspection.environmentSubresources.push_back(resource);
        }
    }
    return inspection;
}

std::expected<rhi::PresentationGraphPlan, core::Error>
planPresentationGraph(const rhi::PresentationGraphInput& input) {
    auto detailed = planPresentationGraphDetailed(input);
    if (!detailed) {
        return std::unexpected(std::move(detailed.error()));
    }
    return std::move(detailed->plan);
}

} // namespace ar::render
