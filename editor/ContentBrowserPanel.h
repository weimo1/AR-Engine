#pragma once

#include "runtime/PresentationTypes.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "editor/ThumbnailManager.h"
#include "render/scene/StaticRenderInput.h"
#include "runtime/EnvironmentTypes.h"
#include "scene/StaticScene.h"

namespace ar::app {

struct ContentBrowserItem {
    AssetEntryKind kind = AssetEntryKind::Texture;
    std::filesystem::path relativePath;
    std::filesystem::path parentRelativeDir;
    std::string displayName;
    std::string relativeUtf8;
    std::int64_t mtimeTicks = 0;
    std::uint64_t fileSize = 0u;
    std::uint64_t contentFingerprint = 0u;
};

struct ContentBrowserSpawnAction {
    std::filesystem::path assetRef;
    std::string name;
    scene::Transform localTransform{};
};

struct ContentBrowserActions {
    std::optional<ContentBrowserSpawnAction> spawnMesh;
    std::optional<runtime::EnvironmentRequest> loadEnvironment;
    bool refreshThumbnails = false;
    bool requestImportAssets = false;
    std::filesystem::path importTargetRelativeDir;
    std::optional<std::string> statusMessage;
    bool statusOk = true;
};

// Standalone Content Browser panel owning directory tree navigation, breadcrumbs, search/filter,
// thumbnail size slider, grid/list mode, selection state, and drag-drop / double-click actions.
class ContentBrowserPanel {
public:
    void setAssetRoot(const std::filesystem::path& assetRoot);
    void refresh();
    void selectAsset(const std::filesystem::path& relativePath);

    void draw(
        bool* open,
        const std::filesystem::path& assetRoot,
        const render::StaticCamera& activeCamera,
        const runtime::SkySettings& activeSkySettings,
        ThumbnailManager& thumbnails,
        ContentBrowserActions& outActions);

    [[nodiscard]] const std::filesystem::path& currentDirectory() const noexcept {
        return m_currentDir;
    }
    [[nodiscard]] const std::string& selectedAssetKey() const noexcept {
        return m_selectedKey;
    }
    [[nodiscard]] std::size_t totalAssetCount() const noexcept {
        return m_items.size();
    }
    [[nodiscard]] float thumbnailSizePx() const noexcept {
        return m_thumbnailSizePx;
    }
    void setThumbnailSizePx(float px) noexcept;
    void setCurrentDirectory(const std::filesystem::path& relativeDir);

private:
    void drawFolderTreeNode(const std::filesystem::path& dirRel, const std::string& label);

    std::filesystem::path m_assetRoot;
    std::filesystem::path m_currentDir;
    std::vector<std::filesystem::path> m_directories;
    std::vector<ContentBrowserItem> m_items;
    bool m_scanned = false;

    std::array<char, 128> m_searchBuf{};
    std::array<char, 64> m_newFolderBuf{};
    int m_typeFilter = 0; // 0=All, 1=Mesh, 2=HDR, 3=Tex
    bool m_listView = false;
    float m_thumbnailSizePx = 88.F;
    std::string m_selectedKey;
};

} // namespace ar::app
