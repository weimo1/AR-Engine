#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/CVar.h"
#include "render/View.h"

namespace ar::app {

enum class RenderConfigBaseline : std::uint8_t {
    Standard = 0u,
    Showcase = 1u,
};

enum class ConfigValueSource : std::uint8_t {
    FactoryDefault = 0u,
    SceneBaseline = 1u,
    ProjectIni = 2u,
    UserIni = 3u,
    SessionEdit = 4u,
};

[[nodiscard]] const char* configValueSourceLabel(ConfigValueSource source) noexcept;

struct RenderConfigKeyDescriptor {
    std::string_view key;
    std::string_view section;
    std::string_view description;
    bool isBool = false;
    bool isInt = false;
    bool isFloat = false;
    bool floatMinExclusive = false;
    bool hasMax = false;
    std::int32_t minInt = 0;
    std::int32_t maxInt = 0;
    float minFloat = 0.0F;
    float maxFloat = 0.0F;
};

inline constexpr std::size_t kRenderConfigKeyCount = 10u;

[[nodiscard]] const std::array<RenderConfigKeyDescriptor, kRenderConfigKeyCount>&
renderConfigKeyDescriptors() noexcept;

[[nodiscard]] render::PostProcessSettings
sceneBaselinePostProcess(RenderConfigBaseline baseline) noexcept;

struct ConfigIssue {
    std::filesystem::path file;
    std::size_t line = 0u;
    std::string key;
    std::string message;
};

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
    std::vector<ConfigIssue> warnings;
    std::vector<ConfigIssue> errors;
    bool projectIniLoaded = false;
    bool userIniLoaded = false;
    bool userIniCorrupted = false;
};

struct StagedRenderConfigEdit {
    render::PostProcessSettings candidate{};
    bool anyManagedChange = false;
    bool anyEffectiveValueChange = false;
    bool anySourceChange = false;

    enum class Kind : std::uint8_t {
        None = 0u,
        DiffPostProcess = 1u,
        ClearUserOverride = 2u,
        ResetToFactory = 3u,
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
    RenderConfigStore();
    ~RenderConfigStore() = default;

    RenderConfigStore(const RenderConfigStore&) = delete;
    RenderConfigStore& operator=(const RenderConfigStore&) = delete;
    RenderConfigStore(RenderConfigStore&&) noexcept = default;
    RenderConfigStore& operator=(RenderConfigStore&&) noexcept = default;

    // Reloads layered INI files for `baseline` without modifying any file on disk.
    // Preserves non-managed fields from `preserveUnmanaged` (e.g., toneMapMode / shaderLab).
    [[nodiscard]] RenderConfigLoadReport load(
        RenderConfigBaseline baseline,
        const std::filesystem::path& projectIniPath,
        const std::filesystem::path& userIniPath,
        const std::filesystem::path& defaultExportPath = {},
        const render::PostProcessSettings& preserveUnmanaged = {});

    // Builds and validates a candidate PostProcessSettings from a UI/session request without
    // mutating active store state. Commit only after RuntimeSession::setPostProcess succeeds.
    [[nodiscard]] std::expected<StagedRenderConfigEdit, std::string> stagePostProcessEdit(
        const render::PostProcessSettings& currentActive,
        const render::PostProcessSettings& requested) const;

    // Stages clearing the user/session override for `key` so it inherits from Project/Scene/Factory.
    [[nodiscard]] std::expected<StagedRenderConfigEdit, std::string> stageClearUserOverride(
        std::string_view key, const render::PostProcessSettings& currentActive) const;

    // Stages resetting `key` to its explicit factory default value.
    [[nodiscard]] std::expected<StagedRenderConfigEdit, std::string> stageResetToFactory(
        std::string_view key, const render::PostProcessSettings& currentActive) const;

    // Commits a previously staged edit after RuntimeSession accepted the candidate.
    void commitStagedEdit(const StagedRenderConfigEdit& staged);

    // Atomically persists current user overrides (preserving unknown keys from valid user.ini).
    // Refuses to overwrite if the loaded user.ini was corrupted.
    using AtomicReplaceFn = std::function<std::expected<void, std::string>(
        const std::filesystem::path& tempPath, const std::filesystem::path& targetPath)>;
    [[nodiscard]] std::expected<void, std::string>
    saveUserIni(const AtomicReplaceFn& replaceOverride = {});

    // Exports a deterministic, commented reference INI for `baseline`. Never read on startup.
    [[nodiscard]] std::expected<void, std::string>
    exportDefaultIni(const AtomicReplaceFn& replaceOverride = {}) const;

    [[nodiscard]] RenderConfigSnapshot snapshot() const;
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
    struct UnknownEntry {
        std::string section;
        std::string key;
        std::string rawLine;
    };

    [[nodiscard]] render::PostProcessSettings resolveWithMaps(
        const render::PostProcessSettings& preserveUnmanaged,
        const std::vector<std::pair<std::string, core::CVarValue>>& sessionOv,
        const std::vector<std::string>& sessionClr) const;
    [[nodiscard]] ConfigValueSource sourceForKey(
        std::string_view key,
        const std::vector<std::pair<std::string, core::CVarValue>>& sessionOv,
        const std::vector<std::string>& sessionClr) const noexcept;
    void syncRegistry(const render::PostProcessSettings& effective);

    core::CVarRegistry m_registry;
    RenderConfigBaseline m_baseline = RenderConfigBaseline::Standard;
    std::filesystem::path m_projectIniPath;
    std::filesystem::path m_userIniPath;
    std::filesystem::path m_defaultExportPath;
    std::vector<std::pair<std::string, core::CVarValue>> m_projectOverrides;
    std::vector<std::pair<std::string, core::CVarValue>> m_userOverrides;
    std::vector<UnknownEntry> m_userUnknownEntries;
    std::vector<std::pair<std::string, core::CVarValue>> m_sessionOverrides;
    std::vector<std::string> m_sessionClearedKeys;
    std::vector<ConfigIssue> m_warnings;
    std::vector<ConfigIssue> m_errors;
    bool m_userIniCorrupted = false;
    std::uint64_t m_effectiveRevision = 0u;
    render::PostProcessSettings m_lastCommittedManaged{};
};

} // namespace ar::app
