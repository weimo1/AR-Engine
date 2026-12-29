#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <unordered_map>
#include <vector>

#include <glm/mat4x4.hpp>

#include "SdsmGpu.h"
#include "core/Error.h"
#include "render/View.h"
#include "rhi/Handles.h"
#include "rhi/Queue.h"
#include "rhi/Types.h"

namespace ar::rhi {
class Device;
} // namespace ar::rhi

namespace ar::render {

struct ShadowRangeHistoryBeginRequest {
    ViewHistoryKey key{};
    std::uint64_t sceneGeneration = 0u;
    rhi::Extent2D extent{};
    glm::mat4 unjitteredProj{1.0F};
    float nearPlane = 0.0F;
    float farPlane = 0.0F;
    bool cameraCut = false;
    bool freezeAdaptiveRange = false;
    bool freezeFrustum = false;
};

// Non-owning per-frame lease for T145.4 adaptive shadow range history.
// Strictly decoupled from TAA/GTAO ViewHistoryStore and HZB OcclusionHistoryStore.
struct ShadowRangeHistoryLease {
    bool hasValidPrevHistory = false;
    bool resetHistory = true;
    bool slotExhausted = false;
    rhi::BufferHandle prevHistoryBuffer{};
    rhi::BufferHandle nextHistoryBuffer{};
    std::uint64_t estimatedVramBytes = 0u;
};

// Dedicated cross-frame owner for 32-byte ShadowRangeHistoryGpu slots per ViewHistoryKey.
// Two-phase publication guarantees uncommitted or cancelled frames never corrupt published history,
// and 4 SyncPoint-guarded slots prevent overwriting a buffer still in flight on the GPU.
class ShadowRangeHistoryStore {
public:
    static constexpr std::uint32_t kMaxHistorySlots = 4u;
    static_assert(
        kMaxHistorySlots >= 4u,
        "ShadowRangeHistoryStore requires >= 4 slots (> max 3 frames-in-flight)");

    explicit ShadowRangeHistoryStore(rhi::Device& device) noexcept;
    ~ShadowRangeHistoryStore();

    ShadowRangeHistoryStore(const ShadowRangeHistoryStore&) = delete;
    ShadowRangeHistoryStore& operator=(const ShadowRangeHistoryStore&) = delete;

    [[nodiscard]] std::expected<ShadowRangeHistoryLease, core::Error>
    beginView(const ShadowRangeHistoryBeginRequest& request);

    [[nodiscard]] std::expected<bool, core::Error> stageViewDisabled(ViewHistoryKey key);

    void commitPendingFrame(rhi::SyncPoint submitted) noexcept;
    void abortPendingFrame() noexcept;
    void abortView(ViewHistoryKey key) noexcept;
    void destroyView(ViewHistoryKey key) noexcept;
    void releaseAll() noexcept;

    [[nodiscard]] std::uint64_t totalEstimatedVramBytes() const noexcept;
    [[nodiscard]] std::size_t activeViewCount() const noexcept {
        return m_views.size();
    }
    [[nodiscard]] std::uint64_t slotExhaustionCount() const noexcept {
        return m_slotExhaustionCount;
    }

private:
    struct KeyHash {
        std::size_t operator()(ViewHistoryKey k) const noexcept {
            const std::uint64_t mixed =
                (static_cast<std::uint64_t>(k.viewId) * 0x9E3779B97F4A7C15ull) ^ k.incarnation;
            return static_cast<std::size_t>(mixed ^ (mixed >> 33u));
        }
    };

    struct HistorySlot {
        rhi::BufferHandle buffer{};
        rhi::SyncPoint lastUseSync{};
    };

    struct PublishedState {
        bool hasValidHistory = false;
        bool wasFrozen = false;
        std::uint64_t sceneGeneration = 0u;
        rhi::Extent2D extent{};
        glm::mat4 unjitteredProj{1.0F};
        float nearPlane = 0.0F;
        float farPlane = 0.0F;
        std::uint32_t readIndex = 0u;
    };

    struct PendingCandidate {
        bool active = false;
        bool createdEntry = false;
        bool disableOnly = false;
        bool slotExhausted = false;
        bool effectiveFreeze = false;
        bool readUsed = false;
        std::uint32_t readIndex = 0u;
        std::uint32_t writeIndex = 0u;
        std::uint64_t sceneGeneration = 0u;
        rhi::Extent2D extent{};
        glm::mat4 unjitteredProj{1.0F};
        float nearPlane = 0.0F;
        float farPlane = 0.0F;
    };

    struct ViewState {
        PublishedState published{};
        std::array<HistorySlot, kMaxHistorySlots> slots{};
        PendingCandidate pending{};
        bool destroyDeferred = false;
    };

    [[nodiscard]] std::expected<rhi::BufferHandle, core::Error> ensureEmptyPlaceholderBuffer();
    void retireViewResources(ViewState& state) noexcept;
    void finalizeDeferredDestroy(ViewHistoryKey key) noexcept;

    rhi::Device& m_device;
    rhi::BufferHandle m_emptyHistoryBuffer{};
    std::unordered_map<ViewHistoryKey, ViewState, KeyHash> m_views;
    std::vector<ViewHistoryKey> m_pendingKeys;
    std::uint64_t m_slotExhaustionCount = 0u;
};

} // namespace ar::render
