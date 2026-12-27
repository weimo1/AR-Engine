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
#include "frame/HistoryImagePool.h"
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
    std::uint32_t gtaoModeTag = 0u;
    bool needsObjectHistory = false;
    bool needsJitter = false;
    bool needsColorHistory = false;
    bool needsDepthHistory = false;
    bool needsAoHistory = false;
    bool needsAoPhase = false;
    bool aoPhasePaused = false;
    std::optional<std::uint32_t> fixedAoPhase{};
    std::span<const gpu::InstanceGpu> currentInstances{};
    std::span<const std::uint64_t> currentObjectIds{};

    [[nodiscard]] bool needsAnyHistoryImage() const noexcept {
        return needsColorHistory || needsDepthHistory || needsAoHistory;
    }
};

// Non-owning per-frame view lease resolved before RenderGraph recording.
// Separates shared CPU history (camera / object transforms), shared geometry history (RefDepth),
// and consumer-owned GPU history (Color for TAA, AO for Temporal GTAO) so consumers never conflate
// validity or pay for another consumer's allocations.
struct ViewHistoryLease {
    bool hasPreviousCamera = false;
    bool hasPreviousObjectTransforms = false;
    bool hasReadableColorHistory = false;
    bool hasReadableDepthHistory = false;
    bool hasReadableAoHistory = false;
    HistoryResetReason resetReason = HistoryResetReason::None;
    HistoryResetReason aoResetReason = HistoryResetReason::None;
    CameraData previousCamera{};
    glm::vec2 previousJitterPixels{0.0F, 0.0F};
    glm::vec2 activeJitterPixels{0.0F, 0.0F};
    std::uint32_t activeJitterPhase = 0u;
    std::uint32_t activeAoPhase = 0u;
    std::uint32_t historyAge = 0u;
    std::uint32_t aoHistoryAge = 0u;
    rhi::ImageHandle readHdrHistory{};
    rhi::ImageHandle readDepthHistory{};
    rhi::ImageHandle readAoHistory{};
    rhi::ImageHandle writeHdrHistory{};
    rhi::ImageHandle writeDepthHistory{};
    rhi::ImageHandle writeAoHistory{};
};

// Private per-renderer cross-frame view history owner (TA-03 / TA-10).
// Explicitly separates 5 cross-frame domains inside each ViewState:
//   1. Camera History   (shared CPU)
//   2. Object History   (shared CPU)
//   3. Geometry History (shared GPU R32Float RefDepth pool)
//   4. Color History    (independent GPU Rgba16Float pool, allocated only for TAA/capture)
//   5. AO History       (independent GPU R8Unorm pool, allocated only for Temporal GTAO)
//
// Strict two-phase publication (PublishedState vs PendingCandidate):
// - Preparation never mutates or retires already-published state or live GPU images.
// - commitPendingFrame(syncPoint) atomically swaps staged state and retires obsolete images ONLY
//   after real GPU submission succeeds (noexcept, zero heap allocation).
// - abortPendingFrame() / abortView() discards staged candidates and preserves prior state intact.
// - destroyView() safely defers teardown if the key is currently referenced by an active frame.
class ViewHistoryStore {
public:
    static constexpr std::uint32_t kAoPhasePeriod = 24u; // 6 rotations x 4 radial offsets (AO-05)

    explicit ViewHistoryStore(rhi::Device& device) noexcept;
    ~ViewHistoryStore();

    ViewHistoryStore(const ViewHistoryStore&) = delete;
    ViewHistoryStore& operator=(const ViewHistoryStore&) = delete;

    [[nodiscard]] std::expected<ViewHistoryLease, core::Error> beginView(
        const ViewHistoryBeginRequest& request,
        std::vector<gpu::InstancePrevTransformGpu>& outPrevTransforms);

    [[nodiscard]] std::expected<bool, core::Error> stageViewDisabled(ViewHistoryKey key);

    void commitPendingFrame(rhi::SyncPoint submitted) noexcept;
    void abortPendingFrame() noexcept;
    void abortView(ViewHistoryKey key) noexcept;
    void destroyView(ViewHistoryKey key) noexcept;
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

    struct PublishedState {
        // Shared CPU camera & geometry continuity
        bool hasCamera = false;
        bool hasObjectTransforms = false;
        bool wasDisabled = false;
        std::uint64_t sceneGeneration = 0u;
        rhi::Extent2D extent{};
        CameraData unjitteredCamera{};
        glm::vec2 jitterPixels{0.0F, 0.0F};
        std::uint32_t nextJitterPhase = 0u;
        std::unordered_map<std::uint64_t, PrevObjectTransform> objectTransforms;
        std::uint64_t lastPreparedObjectCount = 0u;
        std::uint64_t totalObjectHistoryCopies = 0u;

        // Color / TAA consumer state
        std::uint32_t aaModeTag = 0u;
        std::uint64_t historyAge = 0u;
        HistoryResetReason lastResetReason = HistoryResetReason::FirstFrame;

        // Temporal GTAO consumer state (AO-05 / AO-06)
        bool hadAoHistory = false;
        std::uint32_t gtaoModeTag = 0u;
        std::uint64_t aoHistoryAge = 0u;
        std::uint32_t nextAoPhase = 0u;
        HistoryResetReason aoLastResetReason = HistoryResetReason::FirstFrame;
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
        HistoryResetReason resetReason = HistoryResetReason::None;

        bool willPublishAoState = false;
        bool willHaveAoHistory = false;
        bool aoResetOccurred = false;
        HistoryResetReason aoResetReason = HistoryResetReason::None;
        bool advanceAoPhase = false;
        std::uint32_t nextAoPhase = 0u;
        std::uint32_t gtaoModeTag = 0u;

        std::uint64_t sceneGeneration = 0u;
        rhi::Extent2D extent{};
        std::uint32_t aaModeTag = 0u;
        std::uint32_t nextJitterPhase = 0u;
        CameraData unjitteredCamera{};
        glm::vec2 jitterPixels{0.0F, 0.0F};
        std::unordered_map<std::uint64_t, PrevObjectTransform> objectTransforms;
        std::uint64_t preparedObjectCount = 0u;

        HistoryImagePool::StagedWrite stagedColor{};
        HistoryImagePool::StagedWrite stagedDepth{};
        HistoryImagePool::StagedWrite stagedAo{};
    };

    struct ViewState {
        PublishedState published;
        HistoryImagePool colorPool; // Rgba16Float (8 B/px)
        HistoryImagePool depthPool; // R32Float    (4 B/px, shared between TAA & Temporal GTAO)
        HistoryImagePool aoPool;    // R8Unorm     (1 B/px, independent for Temporal GTAO)
        PendingCandidate pending;
        bool destroyDeferred = false;
    };

    void retireAllPools(ViewState& state) noexcept;
    void discardCandidate(ViewState& state) noexcept;
    void finalizeDeferredDestroy(ViewHistoryKey key) noexcept;

    rhi::Device& m_device;
    std::unordered_map<ViewHistoryKey, ViewState, KeyHash> m_views;
    std::unordered_map<std::uint32_t, IncarnationRecord> m_latestIncarnationByViewId;
    std::vector<ViewHistoryKey> m_pendingKeys;
    std::uint64_t m_totalObjectHistoryCopies = 0u;
};

} // namespace ar::render
