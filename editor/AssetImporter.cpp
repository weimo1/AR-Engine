#include "editor/AssetImporter.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <nlohmann/json.hpp>
#include <set>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <commdlg.h>
#endif

namespace ar::app {
namespace {

std::string toLowerAscii(std::string s) {
    std::ranges::transform(
        s, s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string pathToUtf8(const std::filesystem::path& p) {
    const auto u8 = p.generic_u8string();
    return std::string(u8.begin(), u8.end());
}

bool isSafeRelativeSubpath(const std::filesystem::path& rel) {
    if (rel.empty() || rel.is_absolute()) {
        return false;
    }
    const auto norm = rel.lexically_normal();
    for (const auto& part : norm) {
        if (part == "..") {
            return false;
        }
    }
    return true;
}

std::string decodePercentUri(std::string_view uri) {
    std::string out;
    out.reserve(uri.size());
    for (std::size_t i = 0u; i < uri.size(); ++i) {
        if (uri[i] == '%' && i + 2u < uri.size()) {
            auto hexVal = [](char c) -> int {
                if (c >= '0' && c <= '9') {
                    return c - '0';
                }
                if (c >= 'a' && c <= 'f') {
                    return 10 + (c - 'a');
                }
                if (c >= 'A' && c <= 'F') {
                    return 10 + (c - 'A');
                }
                return -1;
            };
            const int hi = hexVal(uri[i + 1u]);
            const int lo = hexVal(uri[i + 2u]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2u;
                continue;
            }
        }
        out.push_back(uri[i]);
    }
    return out;
}

bool copyFileOverwriteIfDifferent(
    const std::filesystem::path& src, const std::filesystem::path& dst, std::string& outError) {
    std::error_code ec;
    if (std::filesystem::exists(dst, ec) && !ec) {
        std::error_code eqErr;
        if (std::filesystem::equivalent(src, dst, eqErr) && !eqErr) {
            return true;
        }
    }
    std::filesystem::create_directories(dst.parent_path(), ec);
    if (ec) {
        outError = "failed to create directory: " + pathToUtf8(dst.parent_path());
        return false;
    }
    std::filesystem::copy_file(src, dst, std::filesystem::copy_options::overwrite_existing, ec);
    if (ec) {
        outError = "failed to copy " + pathToUtf8(src.filename()) + ": " + ec.message();
        return false;
    }
    return true;
}

void copyGltfDependencies(
    const std::filesystem::path& gltfSource,
    const std::filesystem::path& dstDir,
    std::size_t& copiedDeps,
    std::vector<std::string>& errors) {
    std::ifstream in(gltfSource, std::ios::binary);
    if (!in) {
        return;
    }
    const auto doc = nlohmann::json::parse(in, nullptr, false);
    if (doc.is_discarded() || !doc.is_object()) {
        return;
    }

    std::set<std::string> uris;
    const auto collectArray = [&](const char* key) {
        const auto it = doc.find(key);
        if (it == doc.end() || !it->is_array()) {
            return;
        }
        for (const auto& elem : *it) {
            if (!elem.is_object()) {
                continue;
            }
            const auto uriIt = elem.find("uri");
            if (uriIt == elem.end() || !uriIt->is_string()) {
                continue;
            }
            const std::string uri = uriIt->get<std::string>();
            if (uri.empty() || uri.rfind("data:", 0u) == 0u) {
                continue;
            }
            uris.insert(uri);
        }
    };
    collectArray("buffers");
    collectArray("images");

    const std::filesystem::path srcBase = gltfSource.parent_path();
    for (const auto& rawUri : uris) {
        const std::string decoded = decodePercentUri(rawUri);
        const std::filesystem::path relUri(std::u8string(decoded.begin(), decoded.end()));
        if (!isSafeRelativeSubpath(relUri)) {
            errors.push_back(
                pathToUtf8(gltfSource.filename()) + ": skipped unsafe dependency URI '" + rawUri +
                "'");
            continue;
        }
        const std::filesystem::path depSrc = srcBase / relUri;
        std::error_code ec;
        if (!std::filesystem::is_regular_file(depSrc, ec) || ec) {
            errors.push_back(
                pathToUtf8(gltfSource.filename()) + ": missing companion file '" + rawUri + "'");
            continue;
        }
        const std::filesystem::path depDst = dstDir / relUri;
        std::string copyErr;
        if (copyFileOverwriteIfDifferent(depSrc, depDst, copyErr)) {
            ++copiedDeps;
        } else {
            errors.push_back(std::move(copyErr));
        }
    }
}

} // namespace

std::string AssetImportResult::summaryMessage() const {
    if (importedRelativePaths.empty()) {
        if (!errors.empty()) {
            return "Import failed: " + errors.front();
        }
        return "No supported assets imported";
    }
    std::string msg = "Imported " + std::to_string(importedRelativePaths.size()) + " asset(s)";
    if (copiedDependencyCount > 0u) {
        msg += " (+" + std::to_string(copiedDependencyCount) + " glTF dep(s))";
    }
    if (!errors.empty()) {
        msg += " with " + std::to_string(errors.size()) + " warning(s)";
    }
    return msg;
}

bool isSupportedImportExtension(const std::filesystem::path& path) {
    const std::string ext = toLowerAscii(pathToUtf8(path.extension()));
    return ext == ".gltf" || ext == ".glb" || ext == ".png" || ext == ".jpg" || ext == ".jpeg" ||
           ext == ".hdr";
}

std::vector<std::filesystem::path> pickAssetFilesNative(const std::filesystem::path& initialDir) {
    std::vector<std::filesystem::path> result;
#if defined(_WIN32)
    std::vector<wchar_t> buffer(65536u, L'\0');
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = GetActiveWindow();
    ofn.lpstrFilter = L"All Supported Assets (*.gltf;*.glb;*.png;*.jpg;*.jpeg;*.hdr)\0"
                      L"*.gltf;*.glb;*.png;*.jpg;*.jpeg;*.hdr\0"
                      L"3D Models (*.gltf;*.glb)\0*.gltf;*.glb\0"
                      L"Textures (*.png;*.jpg;*.jpeg)\0*.png;*.jpg;*.jpeg\0"
                      L"HDR Environments (*.hdr)\0*.hdr\0"
                      L"All Files (*.*)\0*.*\0";
    ofn.nFilterIndex = 1u;
    ofn.lpstrFile = buffer.data();
    ofn.nMaxFile = static_cast<DWORD>(buffer.size());
    ofn.lpstrTitle = L"Import Assets into AR Engine";
    std::wstring initDirW;
    std::error_code ec;
    if (!initialDir.empty() && std::filesystem::is_directory(initialDir, ec) && !ec) {
        initDirW = initialDir.wstring();
        ofn.lpstrInitialDir = initDirW.c_str();
    }
    ofn.Flags = OFN_EXPLORER | OFN_ALLOWMULTISELECT | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST |
                OFN_NOCHANGEDIR;

    if (GetOpenFileNameW(&ofn) == FALSE) {
        return result;
    }

    const wchar_t* p = buffer.data();
    const std::wstring first(p);
    p += first.size() + 1u;
    if (*p == L'\0') {
        // Single file selected: `first` is the full path.
        result.emplace_back(first);
    } else {
        // Multiple files selected: `first` is directory, followed by null-terminated filenames.
        const std::filesystem::path dir(first);
        while (*p != L'\0') {
            const std::wstring name(p);
            result.push_back(dir / name);
            p += name.size() + 1u;
        }
    }
#else
    (void)initialDir;
#endif
    return result;
}

AssetImportResult importAssetFiles(
    const std::vector<std::filesystem::path>& sourceFiles,
    const std::filesystem::path& assetRoot,
    const std::filesystem::path& targetRelativeDir) {
    AssetImportResult out{};
    if (assetRoot.empty()) {
        out.errors.push_back("asset root is not configured");
        return out;
    }
    if (!targetRelativeDir.empty() && !isSafeRelativeSubpath(targetRelativeDir)) {
        out.errors.push_back("target subdirectory is outside asset root");
        return out;
    }

    const std::filesystem::path dstDir =
        targetRelativeDir.empty() ? assetRoot : (assetRoot / targetRelativeDir);
    std::error_code ec;
    std::filesystem::create_directories(dstDir, ec);
    if (ec) {
        out.errors.push_back("failed to create target directory: " + pathToUtf8(dstDir));
        return out;
    }

    for (const auto& src : sourceFiles) {
        ec.clear();
        if (!std::filesystem::is_regular_file(src, ec) || ec) {
            out.errors.push_back("file not found: " + pathToUtf8(src));
            continue;
        }
        if (!isSupportedImportExtension(src)) {
            out.errors.push_back("unsupported asset type: " + pathToUtf8(src.filename()));
            continue;
        }
        const std::filesystem::path dst = dstDir / src.filename();
        std::string copyErr;
        if (!copyFileOverwriteIfDifferent(src, dst, copyErr)) {
            out.errors.push_back(std::move(copyErr));
            continue;
        }
        const std::string ext = toLowerAscii(pathToUtf8(src.extension()));
        if (ext == ".gltf") {
            copyGltfDependencies(src, dstDir, out.copiedDependencyCount, out.errors);
        }
        std::error_code relErr;
        const auto rel = std::filesystem::relative(dst, assetRoot, relErr);
        if (!relErr && !rel.empty()) {
            out.importedRelativePaths.push_back(rel.lexically_normal());
        }
    }
    return out;
}

} // namespace ar::app
