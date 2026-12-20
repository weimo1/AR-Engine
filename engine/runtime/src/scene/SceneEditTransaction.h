#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <utility>
#include <vector>

#include "scene/StaticSceneState.h"

namespace ar::runtime {

// Unified RAII transaction for incremental edits on StaticSceneSession::State.
// Centralizes re-entrancy/generation validation, LIFO rollback on failure, change extraction,
// PrepareRender confirmation, and revision/outline updates. Never clears unrelated pending scene
// changes during rollback or metadata-only commits.
class StaticSceneSession::State::EditTransaction {
public:
    struct PublishOptions {
        std::optional<std::uint32_t> changedMaterial{};
        bool rebuildOutline = false;
        bool bumpRevisionWhenUnchanged = false;
    };

    [[nodiscard]] static std::expected<EditTransaction, StaticSceneError> begin(
        State& state,
        std::optional<std::uint64_t> expectedGeneration = std::nullopt,
        const char* staleGenerationMessage = "stale sceneGeneration in edit request");

    ~EditTransaction() noexcept;

    EditTransaction(const EditTransaction&) = delete;
    EditTransaction& operator=(const EditTransaction&) = delete;
    EditTransaction(EditTransaction&& other) noexcept;
    EditTransaction& operator=(EditTransaction&&) = delete;

    [[nodiscard]] State& state() noexcept {
        return *m_state;
    }
    [[nodiscard]] Active& active() noexcept {
        return *m_state->active;
    }
    [[nodiscard]] const std::filesystem::path& source() const noexcept {
        return m_state->active->source;
    }

    // Registers a rollback action executed in reverse registration order if this transaction exits
    // without calling publish(), commitMetadataOnly(), or commitAlreadyPublished().
    // Callers should register rollback before mutating authoritative state and keep rollback paths
    // free of unnecessary allocations; ~EditTransaction catches any unexpected exception so a
    // failed rollback never triggers std::terminate.
    void onRollback(std::move_only_function<void()> rollbackFn);
    void reserveRollbacks(std::size_t count);

    // Extracts scene changes (with optional changedMaterial fan-out), calls prepareRender via
    // confirmPublication, updates active->input and revisions, and disarms rollback on success.
    // Optional beforeAccept callback runs after extractChanges() succeeds and before accept()
    // publishes (used e.g. to capture an undo snapshot before publication).
    [[nodiscard]] std::expected<bool, StaticSceneError> publish(
        const PrepareRender& prepareRender,
        PublishOptions options = {},
        const std::function<std::expected<void, StaticSceneError>()>& beforeAccept = {});

    // Commits a metadata-only edit (e.g. renameNode). Acknowledges the scene change batch ONLY
    // when every pending entry is a pure Name change, preserving any unrelated pending render
    // changes left by an earlier failed edit.
    void commitMetadataOnly(bool rebuildOutline);

    // Disarms rollback and advances revisions after a custom pre-prepared structural publication
    // (e.g. removeNode subtree deletion), never acknowledging unrelated pending scene changes.
    void commitAlreadyPublished(bool rebuildOutline);

private:
    explicit EditTransaction(State& state);

    void advanceRevisions(bool rebuildOutline);

    State* m_state = nullptr;
    std::vector<std::move_only_function<void()>> m_rollbacks;
    bool m_committed = false;
};

} // namespace ar::runtime
