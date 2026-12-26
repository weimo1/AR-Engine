#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

#include "InstanceGpu.h"
#include "TemporalGpu.h"
#include "core/Error.h"
#include "render/View.h"
#include "rhi/Handles.h"
#include "rhi/Queue.h"
#include "rhi/Types.h"

namespace ar::rhi {
class Device;
} // namespace ar::rhi

namespace ar::render {

struct ViewHistoryBeginRequest {
    ViewHistoryKey key{};
    std::uint64_t sceneGeneration = 0u;
    rhi::Extent2D extent{};
    CameraData unjitteredCamera{};
    TemporalSettings settings{};
    bool cameraCut = false;
    bool isFinalView = true;
    std::uint32_t aaModeTag = 0u;
    bool needsObjectHistory = false;
    bool needsJitter = false;
    bool needsColorHistory = false;
    bool needsDepthHistory = false;
    std::span<const gpu::InstanceGpu> currentInstances{};
    std::span<const std::uint64_t> currentObjectIds{};

    [[nodiscard]] bool needsHistoryImages() const noexcept {
        return needsColorHistory || needsDepthHistory;
    }
};

// Non-owning per-frame view lease resolved before RenderGraph recording.
// Separates CPU history availability (camera / object transforms) from GPU physical history image
// readability (HDR color / reference depth) so future consumers (TA-04+) never conflate them.
struct ViewHistoryLease {
    bool hasPreviousCamera = false;
    bool hasPreviousObjectTransforms = false;
    bool hasReadableColorHistory = false;
    bool hasReadableDepthHistory = false;
    HistoryResetReason resetReason = HistoryResetReason::None;
    CameraData previousCamera{};
    glm::vec2 previousJitterPixels{0.0F, 0.0F};
    glm::vec2 activeJitterPixels{0.0F, 0.0F};
    std::uint32_t activeJitterPhase = 0u;
    std::uint32_t historyAge = 0u;
    rhi::ImageHandle readHdrHistory{};
    rhi::ImageHandle readDepthHistory{};
    rhi::ImageHandle writeHdrHistory{};
    rhi::ImageHandle writeDepthHistory{};
};

// Private per-renderer cross-frame view history owner (TA-03).
// Strict two-phase publication (PublishedState vs PendingCandidate):
// - Preparation never mutates or retires already-published camera, object transforms, jitter phase,
//   incarnation tracking, or physical history images.
// - commitPendingFrame(syncPoint) atomically swaps in staged state and retires obsolete images ONLY
//   after real GPU submission succeeds (noexcept, zero heap allocation).
// - abortPendingFrame() / abortView() discards staged candidates and preserves prior published
//   state intact.
// - destroyView() safely defers teardown if the key is currently referenced by an active frame.
class ViewHistoryStore {
public:
    explicit ViewHistoryStore(rhi::Device& device) noexcept;
    ~ViewHistoryStore();

    ViewHistoryStore(const ViewHistoryStore&) = delete;
    ViewHistoryStore& operator=(const ViewHistoryStore&) = delete;

    // Resolves previous committed camera/transforms/images for `request` and stages a candidate
    // snapshot for the current frame. Only fills `outPrevTransforms` and builds candidate object
    // transform history when `request.needsObjectHistory == true`.
    // Rejects duplicate history writers for the same ViewHistoryKey within one frame.
    [[nodiscard]] std::expected<ViewHistoryLease, core::Error> beginView(
        const ViewHistoryBeginRequest& request,
        std::vector<gpu::InstancePrevTransformGpu>& outPrevTransforms);

    // O(1) disabled-path registration when temporal consumers are inactive for `key`.
    // - If `key` has no existing state, does nothing (zero allocations, zero O(N) work).
    // - If `key` had prior published history or physical images, stages a lightweight disable
    //   candidate that retires images and invalidates history ONLY upon commitPendingFrame();
    //   cancelling the frame preserves prior published state intact.
    [[nodiscard]] std::expected<bool, core::Error> stageViewDisabled(ViewHistoryKey key);

    // Publishes all staged view candidates atomically after GPU submission succeeds.
    // Even if presentation later fails, GPU reads/writes belong to `submitted`.
    void commitPendingFrame(rhi::SyncPoint submitted) noexcept;

    // Drops all staged view candidates without modifying published camera, object transforms,
    // jitter phase, or published physical history images.
    void abortPendingFrame() noexcept;

    // Drops only one staged view candidate (used if renderView fails mid-setup before addToGraph
    // succeeds).
    void abortView(ViewHistoryKey key) noexcept;

    // Destroys all cross-frame state owned by `key`. If `key` is active in the current recording
    // frame, marks destruction deferred until commitPendingFrame()/abortPendingFrame()/abortView()
    // completes so active RenderGraph handles remain valid.
    void destroyView(ViewHistoryKey key) noexcept;

    // Releases all views and retires physical resources (called during Renderer::close()).
    void releaseAll() noexcept;

    [[nodiscard]] ViewHistoryStats stats(ViewHistoryKey key) const noexcept;
    [[nodiscard]] std::size_t activeViewCount() const noexcept {
        return m_views.size();
    }
    [[nodiscard]] std::size_t totalLiveImagePairs() const noexcept;
    [[nodiscard]] std::uint64_t totalEstimatedVramBytes() const noexcept;
    [[nodiscard]] std::uint64_t totalObjectHistoryCopies() const noexcept {
        return m_totalObjectHistoryCopies;
    }

private:
    struct KeyHash {
        std::size_t operator()(ViewHistoryKey k) const noexcept {
            const std::uint64_t mixed =
                (static_cast<std::uint64_t>(k.viewId) * 0x9E3779B97F4A7C15ull) ^ k.incarnation;
            return static_cast<std::size_t>(mixed ^ (mixed >> 33u));
        }
    };

    struct PrevObjectTransform {
        glm::mat4 modelMatrix{1.0F};
        std::uint32_t firstIndex = 0u;
        std::uint32_t indexCount = 0u;
        std::int32_t vertexOffset = 0;
    };

    struct HistoryImagePair {
        rhi::ImageHandle hdrColor{};
        rhi::ImageHandle refDepth{};
        rhi::Extent2D extent{};
        rhi::SyncPoint lastWriteSync{};
        rhi::SyncPoint lastReadSync{};
        bool inUseByPendingFrame = false;

        [[nodiscard]] bool valid() const noexcept {
            return hdrColor.valid() && refDepth.valid();
        }
    };

    struct PublishedState {
        bool hasCamera = false;
        bool hasObjectTransforms = false;
        bool wasDisabled = false;
        std::uint64_t sceneGeneration = 0u;
        rhi::Extent2D extent{};
        std::uint32_t aaModeTag = 0u;
        std::uint64_t historyAge = 0u;
        std::uint32_t nextJitterPhase = 0u;
        HistoryResetReason lastResetReason = HistoryResetReason::FirstFrame;
        CameraData unjitteredCamera{};
        glm::vec2 jitterPixels{0.0F, 0.0F};
        std::unordered_map<std::uint64_t, PrevObjectTransform> objectTransforms;
        std::optional<std::size_t> imageSlot;
        std::uint64_t lastPreparedObjectCount = 0u;
        std::uint64_t totalObjectHistoryCopies = 0u;
    };

    struct IncarnationRecord {
        std::uint64_t committed = 0u;
        bool hasCommitted = false;
    };

    struct PendingCandidate {
        bool active = false;
        bool createdEntry = false;
        bool createdIncarnationEntry = false;
        bool disableOnly = false;
        bool willPublishCamera = false;
        bool willPublishTransforms = false;
        bool advanceJitter = false;
        bool resetOccurred = false;
        bool retireMismatchedImagesOnCommit = false;
        bool retireAllImagesOnCommit = false;
        HistoryResetReason resetReason = HistoryResetReason::None;
        std::uint64_t sceneGeneration = 0u;
        rhi::Extent2D extent{};
        std::uint32_t aaModeTag = 0u;
        std::uint32_t nextJitterPhase = 0u;
        CameraData unjitteredCamera{};
        glm::vec2 jitterPixels{0.0F, 0.0F};
        std::unordered_map<std::uint64_t, PrevObjectTransform> objectTransforms;
        std::uint64_t preparedObjectCount = 0u;
        std::optional<std::size_t> readImageSlot;
        std::optional<std::size_t> reusedWriteSlot;
        std::optional<HistoryImagePair> stagedNewPair;
    };

    struct ViewState {
        PublishedState published;
        std::vector<HistoryImagePair> imagePool;
        PendingCandidate pending;
        bool destroyDeferred = false;
    };

    void retireImagePair(HistoryImagePair& pair) noexcept;
    void retireMismatchedImages(ViewState& state, rhi::Extent2D extent) noexcept;
    void retireAllImages(ViewState& state) noexcept;
    void discardCandidate(ViewState& state) noexcept;
    void finalizeDeferredDestroy(ViewHistoryKey key) noexcept;

    [[nodiscard]] std::expected<HistoryImagePair, core::Error>
    createImagePair(rhi::Extent2D extent);

    struct AcquiredWriteTarget {
        std::optional<std::size_t> reusedPoolSlot;
        std::optional<HistoryImagePair> stagedNewPair;
        bool retireMismatchedOnCommit = false;
        rhi::ImageHandle hdrColor{};
        rhi::ImageHandle refDepth{};
    };

    [[nodiscard]] std::expected<AcquiredWriteTarget, core::Error>
    prepareWriteImageTarget(const ViewState& state, rhi::Extent2D extent);

    rhi::Device& m_device;
    std::unordered_map<ViewHistoryKey, ViewState, KeyHash> m_views;
    // Tracks the latest COMMITTED incarnation observed per viewId to classify recreated views.
    // Nodes are pre-created during beginView() so commitPendingFrame() performs zero allocations.
    std::unordered_map<std::uint32_t, IncarnationRecord> m_latestIncarnationByViewId;
    std::vector<ViewHistoryKey> m_pendingKeys;
    std::uint64_t m_totalObjectHistoryCopies = 0u;
};

} // namespace ar::render
