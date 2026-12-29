#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/CVar.h"
#include "editor/app/config/IniCodec.h"
#include "editor/app/config/RenderConfigSchema.h"
#include "render/View.h"

namespace ar::app {

struct RenderConfigKeySnapshot {
    std::string key;
    std::string section;
    ConfigValueSource source = ConfigValueSource::FactoryDefault;
    bool hasUserOverride = false;
    bool hasSessionChange = false;
};

struct RenderConfigSnapshot {
    RenderConfigBaseline baseline = RenderConfigBaseline::Standard;
    std::array<RenderConfigKeySnapshot, kRenderConfigKeyCount> keys{};
    bool hasUnsavedChanges = false;
    bool userIniCorrupted = false;
    std::uint64_t effectiveRevision = 0u;
    std::filesystem::path projectIniPath;
    std::filesystem::path userIniPath;
    std::filesystem::path defaultExportPath;
    std::vector<ConfigIssue> warnings;
    std::vector<ConfigIssue> errors;

    [[nodiscard]] const RenderConfigKeySnapshot* findKey(std::string_view key) const noexcept {
        for (const auto& entry : keys) {
            if (entry.key == key) {
                return &entry;
            }
        }
        return nullptr;
    }
};

struct RenderConfigLoadReport {
    render::PostProcessSettings resolved{};
    render::DirectionalShadowSettings resolvedShadow{};
    render::HzbSettings resolvedHzb{};
    std::vector<ConfigIssue> warnings;
    std::vector<ConfigIssue> errors;
    bool projectIniLoaded = false;
    bool userIniLoaded = false;
    bool userIniCorrupted = false;
};

struct StagedRenderConfigEdit {
    render::PostProcessSettings candidate{};
    render::DirectionalShadowSettings candidateShadow{};
    render::HzbSettings candidateHzb{};
    bool affectsPostProcess = false;
    bool affectsShadow = false;
    bool affectsHzb = false;
    bool anyManagedChange = false;
    bool anyEffectiveValueChange = false;
    bool anySourceChange = false;

    enum class Kind : std::uint8_t {
        None = 0u,
        DiffPostProcess = 1u,
        ClearUserOverride = 2u,
        ResetToFactory = 3u,
        DiffShadow = 4u,
        DiffHzb = 5u,
    };
    Kind kind = Kind::None;
    std::string targetKey;
    std::vector<std::pair<std::string, core::CVarValue>> changedValues;
};

// Explicitly owned, main-thread layered INI + CVar configuration store for rendering settings.
// Priority (low -> high):
//   FactoryDefault -> SceneBaseline -> ProjectIni -> UserIni -> SessionEdit.
// Rendering passes never query this store; they consume only the committed PostProcessSettings.
class RenderConfigStore {
public:
    using AtomicReplaceFn = IniAtomicReplaceFn;

    RenderConfigStore();
    ~RenderConfigStore() = default;

    RenderConfigStore(const RenderConfigStore&) = delete;
    RenderConfigStore& operator=(const RenderConfigStore&) = delete;
    RenderConfigStore(RenderConfigStore&&) noexcept = default;
    RenderConfigStore& operator=(RenderConfigStore&&) noexcept = default;

    [[nodiscard]] RenderConfigLoadReport load(
        RenderConfigBaseline baseline,
        const std::filesystem::path& projectIniPath,
        const std::filesystem::path& userIniPath,
        const std::filesystem::path& defaultExportPath = {},
        const render::PostProcessSettings& preserveUnmanaged = {},
        const render::DirectionalShadowSettings& preserveUnmanagedShadow = {},
        const render::HzbSettings& preserveUnmanagedHzb = {});

    [[nodiscard]] std::expected<StagedRenderConfigEdit, std::string> stagePostProcessEdit(
        const render::PostProcessSettings& currentActive,
        const render::PostProcessSettings& requested) const;

    [[nodiscard]] std::expected<StagedRenderConfigEdit, std::string> stageShadowEdit(
        const render::DirectionalShadowSettings& currentActive,
        const render::DirectionalShadowSettings& requested) const;

    [[nodiscard]] std::expected<StagedRenderConfigEdit, std::string> stageHzbEdit(
        const render::HzbSettings& currentActive, const render::HzbSettings& requested) const;

    [[nodiscard]] std::expected<StagedRenderConfigEdit, std::string> stageClearUserOverride(
        std::string_view key,
        const render::PostProcessSettings& currentActive,
        const render::DirectionalShadowSettings& currentActiveShadow = {},
        const render::HzbSettings& currentActiveHzb = {}) const;

    [[nodiscard]] std::expected<StagedRenderConfigEdit, std::string> stageResetToFactory(
        std::string_view key,
        const render::PostProcessSettings& currentActive,
        const render::DirectionalShadowSettings& currentActiveShadow = {},
        const render::HzbSettings& currentActiveHzb = {}) const;

    void commitStagedEdit(const StagedRenderConfigEdit& staged);

    [[nodiscard]] std::expected<void, std::string>
    saveUserIni(const AtomicReplaceFn& replaceOverride = {});

    [[nodiscard]] std::expected<void, std::string>
    exportDefaultIni(const AtomicReplaceFn& replaceOverride = {}) const;

    // Borrowed read-only cached snapshot rebuilt only on load/commit/save.
    // Valid until the next mutating call on this store or store destruction.
    [[nodiscard]] const RenderConfigSnapshot& snapshot() const noexcept {
        return m_cachedSnapshot;
    }
    [[nodiscard]] const core::CVarRegistry& registry() const noexcept {
        return m_registry;
    }
    [[nodiscard]] bool hasUnsavedChanges() const noexcept {
        return !m_sessionOverrides.empty() || !m_sessionClearedKeys.empty();
    }
    [[nodiscard]] bool isUserIniCorrupted() const noexcept {
        return m_userIniCorrupted;
    }
    [[nodiscard]] std::uint64_t effectiveRevision() const noexcept {
        return m_effectiveRevision;
    }

private:
    [[nodiscard]] render::PostProcessSettings resolveWithMaps(
        const render::PostProcessSettings& preserveUnmanaged,
        const std::vector<std::pair<std::string, core::CVarValue>>& sessionOv,
        const std::vector<std::string>& sessionClr) const;
    [[nodiscard]] render::DirectionalShadowSettings resolveShadowWithMaps(
        const render::DirectionalShadowSettings& preserveUnmanaged,
        const std::vector<std::pair<std::string, core::CVarValue>>& sessionOv,
        const std::vector<std::string>& sessionClr) const;
    [[nodiscard]] render::HzbSettings resolveHzbWithMaps(
        const render::HzbSettings& preserveUnmanaged,
        const std::vector<std::pair<std::string, core::CVarValue>>& sessionOv,
        const std::vector<std::string>& sessionClr) const;
    [[nodiscard]] ConfigValueSource sourceForKey(
        std::string_view key,
        const std::vector<std::pair<std::string, core::CVarValue>>& sessionOv,
        const std::vector<std::string>& sessionClr) const noexcept;
    void syncRegistry(
        const render::PostProcessSettings& effective,
        const render::DirectionalShadowSettings& effectiveShadow,
        const render::HzbSettings& effectiveHzb);
    void rebuildCachedSnapshot();

    core::CVarRegistry m_registry;
    RenderConfigBaseline m_baseline = RenderConfigBaseline::Standard;
    std::filesystem::path m_projectIniPath;
    std::filesystem::path m_userIniPath;
    std::filesystem::path m_defaultExportPath;
    std::vector<std::pair<std::string, core::CVarValue>> m_projectOverrides;
    std::vector<std::pair<std::string, core::CVarValue>> m_userOverrides;
    std::vector<UnknownIniEntry> m_userUnknownEntries;
    std::vector<std::pair<std::string, core::CVarValue>> m_sessionOverrides;
    std::vector<std::string> m_sessionClearedKeys;
    std::vector<ConfigIssue> m_warnings;
    std::vector<ConfigIssue> m_errors;
    bool m_userIniCorrupted = false;
    std::uint64_t m_effectiveRevision = 0u;
    render::PostProcessSettings m_lastCommittedManaged{};
    render::DirectionalShadowSettings m_lastCommittedShadow{};
    render::HzbSettings m_lastCommittedHzb{};
    RenderConfigSnapshot m_cachedSnapshot{};
};

} // namespace ar::app
