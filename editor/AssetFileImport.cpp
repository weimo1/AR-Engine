#include "editor/AssetFileImport.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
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

std::atomic<std::uint64_t> g_stageNonce{1u};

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

std::filesystem::path makeUniqueFilePath(const std::filesystem::path& desired) {
    std::error_code ec;
    if (!std::filesystem::exists(desired, ec)) {
        return desired;
    }
    const auto parent = desired.parent_path();
    const auto stem = desired.stem().wstring();
    const auto ext = desired.extension().wstring();
    for (std::uint32_t idx = 1u; idx < 10000u; ++idx) {
        const auto candidate = parent / (stem + L"_" + std::to_wstring(idx) + ext);
        ec.clear();
        if (!std::filesystem::exists(candidate, ec)) {
            return candidate;
        }
    }
    return desired;
}

std::filesystem::path makeUniqueDirPath(const std::filesystem::path& desired) {
    std::error_code ec;
    if (!std::filesystem::exists(desired, ec)) {
        return desired;
    }
    const auto parent = desired.parent_path();
    const auto name = desired.filename().wstring();
    for (std::uint32_t idx = 1u; idx < 10000u; ++idx) {
        const auto candidate = parent / (name + L"_" + std::to_wstring(idx));
        ec.clear();
        if (!std::filesystem::exists(candidate, ec)) {
            return candidate;
        }
    }
    return desired;
}

std::filesystem::path makeSiblingTempPath(const std::filesystem::path& parent, const char* prefix) {
    const std::uint64_t nonce = g_stageNonce.fetch_add(1u, std::memory_order_relaxed);
    const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
    return parent / (std::string(prefix) + std::to_string(tick) + "_" + std::to_string(nonce));
}

struct GltfDependencyPlan {
    std::vector<std::pair<std::filesystem::path, std::filesystem::path>> deps; // (src, relUri)
    std::string error;
};

GltfDependencyPlan inspectGltfDependencies(const std::filesystem::path& gltfSource) {
    GltfDependencyPlan plan{};
    std::ifstream in(gltfSource, std::ios::binary);
    if (!in) {
        plan.error = "failed to open " + pathToUtf8(gltfSource.filename());
        return plan;
    }
    const auto doc = nlohmann::json::parse(in, nullptr, false);
    if (doc.is_discarded() || !doc.is_object()) {
        plan.error = "invalid glTF JSON in " + pathToUtf8(gltfSource.filename());
        return plan;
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
            plan.error =
                pathToUtf8(gltfSource.filename()) + ": unsafe dependency URI '" + rawUri + "'";
            return plan;
        }
        const std::filesystem::path depSrc = srcBase / relUri;
        std::error_code ec;
        if (!std::filesystem::is_regular_file(depSrc, ec) || ec) {
            plan.error =
                pathToUtf8(gltfSource.filename()) + ": missing companion file '" + rawUri + "'";
            return plan;
        }
        plan.deps.emplace_back(depSrc, relUri.lexically_normal());
    }
    return plan;
}

bool publishStagedFile(
    const std::filesystem::path& stagedFile,
    const std::filesystem::path& targetFile,
    bool allowOverwrite,
    std::string& outError) {
    std::error_code ec;
    std::filesystem::create_directories(targetFile.parent_path(), ec);
    if (ec) {
        outError = "failed to create destination directory: " + ec.message();
        return false;
    }
    if (std::filesystem::exists(targetFile, ec)) {
        if (!allowOverwrite) {
            outError = "destination already exists: " + pathToUtf8(targetFile.filename());
            return false;
        }
        const auto backup = makeSiblingTempPath(targetFile.parent_path(), ".ar_imp_bak_");
        std::filesystem::rename(targetFile, backup, ec);
        if (ec) {
            outError = "failed to stage overwrite backup: " + ec.message();
            return false;
        }
        std::filesystem::rename(stagedFile, targetFile, ec);
        if (ec) {
            std::error_code restoreErr;
            std::filesystem::rename(backup, targetFile, restoreErr);
            outError = "failed to publish imported file: " + ec.message();
            return false;
        }
        std::error_code cleanupErr;
        std::filesystem::remove(backup, cleanupErr);
        return true;
    }
    std::filesystem::rename(stagedFile, targetFile, ec);
    if (ec) {
        outError = "failed to publish imported file: " + ec.message();
        return false;
    }
    return true;
}

bool publishStagedDirectory(
    const std::filesystem::path& stagedDir,
    const std::filesystem::path& targetDir,
    bool allowOverwrite,
    std::string& outError) {
    std::error_code ec;
    if (std::filesystem::exists(targetDir, ec)) {
        if (!allowOverwrite) {
            outError = "destination directory already exists: " + pathToUtf8(targetDir.filename());
            return false;
        }
        const auto backup = makeSiblingTempPath(targetDir.parent_path(), ".ar_imp_dirbak_");
        std::filesystem::rename(targetDir, backup, ec);
        if (ec) {
            outError = "failed to backup existing asset folder: " + ec.message();
            return false;
        }
        std::filesystem::rename(stagedDir, targetDir, ec);
        if (ec) {
            std::error_code restoreErr;
            std::filesystem::rename(backup, targetDir, restoreErr);
            outError = "failed to publish staged glTF folder: " + ec.message();
            return false;
        }
        std::error_code cleanupErr;
        std::filesystem::remove_all(backup, cleanupErr);
        return true;
    }
    std::filesystem::rename(stagedDir, targetDir, ec);
    if (ec) {
        outError = "failed to publish staged glTF folder: " + ec.message();
        return false;
    }
    return true;
}

} // namespace

std::string AssetImportResult::summaryMessage() const {
    const auto st = outcome();
    if (st == AssetImportOutcome::Failed) {
        if (!errors.empty()) {
            return "Import failed: " + errors.front();
        }
        if (!skippedFiles.empty()) {
            return "Import skipped " + std::to_string(skippedFiles.size()) + " conflicting file(s)";
        }
        return "Import failed: no supported assets imported";
    }
    std::string msg =
        (st == AssetImportOutcome::Succeeded ? "Import succeeded: " : "Import partial: ") +
        std::to_string(importedRelativePaths.size()) + " asset(s)";
    if (copiedDependencyCount > 0u) {
        msg += " (+" + std::to_string(copiedDependencyCount) + " dep(s))";
    }
    if (!skippedFiles.empty()) {
        msg += ", " + std::to_string(skippedFiles.size()) + " skipped";
    }
    if (!errors.empty()) {
        msg += ", " + std::to_string(errors.size()) + " failed";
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
        result.emplace_back(first);
    } else {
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
    const std::filesystem::path& targetRelativeDir,
    AssetImportOptions options) {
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

        const std::string ext = toLowerAscii(pathToUtf8(src.extension()));
        if (ext == ".gltf") {
            // 1. Validate all external companion buffers/images up front before touching dstDir.
            const auto plan = inspectGltfDependencies(src);
            if (!plan.error.empty()) {
                out.errors.push_back(plan.error);
                continue;
            }

            if (options.isolateGltfDirectory) {
                std::filesystem::path targetSubdir = dstDir / src.stem();
                ec.clear();
                if (std::filesystem::exists(targetSubdir, ec)) {
                    if (options.conflictPolicy == ImportConflictPolicy::Skip) {
                        out.skippedFiles.push_back(pathToUtf8(src.filename()));
                        continue;
                    }
                    if (options.conflictPolicy == ImportConflictPolicy::Rename) {
                        targetSubdir = makeUniqueDirPath(targetSubdir);
                    }
                }

                // 2. Stage complete glTF + all companions into sibling temporary directory.
                const auto stageDir = makeSiblingTempPath(dstDir, ".ar_imp_stage_");
                auto cleanupStage = [&]() {
                    std::error_code rmErr;
                    std::filesystem::remove_all(stageDir, rmErr);
                };
                std::filesystem::create_directories(stageDir, ec);
                if (ec) {
                    out.errors.push_back("failed to create staging dir: " + ec.message());
                    continue;
                }
                std::filesystem::copy_file(
                    src,
                    stageDir / src.filename(),
                    std::filesystem::copy_options::overwrite_existing,
                    ec);
                if (ec) {
                    out.errors.push_back(
                        "failed to stage " + pathToUtf8(src.filename()) + ": " + ec.message());
                    cleanupStage();
                    continue;
                }
                bool depsOk = true;
                for (const auto& [depSrc, relUri] : plan.deps) {
                    const auto depStageDst = stageDir / relUri;
                    std::filesystem::create_directories(depStageDst.parent_path(), ec);
                    if (ec) {
                        out.errors.push_back("failed to stage dep dir: " + ec.message());
                        depsOk = false;
                        break;
                    }
                    std::filesystem::copy_file(
                        depSrc, depStageDst, std::filesystem::copy_options::overwrite_existing, ec);
                    if (ec) {
                        out.errors.push_back(
                            "failed to stage companion " + pathToUtf8(relUri) + ": " +
                            ec.message());
                        depsOk = false;
                        break;
                    }
                }
                if (!depsOk) {
                    cleanupStage();
                    continue;
                }

                // 3. Atomically publish staged directory into targetSubdir.
                std::string pubErr;
                if (!publishStagedDirectory(
                        stageDir,
                        targetSubdir,
                        options.conflictPolicy == ImportConflictPolicy::Overwrite,
                        pubErr)) {
                    cleanupStage();
                    out.errors.push_back(std::move(pubErr));
                    continue;
                }
                out.copiedDependencyCount += plan.deps.size();
                std::error_code relErr;
                const auto rel =
                    std::filesystem::relative(targetSubdir / src.filename(), assetRoot, relErr);
                if (!relErr && !rel.empty()) {
                    out.importedRelativePaths.push_back(rel.lexically_normal());
                }
                continue;
            }

            // Non-isolated flat import: check all conflicts (main + deps) upfront, stage every
            // file before publishing any, and roll back all published files if any step fails.
            const std::filesystem::path targetGltf = dstDir / src.filename();
            bool hasConflict = std::filesystem::exists(targetGltf, ec);
            for (const auto& [depSrc, relUri] : plan.deps) {
                (void)depSrc;
                if (std::filesystem::exists(dstDir / relUri, ec)) {
                    hasConflict = true;
                    break;
                }
            }
            if (hasConflict && options.conflictPolicy != ImportConflictPolicy::Overwrite) {
                out.skippedFiles.push_back(pathToUtf8(src.filename()));
                continue;
            }

            struct FlatStagedFile {
                std::filesystem::path stagedPath;
                std::filesystem::path targetPath;
                std::filesystem::path backupPath;
                bool published = false;
            };
            std::vector<FlatStagedFile> batch;
            batch.reserve(1u + plan.deps.size());

            auto cleanupAllStaged = [&]() {
                for (const auto& f : batch) {
                    std::error_code rmErr;
                    if (!f.stagedPath.empty()) {
                        std::filesystem::remove(f.stagedPath, rmErr);
                    }
                }
            };
            auto rollbackPublished = [&]() {
                for (auto it = batch.rbegin(); it != batch.rend(); ++it) {
                    if (!it->published) {
                        continue;
                    }
                    std::error_code rbErr;
                    std::filesystem::remove(it->targetPath, rbErr);
                    if (!it->backupPath.empty()) {
                        std::filesystem::rename(it->backupPath, it->targetPath, rbErr);
                    }
                    it->published = false;
                }
                cleanupAllStaged();
            };

            // Phase 1: stage main .gltf and all companion files completely before touching targets.
            bool stageOk = true;
            auto stageOne = [&](const std::filesystem::path& srcFile,
                                const std::filesystem::path& dstFile,
                                const char* prefix) {
                std::error_code stErr;
                std::filesystem::create_directories(dstFile.parent_path(), stErr);
                if (stErr) {
                    out.errors.push_back("failed to create dir: " + stErr.message());
                    stageOk = false;
                    return;
                }
                const auto tmp = makeSiblingTempPath(dstFile.parent_path(), prefix);
                std::filesystem::copy_file(
                    srcFile, tmp, std::filesystem::copy_options::overwrite_existing, stErr);
                if (stErr) {
                    std::error_code rmErr;
                    std::filesystem::remove(tmp, rmErr);
                    out.errors.push_back(
                        "failed to stage " + pathToUtf8(srcFile.filename()) + ": " +
                        stErr.message());
                    stageOk = false;
                    return;
                }
                batch.push_back(FlatStagedFile{tmp, dstFile, {}, false});
            };

            stageOne(src, targetGltf, ".ar_imp_flat_");
            for (const auto& [depSrc, relUri] : plan.deps) {
                if (!stageOk) {
                    break;
                }
                stageOne(depSrc, dstDir / relUri, ".ar_imp_flatdep_");
            }
            if (!stageOk) {
                cleanupAllStaged();
                continue;
            }

            // Phase 2: publish all staged files atomically with full rollback on any failure.
            const bool allowOverwrite = (options.conflictPolicy == ImportConflictPolicy::Overwrite);
            bool publishOk = true;
            for (auto& f : batch) {
                std::error_code pubEc;
                if (std::filesystem::exists(f.targetPath, pubEc)) {
                    if (!allowOverwrite) {
                        out.errors.push_back(
                            "destination already exists: " + pathToUtf8(f.targetPath.filename()));
                        publishOk = false;
                        break;
                    }
                    f.backupPath =
                        makeSiblingTempPath(f.targetPath.parent_path(), ".ar_imp_flatbak_");
                    std::filesystem::rename(f.targetPath, f.backupPath, pubEc);
                    if (pubEc) {
                        f.backupPath.clear();
                        out.errors.push_back("failed to backup existing file: " + pubEc.message());
                        publishOk = false;
                        break;
                    }
                }
                std::filesystem::rename(f.stagedPath, f.targetPath, pubEc);
                if (pubEc) {
                    if (!f.backupPath.empty()) {
                        std::error_code restoreErr;
                        std::filesystem::rename(f.backupPath, f.targetPath, restoreErr);
                        f.backupPath.clear();
                    }
                    out.errors.push_back("failed to publish staged file: " + pubEc.message());
                    publishOk = false;
                    break;
                }
                f.stagedPath.clear();
                f.published = true;
            }

            if (!publishOk) {
                rollbackPublished();
                continue;
            }
            // Commit succeeded: remove backup copies.
            for (const auto& f : batch) {
                if (!f.backupPath.empty()) {
                    std::error_code rmErr;
                    std::filesystem::remove(f.backupPath, rmErr);
                }
            }
            out.copiedDependencyCount += plan.deps.size();
            std::error_code relErr;
            const auto rel = std::filesystem::relative(targetGltf, assetRoot, relErr);
            if (!relErr && !rel.empty()) {
                out.importedRelativePaths.push_back(rel.lexically_normal());
            }
            continue;
        }

        // Single-file assets (.glb / .png / .jpg / .jpeg / .hdr).
        std::filesystem::path targetFile = dstDir / src.filename();
        ec.clear();
        if (std::filesystem::exists(targetFile, ec)) {
            std::error_code eqErr;
            if (std::filesystem::equivalent(src, targetFile, eqErr) && !eqErr) {
                out.skippedFiles.push_back(pathToUtf8(src.filename()));
                continue;
            }
            if (options.conflictPolicy == ImportConflictPolicy::Skip) {
                out.skippedFiles.push_back(pathToUtf8(src.filename()));
                continue;
            }
            if (options.conflictPolicy == ImportConflictPolicy::Rename) {
                targetFile = makeUniqueFilePath(targetFile);
            }
        }

        const auto stageFile = makeSiblingTempPath(dstDir, ".ar_imp_file_");
        std::filesystem::copy_file(
            src, stageFile, std::filesystem::copy_options::overwrite_existing, ec);
        if (ec) {
            out.errors.push_back(
                "failed to stage " + pathToUtf8(src.filename()) + ": " + ec.message());
            continue;
        }
        std::string pubErr;
        if (!publishStagedFile(
                stageFile,
                targetFile,
                options.conflictPolicy == ImportConflictPolicy::Overwrite,
                pubErr)) {
            std::error_code rmErr;
            std::filesystem::remove(stageFile, rmErr);
            out.errors.push_back(std::move(pubErr));
            continue;
        }
        std::error_code relErr;
        const auto rel = std::filesystem::relative(targetFile, assetRoot, relErr);
        if (!relErr && !rel.empty()) {
            out.importedRelativePaths.push_back(rel.lexically_normal());
        }
    }
    return out;
}

} // namespace ar::app
