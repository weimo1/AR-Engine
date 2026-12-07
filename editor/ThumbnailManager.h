#pragma once

#include "runtime/PresentationTypes.h"
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "core/Error.h"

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
    runtime::OverlayTextureId texture{};
    std::string errorMessage;
};

struct ThumbnailStats {
    std::size_t cachedCount = 0u;
    std::size_t pendingCount = 0u;
    std::size_t readyCount = 0u;
    std::size_t failedCount = 0u;
    std::uint64_t evictedCount = 0u;
};

// Computes a 64-bit invalidation fingerprint for an asset. For .gltf files, folds the (mtime, size)
// of external companion buffers/images into the fingerprint so modifying a referenced PNG or .bin
// invalidates the cached thumbnail even when the .gltf file itself is untouched.
[[nodiscard]] std::uint64_t computeAssetContentFingerprint(
    const std::filesystem::path& assetRoot,
    const std::filesystem::path& relativePath,
    AssetEntryKind kind,
    std::int64_t mtimeTicks,
    std::uint64_t fileSize);

// Generates a 128x128 sRGB RGBA8 thumbnail for PNG/JPG textures, HDR panoramas, or glTF meshes.
// Pure CPU so it can run on a background worker thread and be unit-tested without a GPU.
[[nodiscard]] std::expected<runtime::OverlayTextureDesc, std::string> generateAssetThumbnailPixels(
    const std::filesystem::path& assetRoot,
    const std::filesystem::path& relativePath,
    AssetEntryKind kind,
    std::uint32_t sizePx = 128u);

// Manages background-threaded thumbnail generation, dependency-aware invalidation, thrash-safe LRU
// eviction, and GPU texture retirement via RuntimeSession::registerOverlayTexture /
// unregisterOverlayTexture.
class ThumbnailManager {
public:
    using RegisterFn = std::function<std::expected<runtime::OverlayTextureId, core::Error>(
        const runtime::OverlayTextureDesc&)>;
    using UnregisterFn = std::function<std::expected<void, core::Error>(runtime::OverlayTextureId)>;

    static constexpr std::size_t kDefaultMaxCached = 48u;
    static constexpr std::size_t kDefaultPerFrameBudget = 2u;

    explicit ThumbnailManager(
        std::size_t maxCached = kDefaultMaxCached,
        std::size_t perFrameBudget = kDefaultPerFrameBudget,
        bool asyncWorker = true);
    ~ThumbnailManager();

    ThumbnailManager(const ThumbnailManager&) = delete;
    ThumbnailManager& operator=(const ThumbnailManager&) = delete;

    void
    setAssetRoot(const std::filesystem::path& assetRoot, const UnregisterFn& unregisterFn = {});
    void invalidateAll(const UnregisterFn& unregisterFn = {});
    void shutdown(const UnregisterFn& unregisterFn = {});

    // Marks an asset as visible in the current UI frame so it gets priority in the queue and stays
    // protected from same-frame LRU thrashing. `contentFingerprint` can be a precomputed 64-bit
    // stamp (e.g. from computeAssetContentFingerprint); when 0, falls back to (mtimeTicks,
    // fileSize).
    [[nodiscard]] ThumbnailView requestVisible(
        const std::filesystem::path& relativePath,
        AssetEntryKind kind,
        std::int64_t mtimeTicks,
        std::uint64_t fileSize,
        std::uint64_t contentFingerprint = 0u);

    // Dispatches pending jobs to the background worker and uploads up to perFrameBudget completed
    // thumbnails via registerFn, retiring evicted textures through unregisterFn.
    std::size_t pump(const RegisterFn& registerFn, const UnregisterFn& unregisterFn);

    // Blocks until currently queued background jobs complete (used by deterministic tests).
    void waitForBackgroundJobs();

    [[nodiscard]] ThumbnailStats stats() const noexcept;

private:
    struct Entry {
        std::filesystem::path relativePath;
        AssetEntryKind kind = AssetEntryKind::Texture;
        std::int64_t mtimeTicks = 0;
        std::uint64_t fileSize = 0u;
        std::uint64_t contentFingerprint = 0u;
        ThumbnailState state = ThumbnailState::Unloaded;
        runtime::OverlayTextureId texture{};
        std::string errorMessage;
        std::uint64_t lastUsedFrame = 0u;
        bool inFlight = false;
    };

    struct JobRequest {
        std::uint64_t generation = 0u;
        std::string key;
        std::filesystem::path assetRoot;
        std::filesystem::path relativePath;
        AssetEntryKind kind = AssetEntryKind::Texture;
        std::uint64_t contentFingerprint = 0u;
    };

    struct JobResult {
        std::uint64_t generation = 0u;
        std::string key;
        std::uint64_t contentFingerprint = 0u;
        std::expected<runtime::OverlayTextureDesc, std::string> pixels;
    };

    void workerLoop();
    void stopWorker();
    void startWorkerIfNeeded();
    bool evictIfNeeded(const UnregisterFn& unregisterFn, const std::string& protectedKey);

    std::filesystem::path m_assetRoot;
    std::size_t m_maxCached = kDefaultMaxCached;
    std::size_t m_perFrameBudget = kDefaultPerFrameBudget;
    bool m_asyncWorker = true;
    std::uint64_t m_frameCounter = 1u;
    std::uint64_t m_generation = 1u;
    std::uint64_t m_evictedCount = 0u;
    std::unordered_map<std::string, Entry> m_entries;
    std::vector<std::string> m_pendingQueue;

    mutable std::mutex m_workerMutex;
    std::condition_variable m_workerCv;
    std::condition_variable m_idleCv;
    std::vector<JobRequest> m_workerQueue;
    std::vector<JobResult> m_completedQueue;
    bool m_workerRunning = false;
    bool m_workerStop = false;
    bool m_workerBusy = false;
    std::thread m_workerThread;
};

} // namespace ar::app
