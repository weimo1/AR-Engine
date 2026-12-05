#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <vector>

namespace ar::app {

struct AssetImportResult {
    std::vector<std::filesystem::path> importedRelativePaths;
    std::size_t copiedDependencyCount = 0u;
    std::vector<std::string> errors;

    [[nodiscard]] bool anyImported() const noexcept {
        return !importedRelativePaths.empty();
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

// Copies selected external assets into `assetRoot / targetRelativeDir`.
// For .gltf files, automatically parses external `buffers[*].uri` and `images[*].uri` references
// (excluding data: URIs and path-traversal entries) and copies companion .bin / texture files while
// preserving their relative subdirectory layout.
[[nodiscard]] AssetImportResult importAssetFiles(
    const std::vector<std::filesystem::path>& sourceFiles,
    const std::filesystem::path& assetRoot,
    const std::filesystem::path& targetRelativeDir = {});

} // namespace ar::app
