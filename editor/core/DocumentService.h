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
    // Judges save eligibility solely from a current-revision FrameEditReceipt.
    // May commit active previews via commitPreviewsOnly(), but never advances pending async edits.
    std::expected<void, core::Error> save(
        CommandService& commands,
        CommandEnv& env,
        const FrameEditReceipt& receipt,
        const Save& writer) const {
        if (m_path.empty() || !writer) {
            return reject("No scene save destination");
        }
        const std::uint64_t activeGen = env.queries.activeSceneGeneration();
        if (receipt.sceneGeneration == 0u || receipt.sceneGeneration != activeGen ||
            receipt.sceneGeneration != commands.sceneGeneration()) {
            return reject("Save blocked: edit receipt is from a different scene generation");
        }
        if (receipt.editRevision != commands.editRevision()) {
            return reject("Save blocked: edit receipt is stale; flush current frame edits first");
        }
        if (receipt.anyFailed) {
            return reject("Save blocked: edit transaction failed; retry or cancel it");
        }
        // Pending async commands were already advanced once during this frame's flush.
        if (receipt.hasPendingCommands || commands.hasPendingCommands()) {
            return reject("An edit is still pending. Save again when it finishes.");
        }
        if (receipt.hasActivePreview || commands.hasActivePreview()) {
            const FrameEditReceipt committed = commands.commitPreviewsOnly(env);
            if (committed.anyFailed || committed.hasActivePreview || commands.hasActivePreview()) {
                return reject("Save blocked: edit transaction failed; retry or cancel it");
            }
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
