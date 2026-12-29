#include "editor/ui/panels/RendererInfoPanel.h"

#include "editor/ui/settings/SettingsCommon.h"
#include "editor/ui/viewport/ViewModeCatalog.h"

#include <cmath>
#include <cstdio>
#include <optional>
#include <string>

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4100 4127 4244 4324 4458 4505)
#endif
#include <imgui.h>
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

namespace ar::app {
namespace {

const char* occlusionModeLabel(render::OcclusionCullingMode mode) noexcept {
    switch (mode) {
    case render::OcclusionCullingMode::FrustumOnly:
        return "Frustum Only";
    case render::OcclusionCullingMode::DepthPrepass:
        return "Depth Prepass";
    case render::OcclusionCullingMode::HzbCurrentFrame:
        return "HZB Current Frame";
    case render::OcclusionCullingMode::HzbTwoPass:
        return "HZB Two Pass";
    }
    return "Frustum Only";
}

const char* shadowModeLabel(render::DirectionalShadowMode mode) noexcept {
    switch (mode) {
    case render::DirectionalShadowMode::Off:
        return "Off";
    case render::DirectionalShadowMode::Single:
        return "Single (1 Layer)";
    case render::DirectionalShadowMode::Csm:
        return "4-Cascade CSM";
    }
    return "Off";
}

const char* aaModeLabel(render::AntiAliasingMode mode) noexcept {
    switch (mode) {
    case render::AntiAliasingMode::Off:
        return "Off";
    case render::AntiAliasingMode::Fxaa:
        return "FXAA";
    case render::AntiAliasingMode::Taa:
        return "Native TAA";
    }
    return "Off";
}

void drawSectionJumpLink(EditorPanelContext& ctx, EffectPageId page, const char* idSuffix) {
    ImGui::SameLine();
    char btn[64]{};
    std::snprintf(btn, sizeof(btn), "Settings >##ri_jump_%s", idSuffix);
    if (ImGui::SmallButton(btn)) {
        ctx.renderNav.openPage(page, ctx.prefs.panels);
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Open %s in Render Settings", effectPageTitle(page));
    }
}

void drawClickablePassRow(
    EditorPanelContext& ctx,
    const std::string& label,
    const std::string& timingText,
    std::optional<EffectPageId> targetPage,
    std::size_t rowIndex) {
    char rowBuf[192]{};
    if (targetPage.has_value()) {
        std::snprintf(
            rowBuf,
            sizeof(rowBuf),
            "%-26s %10s   [%s]##ri_pass_%zu",
            label.c_str(),
            timingText.c_str(),
            effectPageTitle(*targetPage),
            rowIndex);
        if (ImGui::Selectable(rowBuf, false)) {
            ctx.renderNav.openPage(*targetPage, ctx.prefs.panels);
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Click to open %s settings", effectPageTitle(*targetPage));
        }
    } else {
        ImGui::Text("  %-26s %10s", label.c_str(), timingText.c_str());
    }
}

} // namespace

void RendererInfoPanel::onDraw(
    EditorPanelContext& ctx, const EditorFrameInput& input, EditorFrameActions& /*actions*/) {
    if (!ctx.prefs.panels.rendererInfo) {
        return;
    }
    if (ImGui::Begin("Renderer Info", &ctx.prefs.panels.rendererInfo)) {
        // 1. Device / Backend
        if (ImGui::CollapsingHeader("Device & Backend", ImGuiTreeNodeFlags_DefaultOpen)) {
            const std::string safeDevice = sanitizeDisplayUtf8(input.deviceName, 128u);
            const std::string safeScene = sanitizeDisplayUtf8(input.sceneRef, 128u);
            ImGui::Text("Device:    %s", safeDevice.c_str());
            ImGui::Text("Backend:   %s", input.bindingPath.c_str());
            ImGui::Text("Scene:     %s (%u instances)", safeScene.c_str(), input.instanceCount);
            ImGui::Text(
                "Swapchain: %d x %d",
                input.windowInput.framebufferSize.width,
                input.windowInput.framebufferSize.height);
            if (input.viewport.available) {
                ImGui::Text(
                    "Viewport:  %u x %u (gen %llu)",
                    input.viewport.width,
                    input.viewport.height,
                    static_cast<unsigned long long>(input.viewport.generation));
            } else {
                ImGui::TextDisabled("Viewport:  inactive / collapsed");
            }
        }

        // 2. Frame Summary
        if (ImGui::CollapsingHeader("Frame Summary", ImGuiTreeNodeFlags_DefaultOpen)) {
            const double fps =
                ctx.smoothedFrameSeconds > 1e-5
                    ? (1.0 / ctx.smoothedFrameSeconds)
                    : (input.deltaSeconds > 1e-5F ? (1.0 / static_cast<double>(input.deltaSeconds))
                                                  : 0.0);
            ImGui::Text("FPS: %.1f  |  App Frame: %.2f ms", fps, input.appFrameMs);
            ImGui::TextDisabled(
                "CPU RHI: %.2f ms (Rec+Sub+Pres %.2f ms)",
                input.cpuTimings.totalCpuMs,
                input.cpuTimings.recordSubmitMs);
            if (input.cpuTimings.cullMs) {
                ImGui::TextDisabled("  CPU Cull: %.3f ms", *input.cpuTimings.cullMs);
            }
            if (input.cpuTimings.transparentInstanceCount > 0u) {
                const std::string cullStr =
                    formatOptionalGpuMs(input.cpuTimings.transparentCullMs, true, "n/a");
                const std::string sortStr =
                    formatOptionalGpuMs(input.cpuTimings.transparentSortMs, true, "n/a");
                ImGui::TextDisabled(
                    "  Transparent CPU: cull %s | sort %s (%u/%u vis)",
                    cullStr.c_str(),
                    sortStr.c_str(),
                    input.cpuTimings.transparentDrawCount,
                    input.cpuTimings.transparentInstanceCount);
            }

            if (input.frameProfile.available) {
                const std::string totalStr =
                    formatOptionalGpuMs(input.frameProfile.gpuTotalMs, true, "waiting");
                if (input.frameProfile.presentedFrame.has_value()) {
                    ImGui::Text(
                        "GPU Total (Sub #%llu / Pres #%llu): %s",
                        static_cast<unsigned long long>(input.frameProfile.submittedFrame),
                        static_cast<unsigned long long>(*input.frameProfile.presentedFrame),
                        totalStr.c_str());
                } else {
                    ImGui::Text(
                        "GPU Total (Sub #%llu / Pres pending): %s",
                        static_cast<unsigned long long>(input.frameProfile.submittedFrame),
                        totalStr.c_str());
                }
                if (input.frameProfile.droppedFrameCount > 0u) {
                    ImGui::TextDisabled(
                        "  Telemetry evicted frames: %llu",
                        static_cast<unsigned long long>(input.frameProfile.droppedFrameCount));
                }
            } else if (input.gpuTimings.available && input.gpuTimings.totalGpuMs) {
                ImGui::Text(
                    "GPU Total (Frame #%llu): %.3f ms",
                    static_cast<unsigned long long>(input.gpuTimings.frameNumber),
                    *input.gpuTimings.totalGpuMs);
            } else {
                const std::string& reason = !input.frameProfile.unavailableReason.empty()
                                                ? input.frameProfile.unavailableReason
                                                : input.gpuTimings.unavailableReason;
                ImGui::TextDisabled(
                    "GPU Total: %s",
                    reason.empty() ? "waiting for completed frame" : reason.c_str());
            }

            ImGui::PlotLines(
                "CPU ms",
                ctx.cpuHistory.data(),
                static_cast<int>(ctx.cpuHistory.size()),
                static_cast<int>(ctx.cpuHistoryOffset),
                nullptr,
                0.F,
                33.3F,
                ImVec2(0.F, 38.F));
            ImGui::PlotLines(
                "GPU ms",
                ctx.gpuHistory.data(),
                static_cast<int>(ctx.gpuHistory.size()),
                static_cast<int>(ctx.gpuHistoryOffset),
                nullptr,
                0.F,
                16.7F,
                ImVec2(0.F, 38.F));
        }

        // 3. GPU Pass Timings (clickable jump to owning effect settings page)
        if (ImGui::CollapsingHeader("GPU Pass Timings", ImGuiTreeNodeFlags_DefaultOpen)) {
            if (input.frameProfile.available && !input.frameProfile.passes.empty()) {
                ImGui::TextDisabled(
                    "Submitted Frame #%llu (click linked pass to open effect settings)",
                    static_cast<unsigned long long>(input.frameProfile.submittedFrame));
                std::size_t idx = 0u;
                for (const auto& pass : input.frameProfile.passes) {
                    std::string label = pass.label;
                    if (pass.occurrence > 0u) {
                        label += " #" + std::to_string(pass.occurrence);
                    }
                    const std::string msStr = formatOptionalGpuMs(pass.gpuMs, true, "waiting");
                    drawClickablePassRow(
                        ctx, label, msStr, effectPageForPassLabel(pass.label), idx++);
                }
            } else if (input.gpuTimings.available) {
                ImGui::TextDisabled(
                    "Completed GPU Frame #%llu (click linked pass to open settings)",
                    static_cast<unsigned long long>(input.gpuTimings.frameNumber));
                std::size_t idx = 0u;
                const auto showBucket = [&](const char* name,
                                            const std::optional<double>& val,
                                            std::optional<EffectPageId> page) {
                    if (!val.has_value()) {
                        return;
                    }
                    drawClickablePassRow(
                        ctx, name, formatOptionalGpuMs(val, true, "waiting"), page, idx++);
                };
                showBucket("Shadow", input.gpuTimings.shadowMs, EffectPageId::Shadows);
                showBucket("Frustum Cull", input.gpuTimings.cullMs, EffectPageId::Visibility);
                showBucket(
                    "Depth Prepass", input.gpuTimings.depthPrepassMs, EffectPageId::Visibility);
                showBucket("HZB Build", input.gpuTimings.hzbBuildMs, EffectPageId::Visibility);
                showBucket(
                    "Occlusion Cull", input.gpuTimings.occlusionCullMs, EffectPageId::Visibility);
                showBucket(
                    "Two-Pass Retest",
                    input.gpuTimings.occlusionRetestMs,
                    EffectPageId::Visibility);
                showBucket("GBuffer Geometry", input.gpuTimings.geometryMs, std::nullopt);
                showBucket(
                    "Deferred Lighting", input.gpuTimings.lightingMs, EffectPageId::SunAndSky);
                showBucket(
                    "GTAO Total", input.gpuTimings.gtaoTotalMs, EffectPageId::AmbientOcclusion);
                showBucket("Skybox", input.gpuTimings.skyboxMs, EffectPageId::SunAndSky);
                showBucket(
                    "Transparency", input.gpuTimings.transparentMs, EffectPageId::Transparency);
                showBucket("TAA Resolve", input.gpuTimings.taaMs, EffectPageId::AntiAliasing);
                showBucket("Bloom", input.gpuTimings.bloomMs, EffectPageId::Bloom);
                showBucket("Adaptive Sharpen", input.gpuTimings.sharpenMs, EffectPageId::Sharpen);
                showBucket("FXAA", input.gpuTimings.fxaaMs, EffectPageId::AntiAliasing);
                showBucket(
                    "Display / ToneMap",
                    input.gpuTimings.displayMs,
                    EffectPageId::ColorAndExposure);
                showBucket("Overlay UI", input.gpuTimings.overlayMs, std::nullopt);
                if (idx == 0u) {
                    ImGui::TextDisabled("Waiting for per-pass GPU timestamps...");
                }
            } else {
                const std::string& reason = !input.frameProfile.unavailableReason.empty()
                                                ? input.frameProfile.unavailableReason
                                                : input.gpuTimings.unavailableReason;
                ImGui::TextDisabled(
                    "GPU timestamps unavailable (%s)", reason.empty() ? "pending" : reason.c_str());
            }
        }

        // 4. Visibility Statistics
        if (ImGui::CollapsingHeader("Visibility Statistics", ImGuiTreeNodeFlags_DefaultOpen)) {
            ImGui::Text("Mode: %s", occlusionModeLabel(input.activeHzbSettings.cullingMode));
            drawSectionJumpLink(ctx, EffectPageId::Visibility, "vis");

            if (input.gpuTimings.frustumVisible.has_value()) {
                const bool modeMatches =
                    !input.gpuTimings.sampledOcclusionMode.has_value() ||
                    (*input.gpuTimings.sampledOcclusionMode ==
                     static_cast<std::uint8_t>(input.activeHzbSettings.cullingMode));
                const char* sampledModeText = input.gpuTimings.sampledOcclusionMode.has_value()
                                                  ? occlusionModeLabel(
                                                        static_cast<render::OcclusionCullingMode>(
                                                            *input.gpuTimings.sampledOcclusionMode))
                                                  : "current";
                ImGui::TextDisabled(
                    "Async GPU Frame #%llu (%s%s)",
                    static_cast<unsigned long long>(input.gpuTimings.frameNumber),
                    sampledModeText,
                    modeMatches ? "" : ", pending mode switch");
                ImGui::Text(
                    "Total: %u | Frustum: %u | Culled: %u | Conservative: %u",
                    input.gpuTimings.totalInstances.value_or(input.instanceCount),
                    *input.gpuTimings.frustumVisible,
                    input.gpuTimings.occlusionCulled.value_or(0u),
                    input.gpuTimings.conservativeVisible.value_or(0u));
                ImGui::Text(
                    "Main: %u | Retested: %u | Recovered: %u | Final: %u",
                    input.gpuTimings.mainVisible.value_or(0u),
                    input.gpuTimings.retested.value_or(0u),
                    input.gpuTimings.recovered.value_or(0u),
                    input.gpuTimings.finalVisible.value_or(0u));
            } else if (input.gpuTimings.visibleCount.has_value()) {
                ImGui::Text(
                    "Visible: %u | Draws: %u%s",
                    *input.gpuTimings.visibleCount,
                    input.gpuTimings.drawCount.value_or(0u),
                    input.gpuTimings.overflowed ? " [OVERFLOW]" : "");
            } else {
                ImGui::TextDisabled("Visibility counters: waiting for async GPU frame");
            }
            if (input.gpuTimings.triangleCount.has_value()) {
                ImGui::Text(
                    "Scene Triangles: %llu",
                    static_cast<unsigned long long>(*input.gpuTimings.triangleCount));
            }
        }

        // 5. Shadows
        if (ImGui::CollapsingHeader("Shadows")) {
            const auto& sh = input.activeShadowSettings;
            const char* splitLabel = (sh.mode == render::DirectionalShadowMode::Csm)
                                         ? (sh.usesAdaptiveRange() ? "AdaptiveRange" : "Fixed")
                                         : "n/a";
            ImGui::Text(
                "Mode: %s (%s) | Resolution: %ux%u",
                shadowModeLabel(sh.mode),
                splitLabel,
                sh.resolution,
                sh.resolution);
            drawSectionJumpLink(ctx, EffectPageId::Shadows, "sh");
            if (sh.mode != render::DirectionalShadowMode::Off && input.activeLight.castShadows) {
                if (sh.usesAdaptiveRange()) {
                    const std::string drStr = formatOptionalGpuMs(
                        input.gpuTimings.sdsmDepthRangeMs, input.gpuTimings.available);
                    const std::string prepStr = formatOptionalGpuMs(
                        input.gpuTimings.sdsmCascadePrepareMs, input.gpuTimings.available);
                    ImGui::Text(
                        "SceneDepthRange: %s | CascadePrepare: %s", drStr.c_str(), prepStr.c_str());
                    if (input.gpuTimings.sdsmStats.has_value()) {
                        const auto& st = *input.gpuTimings.sdsmStats;
                        ImGui::TextDisabled(
                            "  Effective Range: [%.2f, %.2f] m (Raw [%.2f, %.2f] m, %u px)",
                            st.effectiveNear,
                            st.effectiveFar,
                            st.rawNear,
                            st.rawFar,
                            st.validPixelCount);
                    } else {
                        ImGui::TextDisabled("  Effective Range: waiting for async GPU frame");
                    }
                }
                const std::string totalStr =
                    formatOptionalGpuMs(input.gpuTimings.shadowMs, input.gpuTimings.available);
                const std::string lightStr =
                    formatOptionalGpuMs(input.gpuTimings.lightingMs, input.gpuTimings.available);
                ImGui::Text(
                    "ShadowDepth Total: %s | Lighting (Shadow Sampling): %s",
                    totalStr.c_str(),
                    lightStr.c_str());
                if (sh.mode == render::DirectionalShadowMode::Csm) {
                    for (std::uint32_t ci = 0u; ci < 4u; ++ci) {
                        const std::string cullStr = formatOptionalGpuMs(
                            input.gpuTimings.shadowCascadeCullMs[ci], input.gpuTimings.available);
                        const std::string drawStr = formatOptionalGpuMs(
                            input.gpuTimings.shadowCascadeDrawMs[ci], input.gpuTimings.available);
                        ImGui::TextDisabled(
                            "  Cascade %u: cull %s | draw %s",
                            ci + 1u,
                            cullStr.c_str(),
                            drawStr.c_str());
                    }
                }
            } else {
                ImGui::TextDisabled("Directional shadows inactive.");
            }
        }

        // 6. Temporal Rendering
        if (ImGui::CollapsingHeader("Temporal Rendering")) {
            ImGui::Text(
                "AA: %s | Temporal GTAO: %s",
                aaModeLabel(input.activePostProcess.resolvedAntiAliasingMode()),
                (input.activePostProcess.gtao.enabled &&
                 input.activePostProcess.gtao.temporalEnabled)
                    ? "On"
                    : "Off");
            drawSectionJumpLink(ctx, EffectPageId::AntiAliasing, "taa");
            const auto& hs = input.mainViewHistoryStats;
            if (hs.exists) {
                ImGui::Text(
                    "History: %s | Age: %llu | AO Age: %llu",
                    hs.hasValidHistory ? "Valid" : "Invalid/Reset",
                    static_cast<unsigned long long>(hs.historyAge),
                    static_cast<unsigned long long>(hs.aoHistoryAge));
                ImGui::TextDisabled(
                    "Jitter Phase: %u | AO Phase: %u | Readable: C:%d D:%d AO:%d",
                    hs.nextJitterPhase,
                    hs.nextAoPhase,
                    hs.hasReadableColorHistory ? 1 : 0,
                    hs.hasReadableDepthHistory ? 1 : 0,
                    hs.hasReadableAoHistory ? 1 : 0);
            } else {
                ImGui::TextDisabled("Temporal history inactive (zero history VRAM allocated).");
            }
        }

        // 7. Memory (Available Estimates)
        if (ImGui::CollapsingHeader("Memory (Estimates)")) {
            const auto& sh = input.activeShadowSettings;
            const std::uint32_t shLayers =
                (sh.mode == render::DirectionalShadowMode::Csm)
                    ? sh.cascadeCount
                    : (sh.mode == render::DirectionalShadowMode::Single ? 1u : 0u);
            const double shadowMiB = static_cast<double>(sh.resolution) *
                                     static_cast<double>(sh.resolution) * 4.0 *
                                     static_cast<double>(shLayers) / (1024.0 * 1024.0);
            const double hzbMiB =
                static_cast<double>(input.gpuTimings.additionalHzbMemoryBytes) / (1024.0 * 1024.0);
            const auto& hs = input.mainViewHistoryStats;
            const double histColorMiB =
                static_cast<double>(hs.colorHistoryVramBytes) / (1024.0 * 1024.0);
            const double histDepthMiB =
                static_cast<double>(hs.depthHistoryVramBytes) / (1024.0 * 1024.0);
            const double histAoMiB = static_cast<double>(hs.aoHistoryVramBytes) / (1024.0 * 1024.0);
            const double histTotMiB =
                static_cast<double>(hs.estimatedVramBytes) / (1024.0 * 1024.0);

            ImGui::Text("Shadow Maps:       %.2f MiB (logical)", shadowMiB);
            if (input.gpuTimings.additionalSdsmMemoryBytes > 0u) {
                const double sdsmKiB =
                    static_cast<double>(input.gpuTimings.additionalSdsmMemoryBytes) / 1024.0;
                ImGui::Text("Adaptive SDSM:     %.2f KiB (buffers + history)", sdsmKiB);
            }
            ImGui::Text("Estimated HZB:     %.2f MiB (logical)", hzbMiB);
            ImGui::Text(
                "Temporal History:  %.2f MiB (Color %.2f | Depth %.2f | AO %.2f)",
                histTotMiB,
                histColorMiB,
                histDepthMiB,
                histAoMiB);
            if (input.activeTransparencyMode == render::TransparencyMode::WeightedBlendedOIT &&
                input.viewport.available && input.viewport.width > 0u &&
                input.viewport.height > 0u) {
                const double oitMiB = static_cast<double>(input.viewport.width) *
                                      static_cast<double>(input.viewport.height) * 10.0 /
                                      (1024.0 * 1024.0);
                ImGui::Text("OIT Transient:     %.2f MiB", oitMiB);
            }
        }
    }
    ImGui::End();
}

} // namespace ar::app
