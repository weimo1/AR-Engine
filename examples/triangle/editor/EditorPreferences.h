#pragma once

#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "editor/EditorTypes.h"

namespace ar::app {

struct EditorPreferencesLoadResult {
    EditorPreferences preferences{};
    bool loadedFromFile = false;
    std::string warning;
};

struct LayoutIniLoadResult {
    std::optional<std::string> iniText;
    std::string warning;
};

// Loads editor_prefs.json. Missing files silently return factory defaults; malformed or unreadable
// files fall back to factory defaults with a human-readable warning and never throw.
[[nodiscard]] EditorPreferencesLoadResult loadEditorPreferences(const std::filesystem::path& path);

// Writes editor_prefs.json via a sibling temporary file and atomic rename so existing preferences
// remain intact if writing fails.
[[nodiscard]] std::expected<void, std::string>
saveEditorPreferences(const std::filesystem::path& path, const EditorPreferences& preferences);

// Validates and loads ImGui docking layout ini text. Corrupted or oversized files fall back to
// std::nullopt with a warning so EditorShell rebuilds the factory DockBuilder layout.
[[nodiscard]] LayoutIniLoadResult loadLayoutIni(const std::filesystem::path& path);

// Atomically persists ImGui docking layout ini text.
[[nodiscard]] std::expected<void, std::string>
saveLayoutIni(const std::filesystem::path& path, std::string_view iniText);

} // namespace ar::app
