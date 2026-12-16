#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace ar::app {

struct AppPaths {
    std::filesystem::path shaders;
    std::filesystem::path content;
    std::filesystem::path presets;
    std::filesystem::path output;
    std::filesystem::path config;

    bool operator==(const AppPaths&) const = default;
};

enum class StartupDisplayMode : std::uint8_t {
    EditorWorkbench = 0u,
    PureViewport = 1u,
    DirectAutomated = 2u,
};

// Minimal launch options for ar_engine. Interactive desktop startup requires zero arguments and
// opens the built-in showroom in the dockable editor workbench (or pure viewport with
// --pure-viewport).
struct LaunchOptions {
    bool descriptorHeap = false;
    bool visible = true;
    bool pureViewport = false;
    std::optional<std::uint32_t> frames;
    std::filesystem::path scene;
    std::filesystem::path assetRoot;
    std::optional<std::filesystem::path> screenshot;
    std::optional<std::filesystem::path> gbufferProbes;
    std::optional<std::filesystem::path> benchmarkSpec;
    std::filesystem::path output;
};

[[nodiscard]] std::expected<AppPaths, std::string> resolveAppPaths(
    const std::filesystem::path& executableDirectory,
    const std::optional<std::filesystem::path>& explicitOutput,
    const std::filesystem::path& defaultOutput);

[[nodiscard]] std::expected<std::filesystem::path, std::string>
requireReadableFile(const std::filesystem::path& path, std::string_view role);

[[nodiscard]] std::expected<std::filesystem::path, std::string>
requireReadableDirectory(const std::filesystem::path& path, std::string_view role);

[[nodiscard]] std::expected<std::filesystem::path, std::string>
verifyWritableDirectory(const std::filesystem::path& path, std::string_view role);

[[nodiscard]] std::expected<std::filesystem::path, std::string> resolveDefaultUserOutputDirectory(
    const std::optional<std::filesystem::path>& envOverride,
    const std::optional<std::filesystem::path>& localAppData,
    const std::optional<std::filesystem::path>& userProfile);

[[nodiscard]] std::expected<std::filesystem::path, std::string> selectDefaultOutputDirectory(
    const std::filesystem::path& executableDirectory,
    const std::optional<std::filesystem::path>& envOverride,
    const std::optional<std::filesystem::path>& localAppData,
    const std::optional<std::filesystem::path>& userProfile,
    const std::optional<std::filesystem::path>& tempDir);

[[nodiscard]] std::expected<std::filesystem::path, std::string>
defaultOutputDirectoryFor(const std::filesystem::path& executableDirectory);

[[nodiscard]] std::expected<std::filesystem::path, std::string> defaultUserOutputDirectory();

[[nodiscard]] std::expected<std::filesystem::path, std::string> currentExecutableDirectory();

[[nodiscard]] std::optional<std::filesystem::path>
extractExplicitOutputArg(std::span<const std::wstring_view> args);

[[nodiscard]] std::optional<LaunchOptions>
parseLaunchOptions(std::span<const std::wstring_view> args, const AppPaths& paths);

[[nodiscard]] StartupDisplayMode resolveStartupDisplayMode(const LaunchOptions& options) noexcept;

[[nodiscard]] std::string_view launchUsageText() noexcept;

} // namespace ar::app
