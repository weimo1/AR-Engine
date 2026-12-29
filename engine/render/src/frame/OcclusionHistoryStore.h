#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <unordered_map>
#include <vector>

#include "InstanceGpu.h"
#include "MaterialGpu.h"
#include "core/Error.h"
#include "render/View.h"
#include "rhi/Handles.h"
#include "rhi/Queue.h"
#include "rhi/Types.h"

namespace ar::rhi {
class Device;
} // namespace ar::rhi

namespace ar::render {

struct OcclusionHistoryBeginRequest {
    ViewHistoryKey key{};
    std::uint32_t frameSlot = 0u;
    std::uint32_t gpuInstanceCount = 0u;
    std::uint64_t sceneGeneration = 0u;
    rhi::Extent2D extent{};
    glm::mat4 unjitteredProj{1.0F};
    bool cameraCut = false;
    bool freezeHistory = false;
    std::span<const gpu::InstanceGpu> currentInstances{};
    std::span<const std::uint64_t> currentObjectIds{};
    std::span<const gpu::MaterialGpu> currentMaterials{};
};

// Non-owning per-frame lease for T142 Two-Pass Occlusion Culling.
// Strictly decoupled from TAA/GTAO history pools in ViewHistoryStore.
struct OcclusionHistoryLease {
    bool hasValidHistory = false;
    bool frozen = false;
    std::uint32_t prevVisibilityCount = 0u;
    std::uint32_t curVisibilityCount = 0u;
    rhi::BufferHandle prevSlotMapBuffer{};    // CpuToGpu uint32_t[curVisibilityCount]
    rhi::BufferHandle prevVisibilityBuffer{}; // DeviceLocal uint32_t[prevVisibilityCount]
    rhi::BufferHandle curVisibilityBuffer{};  // DeviceLocal uint32_t[curVisibilityCount]
    std::uint64_t estimatedVramBytes = 0u;
};

// Private per-renderer cross-frame visibility history owner for T142 Two-Pass Occlusion Culling.
// Architecture mirrors ViewHistoryStore's proven two-phase publication:
//   - Stable objectId + geometry fingerprint + transform equality matching (never reuses raw row
//     indices across frames; new, moved, recreated, or unknown instances map to
//     kTwoPassForceMainSlot).
//   - Multi-slot GPU visibility mask pool (4 B/instance) guarded by real queue SyncPoints so
//     in-flight frames never overwrite a buffer still being read on the GPU.
//   - Per-frame-slot prevSlotMap upload buffers so multi-slot in-flight frames never race.
//   - commitPendingFrame(SyncPoint) atomically swaps staged candidates only after real GPU submit;
//     abortPendingFrame() leaves prior published state untouched; destroyView() defers while
//     active.
class OcclusionHistoryStore {
public:
    static constexpr std::uint32_t kMaxFrameSlots = 4u;
    static constexpr std::uint32_t kMaxVisibilitySlots = 4u;
    // RHI supports up to 3 frames-in-flight; keeping >= 4 visibility slots ensures at least one
    // write slot distinct from published readIndex is complete under normal frame pacing.
    static_assert(
        kMaxVisibilitySlots >= 4u,
        "OcclusionHistoryStore requires at least 4 visibility slots (> max 3 frames-in-flight)");

    explicit OcclusionHistoryStore(rhi::Device& device) noexcept;
    ~OcclusionHistoryStore();

    OcclusionHistoryStore(const OcclusionHistoryStore&) = delete;
    OcclusionHistoryStore& operator=(const OcclusionHistoryStore&) = delete;

    [[nodiscard]] std::expected<OcclusionHistoryLease, core::Error>
    beginView(const OcclusionHistoryBeginRequest& request);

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
    [[nodiscard]] std::uint64_t recordTableReallocCount() const noexcept {
        return m_recordTableReallocCount;
    }

private:
    struct KeyHash {
        std::size_t operator()(ViewHistoryKey k) const noexcept {
            const std::uint64_t mixed =
                (static_cast<std::uint64_t>(k.viewId) * 0x9E3779B97F4A7C15ull) ^ k.incarnation;
            return static_cast<std::size_t>(mixed ^ (mixed >> 33u));
        }
    };

    struct PrevInstanceRecord {
        std::uint32_t prevIndex = 0u;
        glm::mat4 modelMatrix{1.0F};
        glm::vec3 boundsMin{0.0F};
        glm::vec3 boundsMax{0.0F};
        std::uint32_t firstIndex = 0u;
        std::uint32_t indexCount = 0u;
        std::int32_t vertexOffset = 0;
        std::uint32_t materialIndex = 0u;
        std::uint64_t materialFingerprint = 0u;
        bool hasMaterialFingerprint = false;
    };

    // Contiguous open-addressed hash table reused across frames via double buffering,
    // eliminating per-instance node malloc/free in steady-state Two-Pass rendering.
    struct FlatRecordTable {
        struct Entry {
            std::uint64_t objectId = 0u;
            PrevInstanceRecord record{};
        };

        std::vector<Entry> entries;
        std::vector<std::uint32_t> buckets; // 1-based entry index; 0 == empty; power-of-two size

        [[nodiscard]] static std::uint64_t hashObjectId(std::uint64_t x) noexcept {
            x ^= x >> 30u;
            x *= 0xBF58476D1CE4E5B9ull;
            x ^= x >> 27u;
            x *= 0x94D049BB133111EBull;
            x ^= x >> 31u;
            return x;
        }

        // Returns true if underlying heap buffers grew (for steady-state zero-alloc diagnostics).
        bool resetFor(std::uint32_t expectedCount);
        void clearKeepCapacity() noexcept {
            entries.clear();
        }
        [[nodiscard]] const PrevInstanceRecord* find(std::uint64_t objectId) const noexcept;
        void insertOrMarkDuplicate(std::uint64_t objectId, const PrevInstanceRecord& rec);
        void swap(FlatRecordTable& other) noexcept {
            entries.swap(other.entries);
            buckets.swap(other.buckets);
        }
    };

    struct VisibilityBufferSlot {
        rhi::BufferHandle buffer{};
        std::uint32_t capacity = 0u;
        bool initialized = false;
        rhi::SyncPoint lastUseSync{};
    };

    struct PublishedState {
        bool hasValidHistory = false;
        std::uint64_t sceneGeneration = 0u;
        rhi::Extent2D extent{};
        glm::mat4 unjitteredProj{1.0F};
        std::uint32_t readIndex = 0u;
        std::uint32_t prevInstanceCount = 0u;
        FlatRecordTable records;
    };

    struct PendingCandidate {
        bool active = false;
        bool createdEntry = false;
        bool disableOnly = false;
        bool frozen = false;
        bool hasStagingRecords = false;
        bool readUsed = false;
        std::uint32_t readIndex = 0u;
        std::uint32_t writeIndex = 0u;
        std::uint32_t mapSlotIndex = 0u;
        std::uint64_t sceneGeneration = 0u;
        rhi::Extent2D extent{};
        glm::mat4 unjitteredProj{1.0F};
        std::uint32_t instanceCount = 0u;
        rhi::BufferHandle newlyAllocatedVisBuffer{};
        std::uint32_t newlyAllocatedVisCap = 0u;
        rhi::BufferHandle retiredVisBuffer{};
        rhi::BufferHandle newlyAllocatedMapBuffer{};
        std::uint32_t newlyAllocatedMapCap = 0u;
        rhi::BufferHandle retiredMapBuffer{};
    };

    struct ViewState {
        PublishedState published;
        FlatRecordTable stagingRecords;
        std::array<VisibilityBufferSlot, kMaxVisibilitySlots> visBuffers{};
        std::array<VisibilityBufferSlot, kMaxFrameSlots> slotMapBuffers{};
        PendingCandidate pending;
        bool destroyDeferred = false;
    };

    void retireViewResources(ViewState& state) noexcept;
    void discardCandidate(ViewState& state) noexcept;
    void finalizeDeferredDestroy(ViewHistoryKey key) noexcept;

    rhi::Device& m_device;
    std::unordered_map<ViewHistoryKey, ViewState, KeyHash> m_views;
    std::vector<ViewHistoryKey> m_pendingKeys;
    std::vector<std::uint32_t> m_scratchSlotMap;
    std::uint64_t m_recordTableReallocCount = 0u;
};

} // namespace ar::render
