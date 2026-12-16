#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <vector>

namespace ar::app {

enum class ImportConflictPolicy {
    Rename,
    Skip,
    Overwrite,
};

struct AssetImportOptions {
    ImportConflictPolicy conflictPolicy = ImportConflictPolicy::Rename;
    // Isolate each imported .gltf and its companion .bin/textures into its own subfolder
    // (<targetDir>/<stem>/) so two models referencing "textures/basecolor.png" never clobber each
    // other.
    bool isolateGltfDirectory = true;
};

enum class AssetImportOutcome {
    Succeeded,
    Partial,
    Failed,
};

struct AssetImportResult {
    std::vector<std::filesystem::path> importedRelativePaths;
    std::vector<std::string> skippedFiles;
    std::size_t copiedDependencyCount = 0u;
    std::vector<std::string> errors;

    [[nodiscard]] bool anyImported() const noexcept {
        return !importedRelativePaths.empty();
    }

    [[nodiscard]] AssetImportOutcome outcome() const noexcept {
        if (!importedRelativePaths.empty()) {
            return (errors.empty() && skippedFiles.empty()) ? AssetImportOutcome::Succeeded
                                                            : AssetImportOutcome::Partial;
        }
        return AssetImportOutcome::Failed;
    }

    [[nodiscard]] std::string summaryMessage() const;
};

// Returns true if the file extension is a supported importable asset (.gltf, .glb, .png, .jpg,
// .jpeg, .hdr).
[[nodiscard]] bool isSupportedImportExtension(const std::filesystem::path& path);

// Opens the native OS multi-file picker for meshes (.gltf/.glb), textures (.png/.jpg/.jpeg), and
// HDR environments (.hdr). Returns an empty vector if cancelled. Preserves current working dir.
[[nodiscard]] std::vector<std::filesystem::path>
pickAssetFilesNative(const std::filesystem::path& initialDir = {});

// Transactionally imports external assets into `assetRoot / targetRelativeDir`.
// Stages files (including all .gltf companion buffers/images) in a sibling temporary directory
// before publishing so failures or missing dependencies never leave partial assets or clobber
// existing files.
[[nodiscard]] AssetImportResult importAssetFiles(
    const std::vector<std::filesystem::path>& sourceFiles,
    const std::filesystem::path& assetRoot,
    const std::filesystem::path& targetRelativeDir = {},
    AssetImportOptions options = {});

} // namespace ar::app
