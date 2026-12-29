#include "frame/ShadowRangeHistoryStore.h"

#include <algorithm>
#include <cmath>
#include <span>

#include "rhi/Buffer.h"
#include "rhi/Device.h"

namespace ar::render {
namespace {

[[nodiscard]] bool mat4IsFinite(const glm::mat4& m) noexcept {
    for (int c = 0; c < 4; ++c) {
        for (int r = 0; r < 4; ++r) {
            if (!std::isfinite(m[c][r])) {
                return false;
            }
        }
    }
    return true;
}

[[nodiscard]] bool mat4NearlyEqual(const glm::mat4& a, const glm::mat4& b) noexcept {
    for (int c = 0; c < 4; ++c) {
        for (int r = 0; r < 4; ++r) {
            if (!std::isfinite(a[c][r]) || !std::isfinite(b[c][r]) ||
                std::abs(a[c][r] - b[c][r]) > 1e-5F) {
                return false;
            }
        }
    }
    return true;
}

} // namespace

ShadowRangeHistoryStore::ShadowRangeHistoryStore(rhi::Device& device) noexcept : m_device(device) {}

ShadowRangeHistoryStore::~ShadowRangeHistoryStore() {
    releaseAll();
}

std::expected<rhi::BufferHandle, core::Error>
ShadowRangeHistoryStore::ensureEmptyPlaceholderBuffer() {
    if (m_emptyHistoryBuffer.valid()) {
        return m_emptyHistoryBuffer;
    }
    auto created = m_device.buffers().create(
        rhi::BufferDesc{
            sizeof(gpu::ShadowRangeHistoryGpu),
            rhi::BufferUsage::StorageBuffer | rhi::BufferUsage::TransferDst,
            rhi::MemoryDomain::CpuToGpu,
            "SdsmEmptyHistoryPlaceholder",
        });
    if (!created) {
        return std::unexpected(std::move(created.error()));
    }
    const gpu::ShadowRangeHistoryGpu zero{};
    if (auto ok = m_device.buffers().write(*created, 0u, std::as_bytes(std::span{&zero, 1u}));
        !ok) {
        static_cast<void>(m_device.buffers().destroy(*created));
        return std::unexpected(std::move(ok.error()));
    }
    m_emptyHistoryBuffer = *created;
    return m_emptyHistoryBuffer;
}

std::expected<ShadowRangeHistoryLease, core::Error>
ShadowRangeHistoryStore::beginView(const ShadowRangeHistoryBeginRequest& request) {
    if (!request.key.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "ShadowRangeHistoryStore::beginView requires a valid ViewHistoryKey"});
    }
    if (request.extent.width == 0u || request.extent.height == 0u) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "ShadowRangeHistoryStore::beginView requires non-zero extent"});
    }
    if (!std::isfinite(request.nearPlane) || !std::isfinite(request.farPlane) ||
        !mat4IsFinite(request.unjitteredProj)) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "ShadowRangeHistoryStore::beginView requires finite projection parameters"});
    }

    auto placeholder = ensureEmptyPlaceholderBuffer();
    if (!placeholder) {
        return std::unexpected(std::move(placeholder.error()));
    }

    auto [it, inserted] = m_views.try_emplace(request.key);
    ViewState& state = it->second;
    if (state.pending.active) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "ShadowRangeHistoryStore already has an active pending frame for this view"});
    }

    // Precedence contract (B-03):
    // 1. Scene change (!sameScene) ALWAYS resets history, even if freeze flags are set.
    // 2. Unfreezing (wasFrozen -> !effectiveFreeze) ALWAYS resets history so adaptive range
    //    re-initializes immediately from current depth instead of slowly shrinking from stale data.
    // 3. Projection / clip / extent changes reset history unless freezeFrustum is active with
    //    compatible near/far clip (freezeFrustum locks the linear [effNear, effFar] range so
    //    live moving-camera depth is never mixed with the frozen camera projection).
    //    Comparing unjitteredProj ensures routine TAA jitter never invalidates history.
    // 4. Within the same compatible scene/projection, effectiveFreeze takes precedence over
    //    cameraCut so users can teleport or reset the inspection camera while inspecting frozen
    //    cascades.
    const bool sameScene = (state.published.sceneGeneration == request.sceneGeneration);
    const bool clipCompatible = std::abs(state.published.nearPlane - request.nearPlane) <= 1e-5F &&
                                std::abs(state.published.farPlane - request.farPlane) <= 1e-4F;
    const bool projCompatible =
        clipCompatible && mat4NearlyEqual(state.published.unjitteredProj, request.unjitteredProj);
    const bool extentCompatible =
        (state.published.extent.width == request.extent.width &&
         state.published.extent.height == request.extent.height);
    const bool effectiveFreeze = request.freezeAdaptiveRange || request.freezeFrustum;
    const bool unfroze =
        state.published.hasValidHistory && state.published.wasFrozen && !effectiveFreeze;
    const bool geometryCompatible = request.freezeFrustum
                                        ? (sameScene && clipCompatible)
                                        : (sameScene && projCompatible && extentCompatible);
    const bool cutAllowed = effectiveFreeze || !request.cameraCut;
    const bool historyCompatible =
        state.published.hasValidHistory && !unfroze && geometryCompatible && cutAllowed;

    const bool canReadPrev =
        historyCompatible && state.slots[state.published.readIndex].buffer.valid();

    // Pick a write slot distinct from the published read slot whose last GPU use is complete.
    // Never block the main thread on queues().wait(); if all 4 slots are somehow still in flight,
    // fall back to a non-blocking stateless transient write while preserving published history.
    std::uint32_t chosenWrite = kMaxHistorySlots;
    for (std::uint32_t offset = 0u; offset < kMaxHistorySlots; ++offset) {
        const std::uint32_t idx = (state.published.readIndex + 1u + offset) % kMaxHistorySlots;
        if (canReadPrev && idx == state.published.readIndex) {
            continue;
        }
        const auto& slot = state.slots[idx];
        if (!slot.lastUseSync.valid() ||
            m_device.queues().isComplete(slot.lastUseSync).value_or(false)) {
            chosenWrite = idx;
            break;
        }
    }

    const bool slotExhausted = (chosenWrite == kMaxHistorySlots);
    if (slotExhausted) {
        ++m_slotExhaustionCount;
    } else if (!state.slots[chosenWrite].buffer.valid()) {
        auto created = m_device.buffers().create(
            rhi::BufferDesc{
                sizeof(gpu::ShadowRangeHistoryGpu),
                rhi::BufferUsage::StorageBuffer | rhi::BufferUsage::TransferDst |
                    rhi::BufferUsage::TransferSrc,
                rhi::MemoryDomain::DeviceLocal,
                "SdsmShadowRangeHistory",
            });
        if (!created) {
            if (inserted) {
                retireViewResources(state);
                m_views.erase(it);
            }
            return std::unexpected(std::move(created.error()));
        }
        state.slots[chosenWrite].buffer = *created;
    }

    state.pending = PendingCandidate{
        .active = true,
        .createdEntry = inserted,
        .disableOnly = false,
        .slotExhausted = slotExhausted,
        .effectiveFreeze = effectiveFreeze,
        .readUsed = canReadPrev,
        .readIndex = state.published.readIndex,
        .writeIndex = slotExhausted ? state.published.readIndex : chosenWrite,
        .sceneGeneration = request.sceneGeneration,
        .extent = request.extent,
        .unjitteredProj = request.unjitteredProj,
        .nearPlane = request.nearPlane,
        .farPlane = request.farPlane,
    };
    m_pendingKeys.push_back(request.key);

    std::uint64_t vramBytes = 0u;
    for (const auto& s : state.slots) {
        if (s.buffer.valid()) {
            vramBytes += sizeof(gpu::ShadowRangeHistoryGpu);
        }
    }

    return ShadowRangeHistoryLease{
        .hasValidPrevHistory = canReadPrev,
        .resetHistory = !canReadPrev,
        .slotExhausted = slotExhausted,
        .prevHistoryBuffer =
            canReadPrev ? state.slots[state.published.readIndex].buffer : *placeholder,
        .nextHistoryBuffer = slotExhausted ? rhi::BufferHandle{} : state.slots[chosenWrite].buffer,
        .estimatedVramBytes = vramBytes,
    };
}

std::expected<bool, core::Error> ShadowRangeHistoryStore::stageViewDisabled(ViewHistoryKey key) {
    if (!key.valid()) {
        return false;
    }
    auto it = m_views.find(key);
    if (it == m_views.end()) {
        return false;
    }
    ViewState& state = it->second;
    if (state.pending.active) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "ShadowRangeHistoryStore already has an active pending frame for this view"});
    }
    if (!state.published.hasValidHistory) {
        return false;
    }
    state.pending = PendingCandidate{
        .active = true,
        .createdEntry = false,
        .disableOnly = true,
    };
    m_pendingKeys.push_back(key);
    return true;
}

void ShadowRangeHistoryStore::commitPendingFrame(rhi::SyncPoint submitted) noexcept {
    for (const ViewHistoryKey key : m_pendingKeys) {
        auto it = m_views.find(key);
        if (it == m_views.end()) {
            continue;
        }
        ViewState& state = it->second;
        if (!state.pending.active) {
            continue;
        }
        const PendingCandidate cand = state.pending;
        state.pending = {};

        if (cand.disableOnly) {
            state.published.hasValidHistory = false;
            state.published.wasFrozen = false;
        } else if (cand.slotExhausted) {
            if (cand.readUsed) {
                state.slots[cand.readIndex].lastUseSync = submitted;
            }
        } else {
            if (cand.readUsed) {
                state.slots[cand.readIndex].lastUseSync = submitted;
            }
            state.slots[cand.writeIndex].lastUseSync = submitted;
            state.published.hasValidHistory = true;
            state.published.wasFrozen = cand.effectiveFreeze;
            state.published.sceneGeneration = cand.sceneGeneration;
            state.published.extent = cand.extent;
            state.published.unjitteredProj = cand.unjitteredProj;
            state.published.nearPlane = cand.nearPlane;
            state.published.farPlane = cand.farPlane;
            state.published.readIndex = cand.writeIndex;
        }

        if (state.destroyDeferred) {
            finalizeDeferredDestroy(key);
        }
    }
    m_pendingKeys.clear();
}

void ShadowRangeHistoryStore::abortPendingFrame() noexcept {
    std::vector<ViewHistoryKey> keys = std::move(m_pendingKeys);
    m_pendingKeys.clear();
    for (const ViewHistoryKey key : keys) {
        abortView(key);
    }
}

void ShadowRangeHistoryStore::abortView(ViewHistoryKey key) noexcept {
    auto it = m_views.find(key);
    if (it == m_views.end()) {
        return;
    }
    ViewState& state = it->second;
    if (!state.pending.active) {
        return;
    }
    const bool createdEntry = state.pending.createdEntry;
    state.pending = {};
    std::erase(m_pendingKeys, key);

    if (createdEntry || state.destroyDeferred) {
        retireViewResources(state);
        m_views.erase(it);
    }
}

void ShadowRangeHistoryStore::destroyView(ViewHistoryKey key) noexcept {
    auto it = m_views.find(key);
    if (it == m_views.end()) {
        return;
    }
    if (it->second.pending.active) {
        it->second.destroyDeferred = true;
        return;
    }
    retireViewResources(it->second);
    m_views.erase(it);
}

void ShadowRangeHistoryStore::releaseAll() noexcept {
    m_pendingKeys.clear();
    for (auto& [key, state] : m_views) {
        retireViewResources(state);
    }
    m_views.clear();
    if (m_emptyHistoryBuffer.valid()) {
        static_cast<void>(m_device.buffers().destroy(m_emptyHistoryBuffer));
        m_emptyHistoryBuffer = {};
    }
}

std::uint64_t ShadowRangeHistoryStore::totalEstimatedVramBytes() const noexcept {
    std::uint64_t total = 0u;
    for (const auto& [key, state] : m_views) {
        for (const auto& slot : state.slots) {
            if (slot.buffer.valid()) {
                total += sizeof(gpu::ShadowRangeHistoryGpu);
            }
        }
    }
    return total;
}

void ShadowRangeHistoryStore::retireViewResources(ViewState& state) noexcept {
    // RHI BufferStore::destroy() immediately invalidates the CPU handle and defers underlying
    // VkBuffer/VMA reclamation through the device RetireQueue, so no synchronous queues().wait()
    // is ever needed here (matching ViewHistoryStore and OcclusionHistoryStore).
    for (auto& slot : state.slots) {
        if (slot.buffer.valid()) {
            static_cast<void>(m_device.buffers().destroy(slot.buffer));
            slot.buffer = {};
            slot.lastUseSync = {};
        }
    }
}

void ShadowRangeHistoryStore::finalizeDeferredDestroy(ViewHistoryKey key) noexcept {
    auto it = m_views.find(key);
    if (it == m_views.end()) {
        return;
    }
    retireViewResources(it->second);
    m_views.erase(it);
}

} // namespace ar::render
