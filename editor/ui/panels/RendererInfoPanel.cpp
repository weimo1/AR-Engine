#include "editor/ui/panels/RendererInfoPanel.h"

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

        ImGui::SeparatorText("CPU / GPU Timings");
        ImGui::Text(
            "App Frame: %.2f ms (RHI %.2f | Submit %.2f)",
            input.appFrameMs,
            input.cpuTimings.totalCpuMs,
            input.cpuTimings.recordSubmitMs);
        if (input.cpuTimings.cullMs) {
            ImGui::Text("  CPU Cull: %.3f ms", *input.cpuTimings.cullMs);
        }
        if (input.cpuTimings.transparentInstanceCount > 0u) {
            if (input.cpuTimings.transparentSortMs) {
                ImGui::Text(
                    "  Transp:   cull %.3f | sort %.3f ms (%u/%u vis)",
                    input.cpuTimings.transparentCullMs.value_or(0.0),
                    *input.cpuTimings.transparentSortMs,
                    input.cpuTimings.transparentDrawCount,
                    input.cpuTimings.transparentInstanceCount);
            } else {
                ImGui::Text(
                    "  Transp:   cull %.3f | sort skipped (%u/%u vis)",
                    input.cpuTimings.transparentCullMs.value_or(0.0),
                    input.cpuTimings.transparentDrawCount,
                    input.cpuTimings.transparentInstanceCount);
            }
        }
        if (input.gpuTimings.available && input.gpuTimings.totalGpuMs) {
            ImGui::Text(
                "GPU Total (#%llu): %.3f ms",
                static_cast<unsigned long long>(input.gpuTimings.frameNumber),
                *input.gpuTimings.totalGpuMs);
            if (input.gpuTimings.shadowMs) {
                ImGui::Text("  Shadow:   %.3f ms", *input.gpuTimings.shadowMs);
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
                    ImGui::Text(
                        "  Transp:   %.3f ms (OIT %.3f + %.3f)",
                        *input.gpuTimings.transparentMs,
                        input.gpuTimings.oitAccumMs.value_or(0.0),
                        input.gpuTimings.oitCompositeMs.value_or(0.0));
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
            ImGui::TextDisabled(
                "GPU: unavailable (%s)",
                input.gpuTimings.unavailableReason.empty()
                    ? "pending"
                    : input.gpuTimings.unavailableReason.c_str());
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
