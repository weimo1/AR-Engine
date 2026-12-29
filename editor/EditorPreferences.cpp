#include "editor/EditorPreferences.h"

#include <chrono>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <system_error>

#include <nlohmann/json.hpp>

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

constexpr std::uintmax_t kMaxPrefsFileBytes = 256u * 1024u;
constexpr std::uintmax_t kMaxLayoutIniBytes = 1024u * 1024u;

std::string pathToUtf8(const fs::path& path) {
    const auto text = path.u8string();
    return std::string(text.begin(), text.end());
}

std::expected<void, std::string> atomicWriteTextFile(const fs::path& path, std::string_view text) {
    if (path.empty()) {
        return std::unexpected("cannot save editor state: empty path");
    }
    std::error_code ec;
    if (fs::exists(path, ec) && fs::is_directory(path, ec)) {
        return std::unexpected(
            "cannot save editor state: target is a directory: " + pathToUtf8(path));
    }
    const fs::path parent = path.parent_path();
    if (!parent.empty()) {
        ec.clear();
        fs::create_directories(parent, ec);
        if (ec) {
            return std::unexpected(
                "failed to create editor state directory: " + pathToUtf8(parent) + " (" +
                ec.message() + ")");
        }
    }

    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    fs::path tmpPath = path;
    tmpPath += ".tmp." + std::to_string(stamp);
    {
        std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
        if (!out) {
            return std::unexpected("failed to open temp file for writing: " + pathToUtf8(tmpPath));
        }
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        out.flush();
        if (!out.good()) {
            out.close();
            std::error_code rmErr;
            fs::remove(tmpPath, rmErr);
            return std::unexpected("failed while writing temp file: " + pathToUtf8(tmpPath));
        }
    }

#ifdef _WIN32
    if (!::MoveFileExW(
            tmpPath.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD winErr = ::GetLastError();
        std::error_code rmErr;
        fs::remove(tmpPath, rmErr);
        return std::unexpected(
            "failed to replace editor state file: " + pathToUtf8(path) + " (Win32 error " +
            std::to_string(winErr) + ")");
    }
#else
    ec.clear();
    fs::rename(tmpPath, path, ec);
    if (ec) {
        std::error_code rmErr;
        fs::remove(tmpPath, rmErr);
        return std::unexpected(
            "failed to replace editor state file: " + pathToUtf8(path) + " (" + ec.message() + ")");
    }
#endif
    return {};
}

} // namespace

EditorPreferencesLoadResult loadEditorPreferences(const fs::path& path) {
    EditorPreferencesLoadResult result{};
    if (path.empty()) {
        return result;
    }
    std::error_code ec;
    if (!fs::exists(path, ec)) {
        return result;
    }
    if (ec || !fs::is_regular_file(path, ec)) {
        result.warning =
            "editor preferences path is not a regular file; using defaults: " + pathToUtf8(path);
        return result;
    }
    const auto size = fs::file_size(path, ec);
    if (ec || size == 0u || size > kMaxPrefsFileBytes) {
        result.warning =
            "editor preferences file is empty or oversized; using defaults: " + pathToUtf8(path);
        return result;
    }

    std::ifstream in(path, std::ios::binary);
    if (!in) {
        result.warning = "failed to open editor preferences; using defaults: " + pathToUtf8(path);
        return result;
    }
    const std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (!in.eof() && in.fail()) {
        result.warning = "failed to read editor preferences; using defaults: " + pathToUtf8(path);
        return result;
    }

    const nlohmann::json parsed = nlohmann::json::parse(raw, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) {
        result.warning =
            "corrupted editor preferences JSON; using factory defaults: " + pathToUtf8(path);
        return result;
    }

    EditorPreferences prefs{};
    if (const auto it = parsed.find("version"); it != parsed.end()) {
        if (!it->is_number_integer() || it->get<int>() != 1) {
            result.warning = "unsupported editor preferences version; using factory defaults: " +
                             pathToUtf8(path);
            return result;
        }
        prefs.version = it->get<int>();
    }
    if (const auto it = parsed.find("layout_version"); it != parsed.end()) {
        if (!it->is_number_integer() || it->get<int>() < 1) {
            result.warning =
                "invalid layout_version field in editor preferences; using factory defaults";
            return result;
        }
        prefs.layoutVersion = it->get<int>();
    } else {
        // Legacy preference file without layout_version predates the §7 Flower layout.
        prefs.layoutVersion = 1;
    }
    if (const auto it = parsed.find("pure_viewport"); it != parsed.end()) {
        if (!it->is_boolean()) {
            result.warning =
                "invalid pure_viewport field in editor preferences; using factory defaults";
            return result;
        }
        prefs.pureViewport = it->get<bool>();
    }
    if (const auto it = parsed.find("preset_filename"); it != parsed.end()) {
        if (!it->is_string()) {
            result.warning =
                "invalid preset_filename field in editor preferences; using factory defaults";
            return result;
        }
        const std::string sanitized = sanitizeDisplayUtf8(it->get<std::string>(), 120u);
        if (!sanitized.empty()) {
            prefs.presetFilename = sanitized;
        }
    }
    if (const auto it = parsed.find("active_render_settings_page"); it != parsed.end()) {
        if (!it->is_string()) {
            result.warning = "invalid active_render_settings_page field in editor preferences; "
                             "using factory defaults";
            return result;
        }
        const std::string sanitized = sanitizeDisplayUtf8(it->get<std::string>(), 64u);
        if (!sanitized.empty()) {
            prefs.activeRenderSettingsPage = sanitized;
        }
    }
    if (const auto panelsIt = parsed.find("panels"); panelsIt != parsed.end()) {
        if (!panelsIt->is_object()) {
            result.warning = "invalid panels section in editor preferences; using factory defaults";
            return result;
        }
        const auto readPanelBool = [&](const char* key, bool& outValue) -> bool {
            const auto field = panelsIt->find(key);
            if (field == panelsIt->end()) {
                return true;
            }
            if (!field->is_boolean()) {
                return false;
            }
            outValue = field->get<bool>();
            return true;
        };
        if (!readPanelBool("scene_view", prefs.panels.sceneView) ||
            !readPanelBool("hierarchy", prefs.panels.hierarchy) ||
            !readPanelBool("inspector", prefs.panels.inspector) ||
            !readPanelBool("render_settings", prefs.panels.renderSettings) ||
            !readPanelBool("renderer_info", prefs.panels.rendererInfo) ||
            !readPanelBool("content_browser", prefs.panels.contentBrowser) ||
            !readPanelBool("console", prefs.panels.console) ||
            !readPanelBool("profiler_overlay", prefs.panels.profilerOverlay) ||
            !readPanelBool("profiler_expanded", prefs.panels.profilerExpanded) ||
            !readPanelBool("show_gizmo", prefs.panels.showGizmo)) {
            result.warning = "invalid panel visibility flags; using factory defaults";
            return result;
        }
    }

    result.preferences = std::move(prefs);
    result.loadedFromFile = true;
    return result;
}

std::expected<void, std::string>
saveEditorPreferences(const fs::path& path, const EditorPreferences& preferences) {
    nlohmann::json root = {
        {"version", preferences.version},
        {"layout_version", preferences.layoutVersion},
        {"pure_viewport", preferences.pureViewport},
        {"preset_filename", sanitizeDisplayUtf8(preferences.presetFilename, 120u)},
        {"active_render_settings_page",
         sanitizeDisplayUtf8(preferences.activeRenderSettingsPage, 64u)},
        {"panels",
         {
             {"scene_view", preferences.panels.sceneView},
             {"hierarchy", preferences.panels.hierarchy},
             {"inspector", preferences.panels.inspector},
             {"render_settings", preferences.panels.renderSettings},
             {"renderer_info", preferences.panels.rendererInfo},
             {"content_browser", preferences.panels.contentBrowser},
             {"console", preferences.panels.console},
             {"profiler_overlay", preferences.panels.profilerOverlay},
             {"profiler_expanded", preferences.panels.profilerExpanded},
             {"show_gizmo", preferences.panels.showGizmo},
         }},
    };
    return atomicWriteTextFile(path, root.dump(2) + "\n");
}

LayoutIniLoadResult loadLayoutIni(const fs::path& path) {
    LayoutIniLoadResult result{};
    if (path.empty()) {
        return result;
    }
    std::error_code ec;
    if (!fs::exists(path, ec)) {
        return result;
    }
    if (ec || !fs::is_regular_file(path, ec)) {
        result.warning = "editor layout path is not a regular file; using default layout";
        return result;
    }
    const auto size = fs::file_size(path, ec);
    if (ec || size == 0u || size > kMaxLayoutIniBytes) {
        result.warning = "editor layout file is empty or oversized; using default layout";
        return result;
    }

    std::ifstream in(path, std::ios::binary);
    if (!in) {
        result.warning = "failed to open editor layout file; using default layout";
        return result;
    }
    std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (!in.eof() && in.fail()) {
        result.warning = "failed to read editor layout file; using default layout";
        return result;
    }
    if (raw.find('\0') != std::string::npos ||
        (raw.find("[Window]") == std::string::npos && raw.find("[Docking]") == std::string::npos)) {
        result.warning = "corrupted editor layout file; resetting to factory docking layout: " +
                         pathToUtf8(path);
        return result;
    }
    result.iniText = std::move(raw);
    return result;
}

std::expected<void, std::string> saveLayoutIni(const fs::path& path, std::string_view iniText) {
    return atomicWriteTextFile(path, iniText);
}

} // namespace ar::app
