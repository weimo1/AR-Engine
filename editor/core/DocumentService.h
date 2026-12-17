#pragma once
#include "editor/core/CommandService.h"

namespace ar::app {
// Owns the active document path. Dirty/history stay in the single CommandService;
// this service decides whether persistence may observe that command state.
class DocumentService {
public:
    explicit DocumentService(std::filesystem::path path) : m_path(std::move(path)) {}
    const std::filesystem::path& path() const noexcept {
        return m_path;
    }
    using Save = std::function<std::expected<void, core::Error>(const std::filesystem::path&)>;
    std::expected<void, core::Error> save(
        CommandService& commands,
        CommandEnv& env,
        const Save& writer,
        bool earlierCommandFailed = false) const {
        if (m_path.empty() || !writer) {
            return reject("No scene save destination");
        }
        // EditorActions already flushed this frame. Never advance a pending import twice.
        if (commands.hasPendingCommands()) {
            return reject("An edit is still pending. Save again when it finishes.");
        }
        commands.requestCommitPreview();
        const auto result = commands.flush(env);
        if (earlierCommandFailed || result.anyFailed || commands.hasActivePreview()) {
            return reject("Save blocked: edit transaction failed; retry or cancel it");
        }
        auto written = writer(m_path);
        commands.onSaveResult(written.has_value());
        return written;
    }

private:
    static std::expected<void, core::Error> reject(std::string message) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState, core::ErrorStage::Output, std::move(message)});
    }
    std::filesystem::path m_path;
};
} // namespace ar::app
