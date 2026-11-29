#pragma once

#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <volk.h>

#include "core/Error.h"
#include "core/ThreadAffinity.h"
#include "core/Uuid.h"
#include "rhi/GpuTimings.h"
#include "rhi/Handles.h"
#include "vulkan/core/VulkanDevice.h"

namespace ar::rhi::detail {

inline constexpr std::uint32_t kMaxTimedPassesPerSubmission = 64u;
inline constexpr std::uint32_t kTimestampQueriesPerPool = kMaxTimedPassesPerSubmission * 2u;

struct RecordedPassSpan {
    core::NameId passName{};
    std::string debugName;
    std::uint32_t beginQuery = 0u;
    std::uint32_t endQuery = 0u;
};

// Device-owned dynamic GPU timestamp pool ring (zero hardcoded pass names).
// Each slot owns one VkQueryPool; CommandContext acquires a free slot on the first timed pass of
// a recording, writes begin/end timestamps via vkCmdWriteTimestamp2, commits the slot on submit(),
// or rolls it back cleanly on discard(). Device harvests completed slots non-blockingly.
class GpuTimestampPool {
public:
    struct RecordingHandle {
        std::uint32_t slotIndex = UINT32_MAX;
        VkQueryPool queryPool = VK_NULL_HANDLE;
        std::uint32_t nextQuery = 0u;
        bool poolResetEmitted = false;
        std::vector<RecordedPassSpan> passes;
        bool overflowed = false;
    };

    [[nodiscard]] static std::expected<std::unique_ptr<GpuTimestampPool>, core::Error>
    create(const VulkanDevice& vulkan, std::uint32_t slotCount);

    ~GpuTimestampPool();

    GpuTimestampPool(const GpuTimestampPool&) = delete;
    GpuTimestampPool& operator=(const GpuTimestampPool&) = delete;

    [[nodiscard]] bool supported() const noexcept {
        return m_supported;
    }

    // Acquire an idle query pool slot for one recording. Returns std::nullopt if timestamps are
    // unsupported or all slots are currently in flight / recording.
    [[nodiscard]] std::optional<RecordingHandle>
    acquireForRecording(std::span<const std::uint64_t, kMaxPhysicalQueues> completedValues);

    // Commit a recorded batch after QueueScheduler::submitCommands() succeeds.
    void commitRecording(
        RecordingHandle&& handle, std::uint64_t submittedFrame, SyncPoint submitPoint);

    // Release a recording slot immediately without submitting.
    void discardRecording(RecordingHandle&& handle) noexcept;

    // Non-blockingly harvests all completed submissions whose SyncPoint is satisfied.
    void harvest(std::span<const std::uint64_t, kMaxPhysicalQueues> completedValues);

    [[nodiscard]] const GpuTimingFrame& lastTimingFrame() const noexcept {
        return m_lastFrame;
    }

    void shutdown(bool deviceLost) noexcept;

private:
    struct Slot {
        enum class State : std::uint8_t { Idle, Recording, Submitted };
        VkQueryPool pool = VK_NULL_HANDLE;
        State state = State::Idle;
        std::uint64_t submittedFrame = 0u;
        SyncPoint submitPoint{};
        std::vector<RecordedPassSpan> passes;
        bool overflowed = false;
    };

    explicit GpuTimestampPool(const VulkanDevice& vulkan, bool supported) noexcept
        : m_vulkan(&vulkan), m_supported(supported) {}

    core::ThreadOwnerGuard m_ownerThread;
    const VulkanDevice* m_vulkan = nullptr;
    bool m_supported = false;
    bool m_shutdown = false;
    std::vector<Slot> m_slots;
    GpuTimingFrame m_lastFrame{};
};

} // namespace ar::rhi::detail
