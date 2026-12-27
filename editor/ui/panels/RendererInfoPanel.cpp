#include "editor/ui/panels/RendererInfoPanel.h"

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

void RendererInfoPanel::onDraw(
    EditorPanelContext& ctx, const EditorFrameInput& input, EditorFrameActions& /*actions*/) {
    if (!ctx.prefs.panels.rendererInfo) {
        return;
    }
    if (ImGui::Begin("Renderer Info", &ctx.prefs.panels.rendererInfo)) {
        const std::string safeDevice = sanitizeDisplayUtf8(input.deviceName, 128u);
        const std::string safeScene = sanitizeDisplayUtf8(input.sceneRef, 128u);
        ImGui::Text("Device: %s", safeDevice.c_str());
        ImGui::Text("Binding: %s", input.bindingPath.c_str());
        ImGui::Text("Scene: %s (%u instances)", safeScene.c_str(), input.instanceCount);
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

        const auto formatOptMs = [](const std::optional<double>& value) -> std::string {
            if (!value.has_value()) {
                return "N/A";
            }
            char buf[32]{};
            std::snprintf(buf, sizeof(buf), "%.3f ms", *value);
            return std::string(buf);
        };

        ImGui::SeparatorText("CPU / GPU Timings");
        ImGui::Text(
            "App Frame: %.2f ms (RHI %.2f | Rec+Sub+Pres %.2f)",
            input.appFrameMs,
            input.cpuTimings.totalCpuMs,
            input.cpuTimings.recordSubmitMs);
        if (input.cpuTimings.cullMs) {
            ImGui::Text("  CPU Cull: %.3f ms", *input.cpuTimings.cullMs);
        }
        if (input.cpuTimings.transparentInstanceCount > 0u) {
            const std::string cullStr = formatOptMs(input.cpuTimings.transparentCullMs);
            if (input.cpuTimings.transparentSortMs) {
                ImGui::Text(
                    "  Transp:   cull %s | sort %.3f ms (%u/%u vis)",
                    cullStr.c_str(),
                    *input.cpuTimings.transparentSortMs,
                    input.cpuTimings.transparentDrawCount,
                    input.cpuTimings.transparentInstanceCount);
            } else {
                ImGui::Text(
                    "  Transp:   cull %s | sort N/A (%u/%u vis)",
                    cullStr.c_str(),
                    input.cpuTimings.transparentDrawCount,
                    input.cpuTimings.transparentInstanceCount);
            }
        }
        if (input.frameProfile.available) {
            const std::string totalStr = formatOptMs(input.frameProfile.gpuTotalMs);
            if (input.frameProfile.presentedFrame.has_value()) {
                ImGui::Text(
                    "GPU Total (Sub #%llu / Pres #%llu): %s",
                    static_cast<unsigned long long>(input.frameProfile.submittedFrame),
                    static_cast<unsigned long long>(*input.frameProfile.presentedFrame),
                    totalStr.c_str());
            } else {
                ImGui::Text(
                    "GPU Total (Sub #%llu / Pres N/A): %s",
                    static_cast<unsigned long long>(input.frameProfile.submittedFrame),
                    totalStr.c_str());
            }
            if (input.frameProfile.droppedFrameCount > 0u) {
                ImGui::TextDisabled(
                    "  Telemetry evicted frames: %llu",
                    static_cast<unsigned long long>(input.frameProfile.droppedFrameCount));
            }
            for (const auto& pass : input.frameProfile.passes) {
                const std::string passMs = formatOptMs(pass.gpuMs);
                if (pass.occurrence > 0u) {
                    ImGui::Text(
                        "  %-20s #%u  %s", pass.label.c_str(), pass.occurrence, passMs.c_str());
                } else {
                    ImGui::Text("  %-22s %s", pass.label.c_str(), passMs.c_str());
                }
            }
        } else if (input.gpuTimings.available && input.gpuTimings.totalGpuMs) {
            ImGui::Text(
                "GPU Total (#%llu): %.3f ms",
                static_cast<unsigned long long>(input.gpuTimings.frameNumber),
                *input.gpuTimings.totalGpuMs);
            if (input.gpuTimings.shadowMs) {
                ImGui::Text("  Shadow:   %.3f ms", *input.gpuTimings.shadowMs);
                for (std::uint32_t ci = 0u; ci < 4u; ++ci) {
                    if (input.gpuTimings.shadowCascadeCullMs[ci] ||
                        input.gpuTimings.shadowCascadeDrawMs[ci]) {
                        ImGui::Text(
                            "    C%u: cull %.3f | draw %.3f ms",
                            ci,
                            input.gpuTimings.shadowCascadeCullMs[ci].value_or(0.0),
                            input.gpuTimings.shadowCascadeDrawMs[ci].value_or(0.0));
                    }
                }
            }
            if (input.gpuTimings.cullMs) {
                ImGui::Text("  Cull:     %.3f ms", *input.gpuTimings.cullMs);
            }
            if (input.gpuTimings.geometryMs) {
                ImGui::Text("  Geometry: %.3f ms", *input.gpuTimings.geometryMs);
            }
            if (input.gpuTimings.lightingMs) {
                ImGui::Text("  Lighting: %.3f ms", *input.gpuTimings.lightingMs);
            }
            if (input.gpuTimings.skyboxMs) {
                ImGui::Text("  Skybox:   %.3f ms", *input.gpuTimings.skyboxMs);
            }
            if (input.gpuTimings.transparentMs) {
                if (input.gpuTimings.oitAccumMs || input.gpuTimings.oitCompositeMs) {
                    const std::string accumStr = formatOptMs(input.gpuTimings.oitAccumMs);
                    const std::string compStr = formatOptMs(input.gpuTimings.oitCompositeMs);
                    ImGui::Text(
                        "  Transp:   %.3f ms (OIT %s + %s)",
                        *input.gpuTimings.transparentMs,
                        accumStr.c_str(),
                        compStr.c_str());
                } else {
                    ImGui::Text("  Transp:   %.3f ms", *input.gpuTimings.transparentMs);
                }
            }
            if (input.gpuTimings.displayMs) {
                ImGui::Text("  Display:  %.3f ms", *input.gpuTimings.displayMs);
            }
            if (input.gpuTimings.overlayMs) {
                ImGui::Text("  Overlay:  %.3f ms", *input.gpuTimings.overlayMs);
            }
        } else {
            const std::string& reason = !input.frameProfile.unavailableReason.empty()
                                            ? input.frameProfile.unavailableReason
                                            : input.gpuTimings.unavailableReason;
            ImGui::TextDisabled(
                "GPU: unavailable (%s)", reason.empty() ? "pending" : reason.c_str());
        }

        ImGui::PlotLines(
            "CPU ms",
            ctx.cpuHistory.data(),
            static_cast<int>(ctx.cpuHistory.size()),
            static_cast<int>(ctx.cpuHistoryOffset),
            nullptr,
            0.F,
            33.3F,
            ImVec2(0.F, 42.F));
        ImGui::PlotLines(
            "GPU ms",
            ctx.gpuHistory.data(),
            static_cast<int>(ctx.gpuHistory.size()),
            static_cast<int>(ctx.gpuHistoryOffset),
            nullptr,
            0.F,
            16.7F,
            ImVec2(0.F, 42.F));
    }
    ImGui::End();
}

} // namespace ar::app
