#include "editor/ui/settings/SettingsCommon.h"

#include <algorithm>
#include <array>
#include <limits>

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4100 4127 4244 4324 4458 4505)
#endif
#include <imgui.h>
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

namespace ar::app {

void drawVisibilitySettingsPage(
    EditorPanelContext& ctx, const EditorFrameInput& input, EditorFrameActions& actions) {
    ImGui::PushID("settings_visibility");

    const auto cur = [&]() -> const render::HzbSettings& {
        return currentHzbSettings(input, actions);
    };
    const auto edit = [&]() -> render::HzbSettings& { return ensureHzbEdit(input, actions); };

    constexpr std::array<const char*, render::kOcclusionCullingModeCount> kOccModes{
        "Frustum Only", "Depth Prepass", "HZB Current Frame", "HZB Two Pass"};
    int occIdx = static_cast<int>(cur().cullingMode);
    if (ImGui::Combo(
            "Occlusion Mode", &occIdx, kOccModes.data(), static_cast<int>(kOccModes.size()))) {
        edit().cullingMode = static_cast<render::OcclusionCullingMode>(occIdx);
    }
    drawConfigKeyContext("r.occlusion.mode", input, actions);

    const char* modeDesc = "Frustum culling only (zero HZB overhead, default for open scenes).";
    switch (cur().cullingMode) {
    case render::OcclusionCullingMode::FrustumOnly:
        break;
    case render::OcclusionCullingMode::DepthPrepass:
        modeDesc = "Full frustum-visible Depth Prepass followed by GBuffer Early-Z reuse.";
        break;
    case render::OcclusionCullingMode::HzbCurrentFrame:
        modeDesc =
            "Full Depth Prepass -> Furthest HZB -> Current-Frame GPU Occlusion Cull -> GBuffer.";
        break;
    case render::OcclusionCullingMode::HzbTwoPass:
        modeDesc =
            "Previous-visibility Main Prepass -> HZB -> Same-Frame Retest -> Single GBuffer. Best "
            "for occluded multi-instance scenes; open low-overdraw scenes may run slower.";
        break;
    }
    ImGui::TextWrapped("%s", modeDesc);

    if (!input.hzbSupport.supported) {
        ImGui::TextColored(
            ImVec4(1.0F, 0.45F, 0.35F, 1.0F),
            "HZB unavailable: %s",
            input.hzbSupport.reason.empty() ? "unsupported" : input.hzbSupport.reason.c_str());
    }

    ImGui::SeparatorText("Pipeline & GPU Timing");
    const bool usesPrepass = cur().usesDepthPrepass();
    const bool usesHzb = cur().usesHzbCulling();
    const bool usesTwoPass = cur().usesTwoPass();
    drawPipelineStageRow(
        "1. Depth Prepass",
        usesPrepass,
        input.gpuTimings.depthPrepassMs,
        input.gpuTimings.available,
        "frustum only");
    drawPipelineStageRow(
        "2. HZB Pyramid Build",
        usesHzb || cur().debugView != render::HzbDebugView::None,
        input.gpuTimings.hzbBuildMs,
        input.gpuTimings.available,
        "off");
    drawPipelineStageRow(
        usesTwoPass ? "3. Main Classify" : "3. Occlusion Cull",
        usesHzb,
        input.gpuTimings.occlusionCullMs,
        input.gpuTimings.available,
        "off");
    drawPipelineStageRow(
        "4. Same-Frame Retest",
        usesTwoPass,
        input.gpuTimings.occlusionRetestMs,
        input.gpuTimings.available,
        "single pass");
    drawPipelineStageRow(
        "5. GBuffer Geometry", true, input.gpuTimings.geometryMs, input.gpuTimings.available);

    const auto sampledModeMatches =
        !input.gpuTimings.sampledOcclusionMode.has_value() ||
        (*input.gpuTimings.sampledOcclusionMode == static_cast<std::uint8_t>(cur().cullingMode));
    if (input.gpuTimings.frustumVisible.has_value()) {
        ImGui::Spacing();
        const char* sampledLabel = "current";
        if (input.gpuTimings.sampledOcclusionMode.has_value()) {
            switch (
                static_cast<render::OcclusionCullingMode>(*input.gpuTimings.sampledOcclusionMode)) {
            case render::OcclusionCullingMode::FrustumOnly:
                sampledLabel = "Frustum Only";
                break;
            case render::OcclusionCullingMode::DepthPrepass:
                sampledLabel = "Depth Prepass";
                break;
            case render::OcclusionCullingMode::HzbCurrentFrame:
                sampledLabel = "HZB Current-Frame";
                break;
            case render::OcclusionCullingMode::HzbTwoPass:
                sampledLabel = "Two-Pass HZB";
                break;
            }
        }
        ImGui::TextDisabled(
            "Frame #%llu (%s%s) | Total: %u | Frustum: %u | Culled: %u | Conservative: %u",
            static_cast<unsigned long long>(input.gpuTimings.frameNumber),
            sampledLabel,
            sampledModeMatches ? "" : ", pending mode switch",
            input.gpuTimings.totalInstances.value_or(input.instanceCount),
            *input.gpuTimings.frustumVisible,
            input.gpuTimings.occlusionCulled.value_or(0u),
            input.gpuTimings.conservativeVisible.value_or(0u));
        ImGui::TextDisabled(
            "Main: %u | Retested: %u | Recovered: %u | Final: %u",
            input.gpuTimings.mainVisible.value_or(0u),
            input.gpuTimings.retested.value_or(0u),
            input.gpuTimings.recovered.value_or(0u),
            input.gpuTimings.finalVisible.value_or(0u));
    } else if (usesHzb) {
        ImGui::TextDisabled("Visibility counters: waiting for async GPU readback");
    }
    if (input.gpuTimings.additionalHzbMemoryBytes > 0u) {
        const double hzbMiB =
            static_cast<double>(input.gpuTimings.additionalHzbMemoryBytes) / (1024.0 * 1024.0);
        ImGui::TextDisabled("Estimated HZB Resources (logical): %.2f MiB", hzbMiB);
    } else {
        ImGui::TextDisabled("Estimated HZB Resources (logical): 0.00 MiB");
    }

    drawVisualizationStrip(
        ctx,
        input,
        actions,
        {ViewModeId::HzbOcclusionStatus,
         ViewModeId::HzbFurthest,
         ViewModeId::HzbClosest,
         ViewModeId::HzbMipHeatmap,
         ViewModeId::GBufferSceneDepth},
        "visibility_vis");

    if (input.hzbSupport.supported && ImGui::CollapsingHeader("Advanced")) {
        int guard = static_cast<int>(cur().rectGuardPixels);
        if (ImGui::SliderInt("Rect Guard (px)", &guard, 0, 4)) {
            edit().rectGuardPixels = static_cast<std::uint32_t>(guard);
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Conservative pixel inflation around projected AABB screen rect.");
        }

        float dBias = cur().depthBias;
        if (ImGui::SliderFloat("Depth Bias##hzb", &dBias, 0.0F, 0.01F, "%.5f")) {
            edit().depthBias = dBias;
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip(
                "Conservative Reverse-Z depth margin added to instance nearest depth.");
        }

        bool buildClosest = cur().buildClosest;
        if (ImGui::Checkbox("Build Closest HZB", &buildClosest)) {
            edit().buildClosest = buildClosest;
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Builds an additional Closest-depth mip chain (~10.5 MiB @ 1080p).");
        }
    }

    if (input.hzbSupport.supported && ImGui::CollapsingHeader("Diagnostics")) {
        const std::uint32_t vpW = input.viewport.width > 0u ? input.viewport.width : 1u;
        const std::uint32_t vpH = input.viewport.height > 0u ? input.viewport.height : 1u;
        const std::uint32_t maxMip =
            std::max<std::uint32_t>(1u, computeViewportHzbMipCount(vpW, vpH)) - 1u;
        int mip = static_cast<int>(std::min<std::uint32_t>(cur().debugMipLevel, maxMip));
        if (ImGui::SliderInt("Debug Mip Level", &mip, 0, static_cast<int>(maxMip))) {
            edit().debugMipLevel = static_cast<std::uint32_t>(mip);
        }

        bool freezeCam = cur().freezeCullingCamera;
        if (ImGui::Checkbox("Freeze Culling Camera", &freezeCam)) {
            edit().freezeCullingCamera = freezeCam;
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip(
                "Lock culling frustum and HZB camera while roaming freely to inspect culled "
                "geometry.");
        }
        if (cur().usesTwoPass()) {
            bool freezeHist = cur().freezeHistory;
            if (ImGui::Checkbox("Freeze Occlusion History", &freezeHist)) {
                edit().freezeHistory = freezeHist;
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip(
                    "Diagnostic only: freeze previous-frame visibility buffer to observe retest "
                    "recovery.");
            }
        }

        // B-05: Inspected instance index entry supporting scenes with > 256 instances.
        const std::optional<std::uint32_t> curIdx = cur().inspectedInstanceIndex;
        int inspected = curIdx.has_value() ? static_cast<int>(*curIdx) : -1;
        const int maxInstanceIdx =
            input.instanceCount > 0u ? static_cast<int>(input.instanceCount - 1u) : -1;
        if (ImGui::InputInt("Inspected Instance (-1 None)", &inspected)) {
            if (inspected < 0 || input.instanceCount == 0u) {
                edit().inspectedInstanceIndex.reset();
            } else {
                const int clamped = std::clamp(inspected, 0, maxInstanceIdx);
                edit().inspectedInstanceIndex = static_cast<std::uint32_t>(clamped);
            }
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip(
                "Highlight a specific instance in Query Status / Mip Heatmap overlays (works "
                "beyond the 256-instance default overlay cap). Set -1 to disable.");
        }
        if (curIdx.has_value() && *curIdx >= input.instanceCount) {
            ImGui::TextColored(
                ImVec4(0.95F, 0.72F, 0.35F, 1.0F),
                "Inspected index %u exceeds current scene instance count (%u); ignored by shader.",
                *curIdx,
                input.instanceCount);
        }

        if (input.instanceCount > 256u) {
            ImGui::TextDisabled(
                "Overlay coverage: first 256 / %u instances (+ inspected instance).",
                input.instanceCount);
        } else {
            ImGui::TextDisabled(
                "Overlay coverage: all %u instances (cap: 256 + inspected).", input.instanceCount);
        }
    }

    ImGui::PopID();
}

void drawTransparencySettingsPage(
    EditorPanelContext& /*ctx*/, const EditorFrameInput& input, EditorFrameActions& actions) {
    ImGui::PushID("settings_transparency");

    const auto currentTrans =
        actions.requestedTransparencyMode.value_or(input.activeTransparencyMode);

    ImGui::SeparatorText("Transparency Technique");
    if (ImGui::RadioButton(
            "Sorted Alpha (Default)", currentTrans == render::TransparencyMode::SortedAlpha)) {
        if (currentTrans != render::TransparencyMode::SortedAlpha) {
            actions.requestedTransparencyMode = render::TransparencyMode::SortedAlpha;
        }
    }
    const bool oitDisabled = !input.oitSupport.supported;
    if (oitDisabled) {
        ImGui::BeginDisabled();
    }
    if (ImGui::RadioButton(
            "Weighted Blended OIT", currentTrans == render::TransparencyMode::WeightedBlendedOIT)) {
        if (currentTrans != render::TransparencyMode::WeightedBlendedOIT) {
            actions.requestedTransparencyMode = render::TransparencyMode::WeightedBlendedOIT;
        }
    }
    if (oitDisabled) {
        ImGui::EndDisabled();
        const std::string safeReason = sanitizeDisplayUtf8(
            input.oitSupport.reason.empty() ? "Device lacks OIT capability"
                                            : input.oitSupport.reason,
            160u);
        ImGui::TextColored(
            ImVec4(0.95F, 0.72F, 0.35F, 1.0F), "OIT Unavailable: %s", safeReason.c_str());
    }

    ImGui::SeparatorText("Pipeline & GPU Timing");
    if (currentTrans == render::TransparencyMode::WeightedBlendedOIT) {
        drawPipelineStageRow(
            "OIT Accumulate", true, input.gpuTimings.oitAccumMs, input.gpuTimings.available);
        drawPipelineStageRow(
            "OIT Composite", true, input.gpuTimings.oitCompositeMs, input.gpuTimings.available);
    } else {
        drawPipelineStageRow(
            "Transparent Forward",
            true,
            input.gpuTimings.transparentMs,
            input.gpuTimings.available);
    }
    ImGui::TextDisabled(
        "CPU Transparent: %u visible / %u total",
        input.cpuTimings.transparentDrawCount,
        input.cpuTimings.transparentInstanceCount);
    if (input.cpuTimings.transparentCullMs) {
        ImGui::TextDisabled("  CPU Cull: %.3f ms", *input.cpuTimings.transparentCullMs);
    }
    if (input.cpuTimings.transparentSortMs) {
        ImGui::TextDisabled("  CPU Sort: %.3f ms", *input.cpuTimings.transparentSortMs);
    }

    ImGui::PopID();
}

} // namespace ar::app
