#include "editor/app/config/RenderConfig.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <limits>
#include <set>
#include <sstream>
#include <system_error>
#include <unordered_set>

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

constexpr std::uintmax_t kMaxIniFileBytes = 256u * 1024u;
constexpr std::size_t kMaxIniLineBytes = 4096u;
constexpr std::size_t kMaxIniKeyCount = 2048u;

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

const std::array<RenderConfigKeyDescriptor, kRenderConfigKeyCount> kDescriptors = {{
    {"r.bloom.enabled",
     "Bloom",
     "Enable HDR multi-mip bloom pass (bool).",
     true,
     false,
     false,
     false,
     false,
     0,
     0,
     0.0F,
     0.0F},
    {"r.bloom.threshold",
     "Bloom",
     "HDR luminance threshold for bloom extraction (float, finite, >= 0).",
     false,
     false,
     true,
     false,
     false,
     0,
     0,
     0.0F,
     0.0F},
    {"r.bloom.intensity",
     "Bloom",
     "Additive bloom contribution strength (float, finite, >= 0).",
     false,
     false,
     true,
     false,
     false,
     0,
     0,
     0.0F,
     0.0F},
    {"r.bloom.knee",
     "Bloom",
     "Soft threshold knee width (float, [0, 1]).",
     false,
     false,
     true,
     false,
     true,
     0,
     0,
     0.0F,
     1.0F},
    {"r.bloom.mipCount",
     "Bloom",
     "Number of bloom downsample/upsample mip levels (int, [1, 8]).",
     false,
     true,
     false,
     false,
     true,
     1,
     8,
     0.0F,
     0.0F},
    {"r.fxaa.enabled",
     "FXAA",
     "Enable post-tonemap FXAA edge antialiasing (bool).",
     true,
     false,
     false,
     false,
     false,
     0,
     0,
     0.0F,
     0.0F},
    {"r.gtao.enabled",
     "GTAO",
     "Enable spatial GTAO screen-space ambient occlusion (bool).",
     true,
     false,
     false,
     false,
     false,
     0,
     0,
     0.0F,
     0.0F},
    {"r.gtao.radiusMeters",
     "GTAO",
     "World-space GTAO sampling radius in meters (float, (0, 16]).",
     false,
     false,
     true,
     true,
     true,
     0,
     0,
     0.0F,
     16.0F},
    {"r.gtao.strength",
     "GTAO",
     "GTAO occlusion intensity multiplier (float, [0, 4]).",
     false,
     false,
     true,
     false,
     true,
     0,
     0,
     0.0F,
     4.0F},
    {"r.gtao.falloff",
     "GTAO",
     "GTAO distance falloff ratio (float, [0, 1]).",
     false,
     false,
     true,
     false,
     true,
     0,
     0,
     0.0F,
     1.0F},
}};

const RenderConfigKeyDescriptor* findDescriptor(std::string_view key) noexcept {
    for (const auto& desc : kDescriptors) {
        if (desc.key == key) {
            return &desc;
        }
    }
    return nullptr;
}

core::CVarValue readManagedField(const render::PostProcessSettings& pp, std::string_view key) {
    if (key == "r.bloom.enabled") {
        return pp.bloomEnabled;
    }
    if (key == "r.bloom.threshold") {
        return pp.bloomThreshold;
    }
    if (key == "r.bloom.intensity") {
        return pp.bloomIntensity;
    }
    if (key == "r.bloom.knee") {
        return pp.bloomKnee;
    }
    if (key == "r.bloom.mipCount") {
        return static_cast<std::int32_t>(pp.bloomMipCount);
    }
    if (key == "r.fxaa.enabled") {
        return pp.fxaaEnabled;
    }
    if (key == "r.gtao.enabled") {
        return pp.gtaoEnabled;
    }
    if (key == "r.gtao.radiusMeters") {
        return pp.gtaoRadiusMeters;
    }
    if (key == "r.gtao.strength") {
        return pp.gtaoStrength;
    }
    return pp.gtaoFalloff;
}

void writeManagedField(
    render::PostProcessSettings& pp, std::string_view key, const core::CVarValue& value) {
    if (key == "r.bloom.enabled") {
        pp.bloomEnabled = std::get<bool>(value);
    } else if (key == "r.bloom.threshold") {
        pp.bloomThreshold = std::get<float>(value);
    } else if (key == "r.bloom.intensity") {
        pp.bloomIntensity = std::get<float>(value);
    } else if (key == "r.bloom.knee") {
        pp.bloomKnee = std::get<float>(value);
    } else if (key == "r.bloom.mipCount") {
        pp.bloomMipCount = static_cast<std::uint32_t>(std::get<std::int32_t>(value));
    } else if (key == "r.fxaa.enabled") {
        pp.fxaaEnabled = std::get<bool>(value);
    } else if (key == "r.gtao.enabled") {
        pp.gtaoEnabled = std::get<bool>(value);
    } else if (key == "r.gtao.radiusMeters") {
        pp.gtaoRadiusMeters = std::get<float>(value);
    } else if (key == "r.gtao.strength") {
        pp.gtaoStrength = std::get<float>(value);
    } else if (key == "r.gtao.falloff") {
        pp.gtaoFalloff = std::get<float>(value);
    }
}

bool cvarValuesEqual(const core::CVarValue& a, const core::CVarValue& b) noexcept {
    if (a.index() != b.index()) {
        return false;
    }
    if (const auto* fa = std::get_if<float>(&a)) {
        const float fb = std::get<float>(b);
        return *fa == fb;
    }
    return a == b;
}

std::expected<void, std::string>
validateValue(const RenderConfigKeyDescriptor& desc, const core::CVarValue& value) {
    if (desc.isBool) {
        if (!std::holds_alternative<bool>(value)) {
            return std::unexpected("expected bool value");
        }
        return {};
    }
    if (desc.isInt) {
        const auto* v = std::get_if<std::int32_t>(&value);
        if (!v) {
            return std::unexpected("expected int32 value");
        }
        if (*v < desc.minInt || (desc.hasMax && *v > desc.maxInt)) {
            return std::unexpected(
                "integer out of range [" + std::to_string(desc.minInt) + ", " +
                std::to_string(desc.maxInt) + "]");
        }
        return {};
    }
    const auto* v = std::get_if<float>(&value);
    if (!v || !std::isfinite(*v)) {
        return std::unexpected("float must be finite");
    }
    if (desc.floatMinExclusive ? !(*v > desc.minFloat) : !(*v >= desc.minFloat)) {
        return std::unexpected("float below minimum bound");
    }
    if (desc.hasMax && !(*v <= desc.maxFloat)) {
        return std::unexpected("float above maximum bound");
    }
    return {};
}

std::expected<core::CVarValue, std::string>
parseValueText(const RenderConfigKeyDescriptor& desc, std::string_view text) {
    if (text.empty()) {
        return std::unexpected("empty value");
    }
    if (desc.isBool) {
        if (text == "true") {
            return core::CVarValue{true};
        }
        if (text == "false") {
            return core::CVarValue{false};
        }
        return std::unexpected("boolean must be 'true' or 'false'");
    }
    if (desc.isInt) {
        std::int32_t parsed = 0;
        const char* begin = text.data();
        const char* end = text.data() + text.size();
        const auto [ptr, ec] = std::from_chars(begin, end, parsed);
        if (ec != std::errc{} || ptr != end) {
            return std::unexpected("invalid integer literal");
        }
        const core::CVarValue val{parsed};
        if (auto ok = validateValue(desc, val); !ok) {
            return std::unexpected(ok.error());
        }
        return val;
    }
    // Locale-independent float parsing with full consumption.
    if (text.front() == '+' || text.front() == ' ' || text.front() == '\t') {
        return std::unexpected("invalid float literal");
    }
    float parsed = 0.0F;
    const char* begin = text.data();
    const char* end = text.data() + text.size();
    const auto [ptr, ec] = std::from_chars(begin, end, parsed, std::chars_format::general);
    if (ec != std::errc{} || ptr != end || !std::isfinite(parsed)) {
        return std::unexpected("invalid or non-finite float literal");
    }
    const core::CVarValue val{parsed};
    if (auto ok = validateValue(desc, val); !ok) {
        return std::unexpected(ok.error());
    }
    return val;
}

std::string formatValueText(const core::CVarValue& value) {
    if (const auto* b = std::get_if<bool>(&value)) {
        return *b ? "true" : "false";
    }
    if (const auto* i = std::get_if<std::int32_t>(&value)) {
        return std::to_string(*i);
    }
    if (const auto* f = std::get_if<float>(&value)) {
        std::array<char, 64> buf{};
        const auto [ptr, ec] =
            std::to_chars(buf.data(), buf.data() + buf.size(), *f, std::chars_format::general);
        if (ec == std::errc{}) {
            return std::string(buf.data(), ptr);
        }
        return "0";
    }
    return std::get<std::string>(value);
}

const core::CVarValue* findOverride(
    const std::vector<std::pair<std::string, core::CVarValue>>& map,
    std::string_view key) noexcept {
    for (const auto& [k, v] : map) {
        if (k == key) {
            return &v;
        }
    }
    return nullptr;
}

void upsertOverride(
    std::vector<std::pair<std::string, core::CVarValue>>& map,
    std::string_view key,
    const core::CVarValue& value) {
    for (auto& [k, v] : map) {
        if (k == key) {
            v = value;
            return;
        }
    }
    map.emplace_back(std::string(key), value);
}

void eraseOverride(
    std::vector<std::pair<std::string, core::CVarValue>>& map, std::string_view key) {
    std::erase_if(map, [key](const auto& kv) { return kv.first == key; });
}

bool containsKey(const std::vector<std::string>& keys, std::string_view key) noexcept {
    return std::ranges::find(keys, key) != keys.end();
}

void eraseKey(std::vector<std::string>& keys, std::string_view key) {
    std::erase(keys, key);
}

struct ParsedIniLayer {
    bool filePresent = false;
    bool ok = true;
    std::vector<std::pair<std::string, core::CVarValue>> knownOverrides;
    struct Unknown {
        std::string section;
        std::string key;
        std::string rawLine;
    };
    std::vector<Unknown> unknownEntries;
    std::vector<ConfigIssue> warnings;
    std::vector<ConfigIssue> errors;
};

ParsedIniLayer parseIniFile(const fs::path& path) {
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
        out.errors.push_back(ConfigIssue{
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
    // Reject embedded NUL bytes as corrupted/binary file.
    if (content.find('\0') != std::string::npos) {
        out.ok = false;
        out.errors.push_back(
            ConfigIssue{path, 0u, {}, "config file contains embedded NUL bytes (corrupted)"});
        return out;
    }

    std::string_view view(content);
    // Strip UTF-8 BOM if present.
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
                    const std::string_view sec =
                        trimAscii(trimmed.substr(1u, trimmed.size() - 2u));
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
                            out.errors.push_back(ConfigIssue{
                                path, lineNumber, std::string(key), "key count exceeds 2048"});
                            break;
                        }
                        if (!seenKeys.emplace(key).second) {
                            out.ok = false;
                            out.errors.push_back(ConfigIssue{
                                path, lineNumber, std::string(key), "duplicate key in INI layer"});
                        } else if (const auto* desc = findDescriptor(key)) {
                            auto parsed = parseValueText(*desc, valText);
                            if (!parsed) {
                                out.ok = false;
                                out.errors.push_back(ConfigIssue{
                                    path, lineNumber, std::string(key), parsed.error()});
                            } else {
                                out.knownOverrides.emplace_back(std::string(key), *parsed);
                            }
                        } else {
                            out.warnings.push_back(ConfigIssue{
                                path,
                                lineNumber,
                                std::string(key),
                                "unknown config key ignored and preserved verbatim"});
                            out.unknownEntries.push_back(ParsedIniLayer::Unknown{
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

std::expected<void, std::string> atomicWriteConfigFile(
    const fs::path& path,
    std::string_view text,
    const RenderConfigStore::AtomicReplaceFn& replaceOverride) {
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

} // namespace

const char* configValueSourceLabel(ConfigValueSource source) noexcept {
    switch (source) {
    case ConfigValueSource::FactoryDefault:
        return "Default";
    case ConfigValueSource::SceneBaseline:
        return "Scene";
    case ConfigValueSource::ProjectIni:
        return "Project";
    case ConfigValueSource::UserIni:
        return "User";
    case ConfigValueSource::SessionEdit:
        return "Unsaved";
    }
    return "Default";
}

const std::array<RenderConfigKeyDescriptor, kRenderConfigKeyCount>&
renderConfigKeyDescriptors() noexcept {
    return kDescriptors;
}

render::PostProcessSettings sceneBaselinePostProcess(RenderConfigBaseline baseline) noexcept {
    render::PostProcessSettings pp{};
    if (baseline == RenderConfigBaseline::Showcase) {
        pp.bloomEnabled = true;
        pp.bloomThreshold = 1.25F;
        pp.bloomIntensity = 0.22F;
        pp.bloomKnee = 0.5F;
        pp.bloomMipCount = 5u;
        pp.fxaaEnabled = true;
        pp.toneMapMode = render::ToneMapMode::ACES;
    }
    return pp;
}

RenderConfigStore::RenderConfigStore() {
    const render::PostProcessSettings factory{};
    for (const auto& desc : kDescriptors) {
        const core::CVarValue defVal = readManagedField(factory, desc.key);
        if (desc.isBool) {
            static_cast<void>(m_registry.registerBool(
                desc.key, std::get<bool>(defVal), desc.description, core::CVarFlags::EditorVisible));
        } else if (desc.isInt) {
            static_cast<void>(m_registry.registerInt(
                desc.key,
                std::get<std::int32_t>(defVal),
                desc.minInt,
                desc.maxInt,
                desc.description,
                core::CVarFlags::EditorVisible));
        } else {
            const float upper =
                desc.hasMax ? desc.maxFloat : (std::numeric_limits<float>::max)();
            static_cast<void>(m_registry.registerFloat(
                desc.key,
                std::get<float>(defVal),
                desc.minFloat,
                upper,
                desc.description,
                core::CVarFlags::EditorVisible));
        }
    }
    m_lastCommittedManaged = factory;
}

RenderConfigLoadReport RenderConfigStore::load(
    RenderConfigBaseline baseline,
    const fs::path& projectIniPath,
    const fs::path& userIniPath,
    const fs::path& defaultExportPath,
    const render::PostProcessSettings& preserveUnmanaged) {
    m_baseline = baseline;
    m_projectIniPath = projectIniPath;
    m_userIniPath = userIniPath;
    m_defaultExportPath = defaultExportPath;
    m_projectOverrides.clear();
    m_userOverrides.clear();
    m_userUnknownEntries.clear();
    m_sessionOverrides.clear();
    m_sessionClearedKeys.clear();
    m_warnings.clear();
    m_errors.clear();
    m_userIniCorrupted = false;

    RenderConfigLoadReport report{};

    ParsedIniLayer project = parseIniFile(projectIniPath);
    for (auto& w : project.warnings) {
        report.warnings.push_back(w);
        m_warnings.push_back(std::move(w));
    }
    if (project.ok) {
        m_projectOverrides = std::move(project.knownOverrides);
        report.projectIniLoaded = project.filePresent;
    } else {
        for (auto& e : project.errors) {
            report.errors.push_back(e);
            m_errors.push_back(std::move(e));
        }
    }

    ParsedIniLayer user = parseIniFile(userIniPath);
    for (auto& w : user.warnings) {
        report.warnings.push_back(w);
        m_warnings.push_back(std::move(w));
    }
    if (user.ok) {
        m_userOverrides = std::move(user.knownOverrides);
        for (auto& unk : user.unknownEntries) {
            m_userUnknownEntries.push_back(
                UnknownEntry{std::move(unk.section), std::move(unk.key), std::move(unk.rawLine)});
        }
        report.userIniLoaded = user.filePresent;
    } else {
        m_userIniCorrupted = user.filePresent;
        report.userIniCorrupted = m_userIniCorrupted;
        for (auto& e : user.errors) {
            report.errors.push_back(e);
            m_errors.push_back(std::move(e));
        }
    }

    const render::PostProcessSettings resolved =
        resolveWithMaps(preserveUnmanaged, m_sessionOverrides, m_sessionClearedKeys);
    if (resolved != m_lastCommittedManaged || m_effectiveRevision == 0u) {
        ++m_effectiveRevision;
        m_lastCommittedManaged = resolved;
    }
    syncRegistry(resolved);
    report.resolved = resolved;
    return report;
}

std::expected<StagedRenderConfigEdit, std::string> RenderConfigStore::stagePostProcessEdit(
    const render::PostProcessSettings& currentActive,
    const render::PostProcessSettings& requested) const {
    if (!render::isValidPostProcessSettings(requested)) {
        return std::unexpected("requested PostProcessSettings failed range validation");
    }
    StagedRenderConfigEdit staged{};
    staged.candidate = requested;
    staged.kind = StagedRenderConfigEdit::Kind::DiffPostProcess;

    for (const auto& desc : kDescriptors) {
        const core::CVarValue curVal = readManagedField(currentActive, desc.key);
        const core::CVarValue reqVal = readManagedField(requested, desc.key);
        if (auto ok = validateValue(desc, reqVal); !ok) {
            return std::unexpected(std::string(desc.key) + ": " + ok.error());
        }
        if (!cvarValuesEqual(curVal, reqVal)) {
            staged.changedValues.emplace_back(std::string(desc.key), reqVal);
            staged.anyManagedChange = true;
            staged.anyEffectiveValueChange = true;
            staged.anySourceChange = true;
        }
    }
    if (!staged.anyManagedChange && currentActive != requested) {
        // Non-managed field changed (e.g., toneMapMode, shaderLab, gtaoDebugVisualize).
        staged.anyEffectiveValueChange = true;
    }
    return staged;
}

std::expected<StagedRenderConfigEdit, std::string> RenderConfigStore::stageClearUserOverride(
    std::string_view key, const render::PostProcessSettings& currentActive) const {
    if (!findDescriptor(key)) {
        return std::unexpected("unknown render config key: " + std::string(key));
    }
    auto nextSessionOv = m_sessionOverrides;
    auto nextSessionClr = m_sessionClearedKeys;
    eraseOverride(nextSessionOv, key);
    if (findOverride(m_userOverrides, key) != nullptr && !containsKey(nextSessionClr, key)) {
        nextSessionClr.emplace_back(key);
    }

    const ConfigValueSource oldSrc = sourceForKey(key, m_sessionOverrides, m_sessionClearedKeys);
    const ConfigValueSource newSrc = sourceForKey(key, nextSessionOv, nextSessionClr);

    StagedRenderConfigEdit staged{};
    staged.kind = StagedRenderConfigEdit::Kind::ClearUserOverride;
    staged.targetKey = std::string(key);
    staged.candidate = resolveWithMaps(currentActive, nextSessionOv, nextSessionClr);
    staged.anyEffectiveValueChange = (staged.candidate != currentActive);
    staged.anySourceChange =
        (oldSrc != newSrc) || (nextSessionOv != m_sessionOverrides) ||
        (nextSessionClr != m_sessionClearedKeys);
    staged.anyManagedChange = staged.anyEffectiveValueChange || staged.anySourceChange;
    return staged;
}

std::expected<StagedRenderConfigEdit, std::string> RenderConfigStore::stageResetToFactory(
    std::string_view key, const render::PostProcessSettings& currentActive) const {
    if (!findDescriptor(key)) {
        return std::unexpected("unknown render config key: " + std::string(key));
    }
    const render::PostProcessSettings factory{};
    const core::CVarValue factoryVal = readManagedField(factory, key);

    auto nextSessionOv = m_sessionOverrides;
    auto nextSessionClr = m_sessionClearedKeys;
    eraseKey(nextSessionClr, key);
    upsertOverride(nextSessionOv, key, factoryVal);

    const ConfigValueSource oldSrc = sourceForKey(key, m_sessionOverrides, m_sessionClearedKeys);
    const ConfigValueSource newSrc = sourceForKey(key, nextSessionOv, nextSessionClr);

    StagedRenderConfigEdit staged{};
    staged.kind = StagedRenderConfigEdit::Kind::ResetToFactory;
    staged.targetKey = std::string(key);
    staged.candidate = resolveWithMaps(currentActive, nextSessionOv, nextSessionClr);
    staged.changedValues.emplace_back(std::string(key), factoryVal);
    staged.anyEffectiveValueChange = (staged.candidate != currentActive);
    staged.anySourceChange = (oldSrc != newSrc) || (nextSessionOv != m_sessionOverrides) ||
                             (nextSessionClr != m_sessionClearedKeys);
    staged.anyManagedChange = staged.anyEffectiveValueChange || staged.anySourceChange;
    return staged;
}

void RenderConfigStore::commitStagedEdit(const StagedRenderConfigEdit& staged) {
    switch (staged.kind) {
    case StagedRenderConfigEdit::Kind::None:
        return;
    case StagedRenderConfigEdit::Kind::DiffPostProcess:
        for (const auto& [k, v] : staged.changedValues) {
            eraseKey(m_sessionClearedKeys, k);
            upsertOverride(m_sessionOverrides, k, v);
        }
        break;
    case StagedRenderConfigEdit::Kind::ClearUserOverride:
        eraseOverride(m_sessionOverrides, staged.targetKey);
        if (findOverride(m_userOverrides, staged.targetKey) != nullptr) {
            if (!containsKey(m_sessionClearedKeys, staged.targetKey)) {
                m_sessionClearedKeys.push_back(staged.targetKey);
            }
        }
        break;
    case StagedRenderConfigEdit::Kind::ResetToFactory:
        eraseKey(m_sessionClearedKeys, staged.targetKey);
        for (const auto& [k, v] : staged.changedValues) {
            upsertOverride(m_sessionOverrides, k, v);
        }
        break;
    }

    if (staged.anyEffectiveValueChange) {
        ++m_effectiveRevision;
        m_lastCommittedManaged = staged.candidate;
        syncRegistry(staged.candidate);
    }
}

std::expected<void, std::string>
RenderConfigStore::saveUserIni(const AtomicReplaceFn& replaceOverride) {
    if (m_userIniPath.empty()) {
        return std::unexpected("user.ini path is not configured");
    }
    if (m_userIniCorrupted) {
        return std::unexpected(
            "refusing to overwrite corrupted user.ini; back up or fix the file first: " +
            pathToUtf8(m_userIniPath));
    }

    // Build candidate merged user overrides without mutating active state until disk replace succeeds.
    auto mergedUser = m_userOverrides;
    for (const auto& cleared : m_sessionClearedKeys) {
        eraseOverride(mergedUser, cleared);
    }
    for (const auto& [k, v] : m_sessionOverrides) {
        upsertOverride(mergedUser, k, v);
    }

    std::ostringstream oss;
    oss << "; AR Engine user rendering overrides (saved explicitly from Render Settings).\n";
    oss << "; Only keys explicitly overridden by the user are stored here.\n";

    std::vector<std::string_view> sections;
    for (const auto& desc : kDescriptors) {
        if (std::ranges::find(sections, desc.section) == sections.end()) {
            sections.push_back(desc.section);
        }
    }

    for (const auto section : sections) {
        bool wroteSectionHeader = false;
        for (const auto& desc : kDescriptors) {
            if (desc.section != section) {
                continue;
            }
            if (const auto* val = findOverride(mergedUser, desc.key)) {
                if (!wroteSectionHeader) {
                    oss << "\n[" << section << "]\n";
                    wroteSectionHeader = true;
                }
                oss << desc.key << "=" << formatValueText(*val) << "\n";
            }
        }
        for (const auto& unk : m_userUnknownEntries) {
            if (unk.section == section) {
                if (!wroteSectionHeader) {
                    oss << "\n[" << section << "]\n";
                    wroteSectionHeader = true;
                }
                oss << unk.rawLine << "\n";
            }
        }
    }

    // Preserve unknown entries from non-standard or empty sections verbatim.
    std::set<std::string> extraSections;
    for (const auto& unk : m_userUnknownEntries) {
        if (std::ranges::find(sections, std::string_view(unk.section)) == sections.end()) {
            extraSections.insert(unk.section);
        }
    }
    for (const auto& sec : extraSections) {
        if (!sec.empty()) {
            oss << "\n[" << sec << "]\n";
        } else {
            oss << "\n";
        }
        for (const auto& unk : m_userUnknownEntries) {
            if (unk.section == sec) {
                oss << unk.rawLine << "\n";
            }
        }
    }

    if (auto written = atomicWriteConfigFile(m_userIniPath, oss.str(), replaceOverride); !written) {
        return std::unexpected(written.error());
    }

    m_userOverrides = std::move(mergedUser);
    m_sessionOverrides.clear();
    m_sessionClearedKeys.clear();
    return {};
}

std::expected<void, std::string>
RenderConfigStore::exportDefaultIni(const AtomicReplaceFn& replaceOverride) const {
    if (m_defaultExportPath.empty()) {
        return std::unexpected("default.ini export path is not configured");
    }
    const render::PostProcessSettings baselinePp = sceneBaselinePostProcess(m_baseline);
    std::ostringstream oss;
    oss << "; AR Engine factory rendering defaults reference (read-only export).\n";
    oss << "; Baseline: "
        << (m_baseline == RenderConfigBaseline::Showcase ? "Showcase" : "Standard") << "\n";
    oss << "; This file is never read on startup. Copy desired entries into config/rendering.ini\n";
    oss << "; or editor/config/user.ini to override.\n";

    std::string_view lastSection;
    for (const auto& desc : kDescriptors) {
        if (desc.section != lastSection) {
            oss << "\n[" << desc.section << "]\n";
            lastSection = desc.section;
        }
        oss << "; " << desc.description << "\n";
        const core::CVarValue val = readManagedField(baselinePp, desc.key);
        oss << desc.key << "=" << formatValueText(val) << "\n";
    }
    return atomicWriteConfigFile(m_defaultExportPath, oss.str(), replaceOverride);
}

RenderConfigSnapshot RenderConfigStore::snapshot() const {
    RenderConfigSnapshot snap{};
    snap.baseline = m_baseline;
    snap.hasUnsavedChanges = hasUnsavedChanges();
    snap.userIniCorrupted = m_userIniCorrupted;
    snap.effectiveRevision = m_effectiveRevision;
    snap.projectIniPath = m_projectIniPath;
    snap.userIniPath = m_userIniPath;
    snap.defaultExportPath = m_defaultExportPath;
    snap.warnings = m_warnings;
    snap.errors = m_errors;

    for (std::size_t i = 0u; i < kDescriptors.size(); ++i) {
        const auto& desc = kDescriptors[i];
        const bool inUser = findOverride(m_userOverrides, desc.key) != nullptr;
        const bool inSessionOv = findOverride(m_sessionOverrides, desc.key) != nullptr;
        const bool inSessionClr = containsKey(m_sessionClearedKeys, desc.key);
        snap.keys[i] = RenderConfigKeySnapshot{
            std::string(desc.key),
            std::string(desc.section),
            sourceForKey(desc.key, m_sessionOverrides, m_sessionClearedKeys),
            (inUser && !inSessionClr) || inSessionOv,
            inSessionOv || inSessionClr,
        };
    }
    return snap;
}

render::PostProcessSettings RenderConfigStore::resolveWithMaps(
    const render::PostProcessSettings& preserveUnmanaged,
    const std::vector<std::pair<std::string, core::CVarValue>>& sessionOv,
    const std::vector<std::string>& sessionClr) const {
    render::PostProcessSettings out = preserveUnmanaged;
    const render::PostProcessSettings base = sceneBaselinePostProcess(m_baseline);
    for (const auto& desc : kDescriptors) {
        core::CVarValue val = readManagedField(base, desc.key);
        if (const auto* proj = findOverride(m_projectOverrides, desc.key)) {
            val = *proj;
        }
        if (!containsKey(sessionClr, desc.key)) {
            if (const auto* usr = findOverride(m_userOverrides, desc.key)) {
                val = *usr;
            }
        }
        if (const auto* ses = findOverride(sessionOv, desc.key)) {
            val = *ses;
        }
        writeManagedField(out, desc.key, val);
    }
    return out;
}

ConfigValueSource RenderConfigStore::sourceForKey(
    std::string_view key,
    const std::vector<std::pair<std::string, core::CVarValue>>& sessionOv,
    const std::vector<std::string>& sessionClr) const noexcept {
    if (findOverride(sessionOv, key) != nullptr) {
        return ConfigValueSource::SessionEdit;
    }
    if (!containsKey(sessionClr, key) && findOverride(m_userOverrides, key) != nullptr) {
        return ConfigValueSource::UserIni;
    }
    if (findOverride(m_projectOverrides, key) != nullptr) {
        return ConfigValueSource::ProjectIni;
    }
    const render::PostProcessSettings factory{};
    const render::PostProcessSettings base = sceneBaselinePostProcess(m_baseline);
    if (!cvarValuesEqual(readManagedField(factory, key), readManagedField(base, key))) {
        return ConfigValueSource::SceneBaseline;
    }
    return ConfigValueSource::FactoryDefault;
}

void RenderConfigStore::syncRegistry(const render::PostProcessSettings& effective) {
    for (const auto& desc : kDescriptors) {
        const core::CVarValue val = readManagedField(effective, desc.key);
        if (desc.isBool) {
            static_cast<void>(m_registry.setBool(desc.key, std::get<bool>(val)));
        } else if (desc.isInt) {
            static_cast<void>(m_registry.setInt(desc.key, std::get<std::int32_t>(val)));
        } else {
            static_cast<void>(m_registry.setFloat(desc.key, std::get<float>(val)));
        }
    }
}

} // namespace ar::app
