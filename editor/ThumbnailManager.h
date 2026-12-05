#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/Error.h"
#include "rhi/Overlay.h"

namespace ar::app {

enum class AssetEntryKind : std::uint8_t {
    Folder = 0u,
    Mesh = 1u,
    Hdr = 2u,
    Texture = 3u,
};

enum class ThumbnailState : std::uint8_t {
    Unloaded = 0u,
    Pending = 1u,
    Ready = 2u,
    Failed = 3u,
};

struct ThumbnailView {
    ThumbnailState state = ThumbnailState::Unloaded;
    rhi::OverlayTextureId texture{};
    std::string errorMessage;
};

struct ThumbnailStats {
    std::size_t cachedCount = 0u;
    std::size_t pendingCount = 0u;
    std::size_t readyCount = 0u;
    std::size_t failedCount = 0u;
    std::uint64_t evictedCount = 0u;
};

// Generates a 128x128 sRGB RGBA8 thumbnail for PNG/JPG textures, HDR panoramas, or glTF meshes.
// Pure CPU so it can be unit-tested without a GPU and uploaded through RHI OverlayTexture.
[[nodiscard]] std::expected<rhi::OverlayTextureDesc, std::string> generateAssetThumbnailPixels(
    const std::filesystem::path& assetRoot,
    const std::filesystem::path& relativePath,
    AssetEntryKind kind,
    std::uint32_t sizePx = 128u);

// Manages budgeted thumbnail generation, file-stamp invalidation, LRU eviction, and safe GPU
// texture retirement via RuntimeSession::registerOverlayTexture / unregisterOverlayTexture.
class ThumbnailManager {
public:
    using RegisterFn = std::function<std::expected<rhi::OverlayTextureId, core::Error>(
        const rhi::OverlayTextureDesc&)>;
    using UnregisterFn = std::function<std::expected<void, core::Error>(rhi::OverlayTextureId)>;

    static constexpr std::size_t kDefaultMaxCached = 48u;
    static constexpr std::size_t kDefaultPerFrameBudget = 2u;

    explicit ThumbnailManager(
        std::size_t maxCached = kDefaultMaxCached,
        std::size_t perFrameBudget = kDefaultPerFrameBudget) noexcept;

    void
    setAssetRoot(const std::filesystem::path& assetRoot, const UnregisterFn& unregisterFn = {});
    void invalidateAll(const UnregisterFn& unregisterFn = {});
    void shutdown(const UnregisterFn& unregisterFn = {});

    // Marks an asset as visible in the current UI frame so it gets priority in the queue and stays
    // hot in the LRU cache.
    [[nodiscard]] ThumbnailView requestVisible(
        const std::filesystem::path& relativePath,
        AssetEntryKind kind,
        std::int64_t mtimeTicks,
        std::uint64_t fileSize);

    // Processes up to perFrameBudget pending thumbnails, uploading them through registerFn and
    // evicting LRU entries via unregisterFn when capacity is reached.
    std::size_t pump(const RegisterFn& registerFn, const UnregisterFn& unregisterFn);

    [[nodiscard]] ThumbnailStats stats() const noexcept;

private:
    struct Entry {
        std::filesystem::path relativePath;
        AssetEntryKind kind = AssetEntryKind::Texture;
        std::int64_t mtimeTicks = 0;
        std::uint64_t fileSize = 0u;
        ThumbnailState state = ThumbnailState::Unloaded;
        rhi::OverlayTextureId texture{};
        std::string errorMessage;
        std::uint64_t lastUsedFrame = 0u;
    };

    void evictIfNeeded(const UnregisterFn& unregisterFn);

    std::filesystem::path m_assetRoot;
    std::size_t m_maxCached = kDefaultMaxCached;
    std::size_t m_perFrameBudget = kDefaultPerFrameBudget;
    std::uint64_t m_frameCounter = 1u;
    std::uint64_t m_evictedCount = 0u;
    std::unordered_map<std::string, Entry> m_entries;
    std::vector<std::string> m_pendingQueue;
};

} // namespace ar::app
