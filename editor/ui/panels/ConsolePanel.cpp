#include "editor/ui/panels/ConsolePanel.h"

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

ImVec4 colorForLogLevel(core::LogLevel level) noexcept {
    switch (level) {
    case core::LogLevel::Trace:
    case core::LogLevel::Debug:
        return ImVec4(0.62F, 0.66F, 0.72F, 1.00F);
    case core::LogLevel::Info:
        return ImVec4(0.88F, 0.91F, 0.95F, 1.00F);
    case core::LogLevel::Warning:
        return ImVec4(0.98F, 0.80F, 0.32F, 1.00F);
    case core::LogLevel::Error:
    case core::LogLevel::Critical:
        return ImVec4(0.98F, 0.42F, 0.42F, 1.00F);
    }
    return ImVec4(0.88F, 0.91F, 0.95F, 1.00F);
}

} // namespace

void ConsolePanel::onDraw(
    EditorPanelContext& ctx, const EditorFrameInput& /*input*/, EditorFrameActions& /*actions*/) {
    if (!ctx.prefs.panels.console) {
        return;
    }
    if (ImGui::Begin("Console", &ctx.prefs.panels.console)) {
        ImGui::Checkbox("Debug", &m_filter.showDebug);
        ImGui::SameLine();
        ImGui::Checkbox("Info", &m_filter.showInfo);
        ImGui::SameLine();
        ImGui::Checkbox("Warn", &m_filter.showWarning);
        ImGui::SameLine();
        ImGui::Checkbox("Error", &m_filter.showError);
        ImGui::SameLine();
        if (ImGui::SmallButton("Clear")) {
            ctx.console.clearView();
        }
        ImGui::SameLine();
        ImGui::SetNextItemWidth(180.F);
        if (ImGui::InputTextWithHint(
                "##console_filter", "Filter...", m_searchBuf.data(), m_searchBuf.size())) {
            m_filter.searchText = m_searchBuf.data();
        }
        ImGui::SameLine();
        ImGui::TextDisabled(
            "Total: %llu | Dropped: %llu",
            static_cast<unsigned long long>(ctx.console.totalRecorded()),
            static_cast<unsigned long long>(ctx.console.droppedCount()));

        ImGui::Separator();
        const auto visible = ctx.console.filtered(m_filter);
        if (ImGui::BeginChild(
                "ConsoleScroll",
                ImVec2(0.F, 0.F),
                ImGuiChildFlags_None,
                ImGuiWindowFlags_HorizontalScrollbar)) {
            ImGuiListClipper clipper;
            clipper.Begin(static_cast<int>(visible.size()));
            while (clipper.Step()) {
                for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
                    const auto& entry = *visible[static_cast<std::size_t>(row)];
                    const std::string safeMod = sanitizeDisplayUtf8(entry.module, 48u);
                    const std::string safeEvent = sanitizeDisplayUtf8(entry.eventId, 64u);
                    const std::string safeMsg = sanitizeDisplayUtf8(entry.message, 256u);
                    ImGui::TextColored(
                        colorForLogLevel(entry.level),
                        "#%llu [%s] [%s:%s] %s",
                        static_cast<unsigned long long>(entry.sequence),
                        core::toString(entry.level),
                        safeMod.c_str(),
                        safeEvent.c_str(),
                        safeMsg.c_str());
                }
            }
        }
        ImGui::EndChild();
    }
    ImGui::End();
}

} // namespace ar::app
