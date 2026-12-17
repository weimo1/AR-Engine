#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/CVar.h"

namespace ar::app {

inline constexpr std::uintmax_t kMaxIniFileBytes = 256u * 1024u;
inline constexpr std::size_t kMaxIniLineBytes = 4096u;
inline constexpr std::size_t kMaxIniKeyCount = 2048u;

struct ConfigIssue {
    std::filesystem::path file;
    std::size_t line = 0u;
    std::string key;
    std::string message;
};

struct UnknownIniEntry {
    std::string section;
    std::string key;
    std::string rawLine;
};

struct ParsedIniLayer {
    bool filePresent = false;
    bool ok = true;
    std::vector<std::pair<std::string, core::CVarValue>> knownOverrides;
    std::vector<UnknownIniEntry> unknownEntries;
    std::vector<ConfigIssue> warnings;
    std::vector<ConfigIssue> errors;
};

using IniAtomicReplaceFn = std::function<std::expected<void, std::string>(
    const std::filesystem::path& tempPath, const std::filesystem::path& targetPath)>;

[[nodiscard]] bool isValidUtf8(std::string_view text) noexcept;

[[nodiscard]] ParsedIniLayer parseRenderIniFile(const std::filesystem::path& path);

// Re-validates a serialized INI payload against UTF-8, size, line-length, and key-count limits so
// every successfully saved file is guaranteed reloadable by parseRenderIniFile().
[[nodiscard]] std::expected<void, std::string> validateSerializedIniPayload(std::string_view text);

[[nodiscard]] std::expected<void, std::string> atomicWriteIniFile(
    const std::filesystem::path& path,
    std::string_view text,
    const IniAtomicReplaceFn& replaceOverride = {});

} // namespace ar::app
