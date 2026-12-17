#include "editor/app/config/IniCodec.h"

#include <chrono>
#include <fstream>
#include <system_error>
#include <unordered_set>

#include "editor/app/config/RenderConfigSchema.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace ar::app {
namespace {

namespace fs = std::filesystem;

std::string pathToUtf8(const fs::path& path) {
    const auto text = path.u8string();
    return std::string(text.begin(), text.end());
}

std::string_view trimAscii(std::string_view text) noexcept {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) {
        text.remove_prefix(1u);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) {
        text.remove_suffix(1u);
    }
    return text;
}

std::expected<void, std::string> defaultAtomicReplace(const fs::path& tmp, const fs::path& dst) {
#ifdef _WIN32
    if (!::MoveFileExW(
            tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD winErr = ::GetLastError();
        return std::unexpected(
            "failed to replace config file: " + pathToUtf8(dst) + " (Win32 error " +
            std::to_string(winErr) + ")");
    }
    return {};
#else
    std::error_code ec;
    fs::rename(tmp, dst, ec);
    if (ec) {
        return std::unexpected(
            "failed to replace config file: " + pathToUtf8(dst) + " (" + ec.message() + ")");
    }
    return {};
#endif
}

} // namespace

bool isValidUtf8(std::string_view text) noexcept {
    std::size_t i = 0u;
    const std::size_t n = text.size();
    while (i < n) {
        const unsigned char b0 = static_cast<unsigned char>(text[i]);
        if (b0 == 0x00u) {
            return false;
        }
        if (b0 <= 0x7Fu) {
            ++i;
            continue;
        }
        if (b0 >= 0xC2u && b0 <= 0xDFu) {
            if (i + 1u >= n) {
                return false;
            }
            const unsigned char b1 = static_cast<unsigned char>(text[i + 1u]);
            if ((b1 & 0xC0u) != 0x80u) {
                return false;
            }
            i += 2u;
            continue;
        }
        if (b0 >= 0xE0u && b0 <= 0xEFu) {
            if (i + 2u >= n) {
                return false;
            }
            const unsigned char b1 = static_cast<unsigned char>(text[i + 1u]);
            const unsigned char b2 = static_cast<unsigned char>(text[i + 2u]);
            if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u) {
                return false;
            }
            if (b0 == 0xE0u && b1 < 0xA0u) {
                return false; // overlong
            }
            if (b0 == 0xEDu && b1 >= 0xA0u) {
                return false; // UTF-16 surrogate U+D800..U+DFFF
            }
            i += 3u;
            continue;
        }
        if (b0 >= 0xF0u && b0 <= 0xF4u) {
            if (i + 3u >= n) {
                return false;
            }
            const unsigned char b1 = static_cast<unsigned char>(text[i + 1u]);
            const unsigned char b2 = static_cast<unsigned char>(text[i + 2u]);
            const unsigned char b3 = static_cast<unsigned char>(text[i + 3u]);
            if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u || (b3 & 0xC0u) != 0x80u) {
                return false;
            }
            if (b0 == 0xF0u && b1 < 0x90u) {
                return false; // overlong
            }
            if (b0 == 0xF4u && b1 > 0x8Fu) {
                return false; // > U+10FFFF
            }
            i += 4u;
            continue;
        }
        return false;
    }
    return true;
}

ParsedIniLayer parseRenderIniFile(const fs::path& path) {
    ParsedIniLayer out{};
    if (path.empty()) {
        return out;
    }
    std::error_code ec;
    if (!fs::exists(path, ec)) {
        if (ec) {
            out.ok = false;
            out.errors.push_back(ConfigIssue{path, 0u, {}, "stat failed: " + ec.message()});
        }
        return out;
    }
    out.filePresent = true;
    if (!fs::is_regular_file(path, ec) || ec) {
        out.ok = false;
        out.errors.push_back(ConfigIssue{path, 0u, {}, "config path is not a regular file"});
        return out;
    }
    const auto fileSize = fs::file_size(path, ec);
    if (ec || fileSize > kMaxIniFileBytes) {
        out.ok = false;
        out.errors.push_back(
            ConfigIssue{
                path, 0u, {}, "config file exceeds size limit (256 KiB) or cannot be sized"});
        return out;
    }

    std::ifstream in(path, std::ios::binary);
    if (!in) {
        out.ok = false;
        out.errors.push_back(ConfigIssue{path, 0u, {}, "failed to open config file for reading"});
        return out;
    }
    std::string content(static_cast<std::size_t>(fileSize), '\0');
    if (fileSize > 0u) {
        in.read(content.data(), static_cast<std::streamsize>(fileSize));
        if (!in.good() && !in.eof()) {
            out.ok = false;
            out.errors.push_back(ConfigIssue{path, 0u, {}, "failed reading config file bytes"});
            return out;
        }
    }
    if (!isValidUtf8(content)) {
        out.ok = false;
        out.errors.push_back(
            ConfigIssue{path, 0u, {}, "config file contains invalid UTF-8 or NUL bytes"});
        return out;
    }

    std::string_view view(content);
    if (view.size() >= 3u && static_cast<unsigned char>(view[0]) == 0xEFu &&
        static_cast<unsigned char>(view[1]) == 0xBBu &&
        static_cast<unsigned char>(view[2]) == 0xBFu) {
        view.remove_prefix(3u);
    }

    std::unordered_set<std::string> seenKeys;
    std::string currentSection;
    std::size_t lineNumber = 0u;
    std::size_t keyCount = 0u;
    std::size_t pos = 0u;
    while (pos <= view.size()) {
        const std::size_t nl = view.find('\n', pos);
        std::string_view line =
            (nl == std::string_view::npos) ? view.substr(pos) : view.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1u);
        }
        ++lineNumber;
        if (line.size() > kMaxIniLineBytes) {
            out.ok = false;
            out.errors.push_back(ConfigIssue{path, lineNumber, {}, "line exceeds 4096 bytes"});
            break;
        }
        const std::string_view trimmed = trimAscii(line);
        if (!trimmed.empty() && trimmed.front() != ';' && trimmed.front() != '#') {
            if (trimmed.front() == '[') {
                if (trimmed.back() != ']' || trimmed.size() <= 2u) {
                    out.ok = false;
                    out.errors.push_back(
                        ConfigIssue{path, lineNumber, {}, "malformed INI section header"});
                } else {
                    const std::string_view sec = trimAscii(trimmed.substr(1u, trimmed.size() - 2u));
                    if (sec.empty()) {
                        out.ok = false;
                        out.errors.push_back(
                            ConfigIssue{path, lineNumber, {}, "empty INI section name"});
                    } else {
                        currentSection = std::string(sec);
                    }
                }
            } else {
                const std::size_t eq = trimmed.find('=');
                if (eq == std::string_view::npos) {
                    out.ok = false;
                    out.errors.push_back(
                        ConfigIssue{path, lineNumber, {}, "expected 'key=value' assignment"});
                } else {
                    const std::string_view key = trimAscii(trimmed.substr(0u, eq));
                    const std::string_view valText = trimAscii(trimmed.substr(eq + 1u));
                    if (key.empty()) {
                        out.ok = false;
                        out.errors.push_back(ConfigIssue{path, lineNumber, {}, "empty key name"});
                    } else {
                        ++keyCount;
                        if (keyCount > kMaxIniKeyCount) {
                            out.ok = false;
                            out.errors.push_back(
                                ConfigIssue{
                                    path, lineNumber, std::string(key), "key count exceeds 2048"});
                            break;
                        }
                        if (!seenKeys.emplace(key).second) {
                            out.ok = false;
                            out.errors.push_back(
                                ConfigIssue{
                                    path,
                                    lineNumber,
                                    std::string(key),
                                    "duplicate key in INI layer"});
                        } else if (const auto* desc = findRenderConfigDescriptor(key)) {
                            auto parsed = parseRenderConfigValue(*desc, valText);
                            if (!parsed) {
                                out.ok = false;
                                out.errors.push_back(
                                    ConfigIssue{
                                        path, lineNumber, std::string(key), parsed.error()});
                            } else {
                                out.knownOverrides.emplace_back(std::string(key), *parsed);
                            }
                        } else {
                            out.warnings.push_back(
                                ConfigIssue{
                                    path,
                                    lineNumber,
                                    std::string(key),
                                    "unknown config key ignored and preserved verbatim"});
                            out.unknownEntries.push_back(
                                UnknownIniEntry{
                                    currentSection, std::string(key), std::string(trimmed)});
                        }
                    }
                }
            }
        }
        if (nl == std::string_view::npos) {
            break;
        }
        pos = nl + 1u;
    }

    if (!out.ok) {
        out.knownOverrides.clear();
        out.unknownEntries.clear();
    }
    return out;
}

std::expected<void, std::string> validateSerializedIniPayload(std::string_view text) {
    if (text.size() > kMaxIniFileBytes) {
        return std::unexpected(
            "serialized config exceeds file size limit (" + std::to_string(kMaxIniFileBytes) +
            " bytes)");
    }
    if (!isValidUtf8(text)) {
        return std::unexpected("serialized config contains invalid UTF-8 bytes");
    }
    std::size_t keyCount = 0u;
    std::size_t lineNumber = 0u;
    std::size_t pos = 0u;
    while (pos <= text.size()) {
        const std::size_t nl = text.find('\n', pos);
        std::string_view line =
            (nl == std::string_view::npos) ? text.substr(pos) : text.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1u);
        }
        ++lineNumber;
        if (line.size() > kMaxIniLineBytes) {
            return std::unexpected(
                "serialized config line " + std::to_string(lineNumber) + " exceeds " +
                std::to_string(kMaxIniLineBytes) + " bytes");
        }
        const std::string_view trimmed = trimAscii(line);
        if (!trimmed.empty() && trimmed.front() != ';' && trimmed.front() != '#' &&
            trimmed.front() != '[') {
            if (trimmed.find('=') != std::string_view::npos) {
                ++keyCount;
                if (keyCount > kMaxIniKeyCount) {
                    return std::unexpected(
                        "serialized config exceeds key count limit (" +
                        std::to_string(kMaxIniKeyCount) + ")");
                }
            }
        }
        if (nl == std::string_view::npos) {
            break;
        }
        pos = nl + 1u;
    }
    return {};
}

std::expected<void, std::string> atomicWriteIniFile(
    const fs::path& path, std::string_view text, const IniAtomicReplaceFn& replaceOverride) {
    if (auto valid = validateSerializedIniPayload(text); !valid) {
        return std::unexpected(valid.error());
    }
    if (path.empty()) {
        return std::unexpected("cannot save config: empty path");
    }
    std::error_code ec;
    if (fs::exists(path, ec) && fs::is_directory(path, ec)) {
        return std::unexpected("cannot save config: target is a directory: " + pathToUtf8(path));
    }
    const fs::path parent = path.parent_path();
    if (!parent.empty()) {
        ec.clear();
        fs::create_directories(parent, ec);
        if (ec) {
            return std::unexpected(
                "failed to create config directory: " + pathToUtf8(parent) + " (" + ec.message() +
                ")");
        }
    }

    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    fs::path tmpPath = path;
    tmpPath += ".tmp." + std::to_string(stamp);
    {
        std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
        if (!out) {
            return std::unexpected(
                "failed to open temporary config file for writing: " + pathToUtf8(tmpPath));
        }
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        out.flush();
        if (!out.good()) {
            out.close();
            std::error_code rmErr;
            fs::remove(tmpPath, rmErr);
            return std::unexpected("failed writing temporary config file: " + pathToUtf8(tmpPath));
        }
        out.close();
        if (out.fail()) {
            std::error_code rmErr;
            fs::remove(tmpPath, rmErr);
            return std::unexpected("failed closing temporary config file: " + pathToUtf8(tmpPath));
        }
    }

    auto replaced =
        replaceOverride ? replaceOverride(tmpPath, path) : defaultAtomicReplace(tmpPath, path);
    if (!replaced) {
        std::error_code rmErr;
        fs::remove(tmpPath, rmErr);
        return std::unexpected(replaced.error());
    }
    return {};
}

} // namespace ar::app
