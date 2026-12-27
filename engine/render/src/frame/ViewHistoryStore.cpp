#include "frame/ViewHistoryStore.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <string>
#include <utility>

#include "render/frame/TemporalCamera.h"
#include "rhi/Device.h"

namespace ar::render {
namespace {

constexpr HistoryImagePool::Spec kColorPoolSpec{
    .format = rhi::Format::Rgba16Float,
    .bytesPerPixel = 8u,
    .debugName = "ViewHistory.HdrColor",
};

constexpr HistoryImagePool::Spec kDepthPoolSpec{
    .format = rhi::Format::R32Float,
    .bytesPerPixel = 4u,
    .debugName = "ViewHistory.RefDepth",
};

constexpr HistoryImagePool::Spec kAoPoolSpec{
    .format = rhi::Format::R8Unorm,
    .bytesPerPixel = 1u,
    .debugName = "ViewHistory.TemporalAo",
};

[[nodiscard]] core::Error
makeHistoryError(core::ErrorCategory category, core::ErrorStage stage, std::string message) {
    return core::Error{category, stage, std::move(message), std::nullopt};
}

[[nodiscard]] bool projectionDiscontinuous(const CameraData& prev, const CameraData& cur) noexcept {
    if (prev.reverseZ != cur.reverseZ) {
        return true;
    }
    const glm::mat4 prevP = prev.effectiveUnjitteredProj();
    const glm::mat4 curP = cur.effectiveUnjitteredProj();
    if ((std::abs(prevP[3][3]) < 0.5F) != (std::abs(curP[3][3]) < 0.5F)) {
        return true;
    }
    if (std::abs(prevP[1][1]) > 1e-5F && std::abs(curP[1][1]) > 1e-5F) {
        const float ratio = std::abs(curP[1][1]) / std::abs(prevP[1][1]);
        if (ratio > 2.0F || ratio < 0.5F) {
            return true;
        }
    }
    return false;
}

} // namespace

ViewHistoryStore::ViewHistoryStore(rhi::Device& device) noexcept : m_device(device) {}

ViewHistoryStore::~ViewHistoryStore() {
    releaseAll();
}

void ViewHistoryStore::retireAllPools(ViewState& state) noexcept {
    state.colorPool.retireAll(m_device);
    state.depthPool.retireAll(m_device);
    state.aoPool.retireAll(m_device);
}

void ViewHistoryStore::discardCandidate(ViewState& state) noexcept {
    PendingCandidate& cand = state.pending;
    state.colorPool.abort(m_device, cand.stagedColor);
    state.depthPool.abort(m_device, cand.stagedDepth);
    state.aoPool.abort(m_device, cand.stagedAo);
    cand = {};
}

void ViewHistoryStore::finalizeDeferredDestroy(ViewHistoryKey key) noexcept {
    const auto it = m_views.find(key);
    if (it == m_views.end()) {
        return;
    }
    retireAllPools(it->second);
    m_views.erase(it);
}

std::expected<bool, core::Error> ViewHistoryStore::stageViewDisabled(ViewHistoryKey key) {
    if (!key.valid()) {
        return false;
    }
    const auto it = m_views.find(key);
    if (it == m_views.end()) {
        return false;
    }
    ViewState& state = it->second;
    if (state.pending.active) {
        return std::unexpected(makeHistoryError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "ViewHistoryStore rejects duplicate registration for the same ViewHistoryKey within "
            "one frame"));
    }
    const bool hasAnyImage = state.colorPool.hasLiveImages() || state.depthPool.hasLiveImages() ||
                             state.aoPool.hasLiveImages();
    const bool hasAnythingToClear = state.published.hasCamera ||
                                    state.published.hasObjectTransforms ||
                                    state.published.hadAoHistory || hasAnyImage;
    if (!hasAnythingToClear) {
        return false;
    }

    m_pendingKeys.reserve(m_pendingKeys.size() + 1u);
    PendingCandidate cand{};
    cand.active = true;
    cand.disableOnly = true;
    cand.resetOccurred = true;
    cand.resetReason = HistoryResetReason::Disabled;
    cand.aoResetOccurred = true;
    cand.aoResetReason = HistoryResetReason::Disabled;
    cand.stagedColor = state.colorPool.stageRetireAll();
    cand.stagedDepth = state.depthPool.stageRetireAll();
    cand.stagedAo = state.aoPool.stageRetireAll();
    state.pending = std::move(cand);
    m_pendingKeys.push_back(key);
    return true;
}

std::expected<ViewHistoryLease, core::Error> ViewHistoryStore::beginView(
    const ViewHistoryBeginRequest& request,
    std::vector<gpu::InstancePrevTransformGpu>& outPrevTransforms) {
    outPrevTransforms.clear();

    // Temporary views (invalid key) never allocate or mutate cross-frame history.
    if (!request.key.valid()) {
        ViewHistoryLease lease{};
        lease.resetReason = HistoryResetReason::FirstFrame;
        lease.aoResetReason = HistoryResetReason::FirstFrame;
        if (request.needsJitter) {
            const std::uint32_t period =
                std::clamp(request.settings.jitterPeriod, 1u, kMaxJitterPeriod);
            const std::uint32_t phase = request.settings.fixedJitterPhase.value_or(0u) % period;
            lease.activeJitterPhase = phase;
            lease.activeJitterPixels = halton23JitterPixels(phase, period);
        }
        if (request.needsAoPhase) {
            lease.activeAoPhase = request.fixedAoPhase.value_or(0u) % kAoPhasePeriod;
        }
        if (request.needsObjectHistory) {
            const std::size_t count = request.currentInstances.size();
            outPrevTransforms.resize(count);
            for (std::size_t i = 0u; i < count; ++i) {
                outPrevTransforms[i].prevModelMatrix = request.currentInstances[i].modelMatrix;
                outPrevTransforms[i].meta = {0u, 0u, 0u, 0u};
            }
            m_totalObjectHistoryCopies += static_cast<std::uint64_t>(count);
        }
        return lease;
    }

    const auto existingIt = m_views.find(request.key);
    const ViewState* existingState = (existingIt != m_views.end()) ? &existingIt->second : nullptr;
    if (existingState != nullptr && existingState->pending.active) {
        return std::unexpected(makeHistoryError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "ViewHistoryStore rejects duplicate history registration for the same ViewHistoryKey "
            "within one frame"));
    }

    const PublishedState emptyPublished{};
    const PublishedState& pub =
        (existingState != nullptr) ? existingState->published : emptyPublished;

    // Read-only incarnation check (never mutates committed incarnation until commit!).
    const auto prevIncIt = m_latestIncarnationByViewId.find(request.key.viewId);
    const bool recreatedView =
        !pub.hasCamera && !pub.wasDisabled && prevIncIt != m_latestIncarnationByViewId.end() &&
        prevIncIt->second.hasCommitted && prevIncIt->second.committed != request.key.incarnation;

    // 1. Shared geometric / camera continuity check (invalidates ALL consumers when broken).
    HistoryResetReason globalReset = HistoryResetReason::None;
    if (!pub.hasCamera) {
        if (pub.wasDisabled) {
            globalReset = HistoryResetReason::Disabled;
        } else {
            globalReset =
                recreatedView ? HistoryResetReason::ViewRecreated : HistoryResetReason::FirstFrame;
        }
    } else if (request.cameraCut) {
        globalReset = HistoryResetReason::CameraCut;
    } else if (pub.sceneGeneration != request.sceneGeneration) {
        globalReset = HistoryResetReason::SceneChanged;
    } else if (pub.extent != request.extent) {
        globalReset = HistoryResetReason::Resize;
    } else if (projectionDiscontinuous(pub.unjitteredCamera, request.unjitteredCamera)) {
        globalReset = HistoryResetReason::ProjectionDiscontinuity;
    }

    // 2. Consumer-specific resets (independent: AA mode change resets Color only, NOT AO;
    //    GTAO mode change resets AO only, NOT Color).
    HistoryResetReason colorReset = globalReset;
    if (colorReset == HistoryResetReason::None && pub.aaModeTag != request.aaModeTag) {
        colorReset = HistoryResetReason::AaModeChanged;
    }

    HistoryResetReason aoReset = globalReset;
    if (aoReset == HistoryResetReason::None) {
        if (!request.needsAoHistory) {
            aoReset = HistoryResetReason::Disabled;
        } else if (!pub.hadAoHistory) {
            aoReset = HistoryResetReason::FirstFrame;
        } else if (pub.gtaoModeTag != request.gtaoModeTag) {
            aoReset = HistoryResetReason::Disabled;
        }
    }

    // Shared camera / object motion history depends strictly on geometric continuity (globalReset),
    // so toggling a consumer (e.g. TAA <-> Off or TemporalDebugView) never wipes valid motion
    // vectors for other consumers or motion diagnostics.
    const bool canReadPreviousCamera = pub.hasCamera && (globalReset == HistoryResetReason::None);
    const bool canReadPreviousTransforms = canReadPreviousCamera && pub.hasObjectTransforms;
    const bool canReadColorHistory =
        pub.hasCamera && (colorReset == HistoryResetReason::None) && request.needsColorHistory;
    const bool canReadDepthHistory = canReadPreviousCamera && request.needsDepthHistory;
    const bool canReadAoHistory =
        pub.hasCamera && (aoReset == HistoryResetReason::None) && request.needsAoHistory;

    ViewHistoryLease lease{};
    lease.hasPreviousCamera = canReadPreviousCamera;
    lease.hasPreviousObjectTransforms = canReadPreviousTransforms;
    lease.resetReason = colorReset;
    lease.aoResetReason = aoReset;
    if (canReadPreviousCamera) {
        lease.previousCamera = pub.unjitteredCamera;
        lease.previousJitterPixels = pub.jitterPixels;
    } else {
        lease.previousCamera = request.unjitteredCamera;
        lease.previousJitterPixels = {0.0F, 0.0F};
    }
    lease.historyAge =
        (colorReset == HistoryResetReason::None && pub.hasCamera)
            ? static_cast<std::uint32_t>((std::min)(pub.historyAge, std::uint64_t{0xFFFFFFFFu}))
            : 0u;
    lease.aoHistoryAge =
        (canReadAoHistory)
            ? static_cast<std::uint32_t>((std::min)(pub.aoHistoryAge, std::uint64_t{0xFFFFFFFFu}))
            : 0u;

    // Resolve camera jitter phase (TAA / manual jitter).
    const std::uint32_t period = std::clamp(request.settings.jitterPeriod, 1u, kMaxJitterPeriod);
    std::uint32_t activePhase = 0u;
    if (request.needsJitter) {
        if (request.settings.fixedJitterPhase.has_value()) {
            activePhase = *request.settings.fixedJitterPhase % period;
        } else if (colorReset != HistoryResetReason::None) {
            activePhase = 0u;
        } else {
            activePhase = pub.nextJitterPhase % period;
        }
        lease.activeJitterPhase = activePhase;
        lease.activeJitterPixels = halton23JitterPixels(activePhase, period);
    }

    // Resolve AO-05 24-phase temporal sampling sequence (6 rotations x 4 radial offsets).
    std::uint32_t activeAoPhase = 0u;
    if (request.needsAoPhase) {
        if (request.fixedAoPhase.has_value()) {
            activeAoPhase = *request.fixedAoPhase % kAoPhasePeriod;
        } else if (
            globalReset != HistoryResetReason::None ||
            (request.needsAoHistory && aoReset != HistoryResetReason::None)) {
            activeAoPhase = 0u;
        } else {
            activeAoPhase = pub.nextAoPhase % kAoPhasePeriod;
        }
        lease.activeAoPhase = activeAoPhase;
    }

    // Stage candidate completely BEFORE mutating m_views or published state.
    PendingCandidate cand{};
    cand.active = true;
    cand.willPublishCamera =
        request.isFinalView || request.settings.debugView != TemporalDebugView::None;
    cand.willPublishTransforms = cand.willPublishCamera && request.needsObjectHistory;
    cand.advanceJitter = request.needsJitter && !request.settings.jitterPaused &&
                         !request.settings.fixedJitterPhase.has_value();
    cand.resetOccurred = (colorReset != HistoryResetReason::None);
    cand.resetReason = colorReset;

    cand.willPublishAoState =
        request.isFinalView && (request.needsAoPhase || request.needsAoHistory);
    cand.willHaveAoHistory = request.isFinalView && request.needsAoHistory;
    cand.aoResetOccurred = (aoReset != HistoryResetReason::None);
    cand.aoResetReason = aoReset;
    cand.advanceAoPhase =
        request.needsAoPhase && !request.aoPhasePaused && !request.fixedAoPhase.has_value();
    // A cut resets the cursor even when playback is paused or a fixed sample is displayed.
    // Fixed samples never advance the automatic sequence.
    const bool resetAoPhase =
        globalReset != HistoryResetReason::None || (request.needsAoHistory && cand.aoResetOccurred);
    cand.nextAoPhase = cand.advanceAoPhase ? (activeAoPhase + 1u) % kAoPhasePeriod
                                           : (resetAoPhase ? 0u : pub.nextAoPhase);
    cand.gtaoModeTag = request.gtaoModeTag;

    cand.sceneGeneration = request.sceneGeneration;
    cand.extent = request.extent;
    cand.aaModeTag = request.aaModeTag;
    cand.nextJitterPhase = cand.advanceJitter ? (activePhase + 1u) % period
                                              : (cand.resetOccurred ? 0u : pub.nextJitterPhase);
    cand.unjitteredCamera = request.unjitteredCamera;
    cand.jitterPixels = lease.activeJitterPixels;

    // RAII guard ensures any newly staged GPU images across all 3 pools are destroyed immediately
    // if a subsequent allocation fails or throws before preparation commits.
    struct StagedImagesGuard {
        rhi::Device& device;
        PendingCandidate& cand;
        bool armed = true;
        ~StagedImagesGuard() {
            if (armed) {
                HistoryImagePool::destroyStagedImage(device, cand.stagedColor);
                HistoryImagePool::destroyStagedImage(device, cand.stagedDepth);
                HistoryImagePool::destroyStagedImage(device, cand.stagedAo);
            }
        }
    } stagedGuard{m_device, cand, true};

    const HistoryImagePool emptyPool{};
    const HistoryImagePool& curColorPool =
        (existingState != nullptr) ? existingState->colorPool : emptyPool;
    const HistoryImagePool& curDepthPool =
        (existingState != nullptr) ? existingState->depthPool : emptyPool;
    const HistoryImagePool& curAoPool =
        (existingState != nullptr) ? existingState->aoPool : emptyPool;

    std::array<std::uint64_t, rhi::kMaxPhysicalQueues> completedCache{};
    bool hasCompletedCache = false;
    const bool validExtent = request.extent.width > 0u && request.extent.height > 0u;

    // 1. Color History Pool (Rgba16Float, TAA / captureHistory only; 0 B when unused).
    if (request.needsColorHistory && validExtent) {
        auto staged = curColorPool.stageReadAndWrite(
            m_device,
            kColorPoolSpec,
            request.extent,
            canReadColorHistory,
            completedCache,
            hasCompletedCache);
        if (!staged) {
            return std::unexpected(std::move(staged.error()));
        }
        cand.stagedColor = std::move(*staged);
        lease.readHdrHistory = cand.stagedColor.readImage;
        lease.hasReadableColorHistory = cand.stagedColor.readImage.valid();
        lease.writeHdrHistory = cand.stagedColor.writeImage;
    } else if (curColorPool.hasLiveImages()) {
        cand.stagedColor = curColorPool.stageRetireAll();
    }

    // 2. Shared Geometry History Pool (R32Float RefDepth, shared by TAA & Temporal GTAO).
    if (request.needsDepthHistory && validExtent) {
        auto staged = curDepthPool.stageReadAndWrite(
            m_device,
            kDepthPoolSpec,
            request.extent,
            canReadDepthHistory,
            completedCache,
            hasCompletedCache);
        if (!staged) {
            return std::unexpected(std::move(staged.error()));
        }
        cand.stagedDepth = std::move(*staged);
        lease.readDepthHistory = cand.stagedDepth.readImage;
        lease.hasReadableDepthHistory = cand.stagedDepth.readImage.valid();
        lease.writeDepthHistory = cand.stagedDepth.writeImage;
    } else if (curDepthPool.hasLiveImages()) {
        cand.stagedDepth = curDepthPool.stageRetireAll();
    }

    // 3. Independent AO History Pool (R8Unorm, Temporal GTAO only; 0 B when unused).
    if (request.needsAoHistory && validExtent) {
        auto staged = curAoPool.stageReadAndWrite(
            m_device,
            kAoPoolSpec,
            request.extent,
            canReadAoHistory,
            completedCache,
            hasCompletedCache);
        if (!staged) {
            return std::unexpected(std::move(staged.error()));
        }
        cand.stagedAo = std::move(*staged);
        lease.readAoHistory = cand.stagedAo.readImage;
        lease.hasReadableAoHistory = cand.stagedAo.readImage.valid();
        lease.writeAoHistory = cand.stagedAo.writeImage;
    } else if (curAoPool.hasLiveImages()) {
        cand.stagedAo = curAoPool.stageRetireAll();
    }

    // Only traverse instances & build object transform history when a consumer needs motion.
    const std::size_t count = request.currentInstances.size();
    const bool hasIds = request.currentObjectIds.size() == count;
    if (request.needsObjectHistory) {
        outPrevTransforms.resize(count);
        for (std::size_t i = 0u; i < count; ++i) {
            const auto& cur = request.currentInstances[i];
            auto& dst = outPrevTransforms[i];
            dst.prevModelMatrix = cur.modelMatrix;
            dst.meta = {0u, 0u, 0u, 0u};
            if (canReadPreviousTransforms && hasIds) {
                const std::uint64_t objId = request.currentObjectIds[i];
                if (const auto it = pub.objectTransforms.find(objId);
                    it != pub.objectTransforms.end()) {
                    const auto& prev = it->second;
                    if (prev.firstIndex == cur.firstIndex && prev.indexCount == cur.indexCount &&
                        prev.vertexOffset == cur.vertexOffset) {
                        dst.prevModelMatrix = prev.modelMatrix;
                        dst.meta = {1u, 0u, 0u, 0u};
                    }
                }
            }
        }
        cand.preparedObjectCount = static_cast<std::uint64_t>(count);

        if (cand.willPublishTransforms && hasIds) {
            cand.objectTransforms.reserve(count);
            for (std::size_t i = 0u; i < count; ++i) {
                const auto& cur = request.currentInstances[i];
                cand.objectTransforms[request.currentObjectIds[i]] = PrevObjectTransform{
                    cur.modelMatrix, cur.firstIndex, cur.indexCount, cur.vertexOffset};
            }
        }
    }

    // Pre-allocate all nodes & pool capacities needed by noexcept commitPendingFrame().
    m_pendingKeys.reserve(m_pendingKeys.size() + 1u);
    auto [incIt, insertedIncEntry] =
        m_latestIncarnationByViewId.emplace(request.key.viewId, IncarnationRecord{});

    struct IncarnationEntryGuard {
        std::unordered_map<std::uint32_t, IncarnationRecord>& map;
        std::uint32_t viewId;
        bool removeOnExit = false;
        ~IncarnationEntryGuard() {
            if (removeOnExit) {
                if (const auto it = map.find(viewId); it != map.end() && !it->second.hasCommitted) {
                    map.erase(it);
                }
            }
        }
    } incGuard{m_latestIncarnationByViewId, request.key.viewId, insertedIncEntry};

    ViewState* statePtr = nullptr;
    bool insertedNewEntry = false;
    if (existingIt != m_views.end()) {
        statePtr = &existingIt->second;
    } else {
        auto [insertedIt, inserted] = m_views.emplace(request.key, ViewState{});
        statePtr = &insertedIt->second;
        insertedNewEntry = inserted;
    }

    struct EntryGuard {
        std::unordered_map<ViewHistoryKey, ViewState, KeyHash>& views;
        ViewHistoryKey key;
        bool removeOnExit = false;
        ~EntryGuard() {
            if (removeOnExit) {
                views.erase(key);
            }
        }
    } entryGuard{m_views, request.key, insertedNewEntry};

    statePtr->colorPool.reserveForCommit(cand.stagedColor);
    statePtr->depthPool.reserveForCommit(cand.stagedDepth);
    statePtr->aoPool.reserveForCommit(cand.stagedAo);

    // Commit point of preparation (no more throwing operations below this line).
    cand.createdEntry = insertedNewEntry;
    cand.createdIncarnationEntry = insertedIncEntry;
    statePtr->colorPool.armPending(cand.stagedColor);
    statePtr->depthPool.armPending(cand.stagedDepth);
    statePtr->aoPool.armPending(cand.stagedAo);
    m_totalObjectHistoryCopies += cand.preparedObjectCount;
    stagedGuard.armed = false;
    entryGuard.removeOnExit = false;
    incGuard.removeOnExit = false;
    statePtr->pending = std::move(cand);
    m_pendingKeys.push_back(request.key);
    return lease;
}

void ViewHistoryStore::commitPendingFrame(rhi::SyncPoint submitted) noexcept {
    for (const ViewHistoryKey key : m_pendingKeys) {
        const auto it = m_views.find(key);
        if (it == m_views.end()) {
            continue;
        }
        ViewState& state = it->second;
        PendingCandidate& cand = state.pending;
        if (!cand.active) {
            continue;
        }

        if (cand.disableOnly) {
            state.colorPool.commit(m_device, cand.stagedColor, submitted);
            state.depthPool.commit(m_device, cand.stagedDepth, submitted);
            state.aoPool.commit(m_device, cand.stagedAo, submitted);
            state.published.hasCamera = false;
            state.published.hasObjectTransforms = false;
            state.published.wasDisabled = true;
            state.published.objectTransforms.clear();
            state.published.historyAge = 0u;
            state.published.nextJitterPhase = 0u;
            state.published.lastResetReason = HistoryResetReason::Disabled;
            state.published.hadAoHistory = false;
            state.published.aoHistoryAge = 0u;
            state.published.nextAoPhase = 0u;
            state.published.aoLastResetReason = HistoryResetReason::Disabled;
            state.published.lastPreparedObjectCount = 0u;
            cand = {};
            if (state.destroyDeferred) {
                finalizeDeferredDestroy(key);
            }
            continue;
        }

        if (auto incIt = m_latestIncarnationByViewId.find(key.viewId);
            incIt != m_latestIncarnationByViewId.end()) {
            incIt->second.committed = key.incarnation;
            incIt->second.hasCommitted = true;
        }

        state.colorPool.commit(m_device, cand.stagedColor, submitted);
        state.depthPool.commit(m_device, cand.stagedDepth, submitted);
        state.aoPool.commit(m_device, cand.stagedAo, submitted);

        if (cand.willPublishCamera) {
            state.published.hasCamera = true;
            state.published.wasDisabled = false;
            state.published.sceneGeneration = cand.sceneGeneration;
            state.published.extent = cand.extent;
            state.published.aaModeTag = cand.aaModeTag;
            state.published.unjitteredCamera = cand.unjitteredCamera;
            state.published.jitterPixels = cand.jitterPixels;
            state.published.nextJitterPhase = cand.nextJitterPhase;
            state.published.lastResetReason = cand.resetReason;
            state.published.historyAge =
                cand.resetOccurred ? 1u : (state.published.historyAge + 1u);
            state.published.lastPreparedObjectCount = cand.preparedObjectCount;
            state.published.totalObjectHistoryCopies += cand.preparedObjectCount;
            if (cand.willPublishTransforms) {
                state.published.objectTransforms.swap(cand.objectTransforms);
                state.published.hasObjectTransforms = true;
            } else {
                state.published.objectTransforms.clear();
                state.published.hasObjectTransforms = false;
            }
        }

        if (cand.willPublishAoState) {
            state.published.gtaoModeTag = cand.gtaoModeTag;
            state.published.nextAoPhase = cand.nextAoPhase;
            state.published.aoLastResetReason = cand.aoResetReason;
            if (cand.willHaveAoHistory) {
                state.published.hadAoHistory = true;
                state.published.aoHistoryAge =
                    cand.aoResetOccurred ? 1u : (state.published.aoHistoryAge + 1u);
            } else {
                state.published.hadAoHistory = false;
                state.published.aoHistoryAge = 0u;
            }
        } else if (cand.willPublishCamera) {
            state.published.hadAoHistory = false;
            state.published.aoHistoryAge = 0u;
            state.published.aoLastResetReason = HistoryResetReason::Disabled;
        }

        const bool anyPoolLive = state.colorPool.hasLiveImages() ||
                                 state.depthPool.hasLiveImages() || state.aoPool.hasLiveImages();
        const bool removeEmptyEntry =
            cand.createdEntry && !state.published.hasCamera && !anyPoolLive;
        cand = {};
        if (state.destroyDeferred) {
            finalizeDeferredDestroy(key);
        } else if (removeEmptyEntry) {
            m_views.erase(it);
        }
    }
    m_pendingKeys.clear();
}

void ViewHistoryStore::abortPendingFrame() noexcept {
    for (const ViewHistoryKey key : m_pendingKeys) {
        const auto it = m_views.find(key);
        if (it == m_views.end()) {
            continue;
        }
        ViewState& state = it->second;
        const bool removeOrphan = state.pending.createdEntry && !state.published.hasCamera;
        const bool cleanupIncarnation = state.pending.createdIncarnationEntry;
        const bool deferredDestroy = state.destroyDeferred;
        discardCandidate(state);
        if (cleanupIncarnation) {
            if (const auto incIt = m_latestIncarnationByViewId.find(key.viewId);
                incIt != m_latestIncarnationByViewId.end() && !incIt->second.hasCommitted) {
                m_latestIncarnationByViewId.erase(incIt);
            }
        }
        if (deferredDestroy) {
            finalizeDeferredDestroy(key);
        } else if (removeOrphan) {
            m_views.erase(it);
        }
    }
    m_pendingKeys.clear();
}

void ViewHistoryStore::abortView(ViewHistoryKey key) noexcept {
    if (!key.valid()) {
        return;
    }
    if (const auto it = m_views.find(key); it != m_views.end()) {
        ViewState& state = it->second;
        const bool removeOrphan = state.pending.createdEntry && !state.published.hasCamera;
        const bool cleanupIncarnation = state.pending.createdIncarnationEntry;
        const bool deferredDestroy = state.destroyDeferred;
        discardCandidate(state);
        if (cleanupIncarnation) {
            if (const auto incIt = m_latestIncarnationByViewId.find(key.viewId);
                incIt != m_latestIncarnationByViewId.end() && !incIt->second.hasCommitted) {
                m_latestIncarnationByViewId.erase(incIt);
            }
        }
        if (deferredDestroy) {
            finalizeDeferredDestroy(key);
        } else if (removeOrphan) {
            m_views.erase(it);
        }
    }
    std::erase(m_pendingKeys, key);
}

void ViewHistoryStore::destroyView(ViewHistoryKey key) noexcept {
    const auto it = m_views.find(key);
    if (it == m_views.end()) {
        return;
    }
    if (it->second.pending.active) {
        it->second.destroyDeferred = true;
        return;
    }
    retireAllPools(it->second);
    m_views.erase(it);
}

void ViewHistoryStore::releaseAll() noexcept {
    abortPendingFrame();
    for (auto& [key, state] : m_views) {
        retireAllPools(state);
    }
    m_views.clear();
    m_latestIncarnationByViewId.clear();
}

ViewHistoryStats ViewHistoryStore::stats(ViewHistoryKey key) const noexcept {
    ViewHistoryStats out{};
    const auto it = m_views.find(key);
    if (it == m_views.end()) {
        return out;
    }
    const ViewState& state = it->second;
    const PublishedState& pub = state.published;
    out.exists = true;
    out.hasPreviousCamera = pub.hasCamera;
    out.hasPreviousObjectTransforms = pub.hasObjectTransforms;
    out.hasValidHistory = pub.hasCamera;
    out.destroyDeferred = state.destroyDeferred;
    out.hasReadableColorHistory = state.colorPool.hasReadablePublished(pub.extent);
    out.hasReadableDepthHistory = state.depthPool.hasReadablePublished(pub.extent);
    out.hasReadableAoHistory = state.aoPool.hasReadablePublished(pub.extent);
    out.historyAge = pub.historyAge;
    out.aoHistoryAge = pub.aoHistoryAge;
    out.nextJitterPhase = pub.nextJitterPhase;
    out.nextAoPhase = pub.nextAoPhase;
    out.lastResetReason = pub.lastResetReason;
    out.aoLastResetReason = pub.aoLastResetReason;
    out.lastPreparedObjectCount = pub.lastPreparedObjectCount;
    out.totalObjectHistoryCopies = pub.totalObjectHistoryCopies;
    out.colorHistoryVramBytes = state.colorPool.estimatedVramBytes(kColorPoolSpec.bytesPerPixel);
    out.depthHistoryVramBytes = state.depthPool.estimatedVramBytes(kDepthPoolSpec.bytesPerPixel);
    out.aoHistoryVramBytes = state.aoPool.estimatedVramBytes(kAoPoolSpec.bytesPerPixel);
    out.estimatedVramBytes =
        out.colorHistoryVramBytes + out.depthHistoryVramBytes + out.aoHistoryVramBytes;
    out.liveImagePairCount =
        (std::
             max)({state.colorPool.liveImageCount(), state.depthPool.liveImageCount(), state.aoPool.liveImageCount()});
    return out;
}

std::size_t ViewHistoryStore::totalLiveImagePairs() const noexcept {
    std::size_t total = 0u;
    for (const auto& [key, state] : m_views) {
        total += (std::max)(
            {state.colorPool.liveImageCount(),
             state.depthPool.liveImageCount(),
             state.aoPool.liveImageCount()});
    }
    return total;
}

std::uint64_t ViewHistoryStore::totalEstimatedVramBytes() const noexcept {
    std::uint64_t bytes = 0u;
    for (const auto& [key, state] : m_views) {
        bytes += state.colorPool.estimatedVramBytes(kColorPoolSpec.bytesPerPixel) +
                 state.depthPool.estimatedVramBytes(kDepthPoolSpec.bytesPerPixel) +
                 state.aoPool.estimatedVramBytes(kAoPoolSpec.bytesPerPixel);
    }
    return bytes;
}

} // namespace ar::render
