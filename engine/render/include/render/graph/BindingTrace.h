#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "render/graph/RenderGraphTypes.h"
#include "rhi/Binding.h"
#include "rhi/Capabilities.h"
#include "rhi/Queue.h"
#include "rhi/Types.h"

namespace ar::render {

enum class BindingTraceCommitState : std::uint8_t {
    Recorded = 0u,              // Recorded into a command buffer, not yet submitted
    Submitted = 1u,             // Explicitly submitted to GPU queue with a real SyncPoint
    Aborted = 2u,               // Explicitly aborted or discarded before GPU submission
    ConservativelyRetired = 3u, // Receipt destroyed/overwritten without explicit commit/abort
};

// Bounded on-demand capture filter. When enabled == false, RenderGraph recording incurs zero
// per-draw heap allocations, zero std::string formatting, and zero resource-lifetime changes
// (graph authoring still copies pass/shader/alias strings into the FrameLinearArena to keep
// deferred recording references lifetime-safe, and recording checks one pointer per pass).
struct BindingTraceFilter {
    bool enabled = false;
    std::optional<std::uint64_t> frameIndex{}; // Capture only this frame index (empty = any frame)
    std::optional<std::uint32_t> frameSlot{};  // Capture only this frame slot (empty = any slot)
    std::string passNameFilter{};              // Substring filter on pass name (empty = all passes)
    std::uint32_t maxPasses = 64u;
    std::uint32_t maxEntriesPerPass = 32u;
};

// Self-contained value snapshot of one resolved shader resource binding.
// Explicitly separates:
//   1. RenderGraph logical resource identity (rgResourceName, rgResourceId, rgVersion, rgGraphGen)
//   2. Physical RHI resource / view opaque handle values (physicalResourceRaw, physicalViewRaw)
//   3. CPU Bindless registration handle & generation (cpuHandleIndex, cpuHandleGeneration)
//   4. Shader-visible Bindless index (shaderIndex, backend-specific numeric slot)
struct BindingTraceEntry {
    std::string fieldName{};     // Stable Shader push-constant member name (e.g. depthSlot)
    std::string debugAlias{};    // Optional caller-supplied diagnostic alias (e.g. shadowDepth)
    std::string resourceUsage{}; // Semantic resource role (e.g. Depth2D, Color2D, ReadBuffer)

    // RenderGraph logical identity and subresource range.
    std::string rgResourceName{};
    std::uint16_t rgResourceId = kInvalidRgResourceId;
    std::uint16_t rgVersion = 0u;
    std::uint32_t rgGraphGen = 0u;
    bool isTexture = false;
    bool isBuffer = false;
    bool isSampler = false;
    rhi::SubresourceRange subresourceRange{};

    // Safe opaque RHI handle values (never raw Vulkan pointers).
    std::uint64_t physicalResourceRaw = 0u;
    std::uint64_t physicalViewRaw = 0u;

    // CPU Bindless handle vs. Shader index.
    rhi::BindlessKind bindlessKind = rhi::BindlessKind::SampledImage;
    std::uint32_t cpuHandleIndex = 0u;
    std::uint32_t cpuHandleGeneration = 0u;
    std::uint32_t shaderIndex = rhi::kBindlessDefaultSlot;

    // Resource layout metadata.
    rhi::Format textureFormat = rhi::Format::Undefined;
    rhi::Extent2D textureExtent{};
    std::uint32_t textureMipLevels = 0u;
    std::uint64_t bufferOffset = 0u;
    std::uint64_t bufferSize = 0u;
};

struct BindingTracePassSnapshot {
    std::string passName{};
    std::string shaderId{};
    std::string variantLabel{};
    rhi::BindingBackend backend = rhi::BindingBackend::DescriptorSet13;

    std::uint64_t frameIndex = 0u;
    std::uint32_t frameSlot = 0u;
    BindingTraceCommitState commitState = BindingTraceCommitState::Recorded;
    rhi::SyncPoint submitPoint{};

    std::vector<std::byte> pushConstantBytes{};
    std::string pushSummary{};
    std::vector<BindingTraceEntry> bindings{};

    [[nodiscard]] const BindingTraceEntry* findBinding(std::string_view fieldName) const noexcept;
};

struct BindingTraceFrameSnapshot {
    std::uint64_t frameIndex = 0u;
    std::uint32_t frameSlot = 0u;
    rhi::BindingBackend backend = rhi::BindingBackend::DescriptorSet13;
    BindingTraceCommitState commitState = BindingTraceCommitState::Recorded;
    rhi::SyncPoint submitPoint{};
    std::uint32_t droppedPasses = 0u;
    std::uint32_t droppedEntries = 0u;
    std::vector<BindingTracePassSnapshot> passes{};

    [[nodiscard]] std::size_t countPasses(std::string_view passName) const noexcept;
    [[nodiscard]] const BindingTracePassSnapshot*
    findPass(std::string_view passName) const noexcept;
    [[nodiscard]] const BindingTracePassSnapshot*
    findPassAt(std::string_view passName, std::size_t occurrence) const noexcept;
    [[nodiscard]] const BindingTracePassSnapshot*
    findPassByVariant(std::string_view passName, std::string_view variantLabel) const noexcept;
    [[nodiscard]] const BindingTraceEntry*
    findBinding(std::string_view passName, std::string_view fieldName) const noexcept;
    [[nodiscard]] const BindingTraceEntry* findBindingAt(
        std::string_view passName,
        std::size_t occurrence,
        std::string_view fieldName) const noexcept;
    [[nodiscard]] const BindingTraceEntry* findBindingByVariant(
        std::string_view passName,
        std::string_view variantLabel,
        std::string_view fieldName) const noexcept;
    [[nodiscard]] std::string formatReport() const;
};

namespace detail {

struct BindingTraceState;

[[nodiscard]] std::uint64_t
bindingTraceBegin(const std::shared_ptr<BindingTraceState>& state, rhi::BindingBackend backend);
[[nodiscard]] bool bindingTraceMatchesPass(
    const std::shared_ptr<BindingTraceState>& state, std::string_view passName) noexcept;
void bindingTraceRecordPass(
    const std::shared_ptr<BindingTraceState>& state, BindingTracePassSnapshot&& passSnapshot);
void bindingTraceMarkSubmitted(
    const std::weak_ptr<BindingTraceState>& weakState,
    std::uint64_t captureToken,
    rhi::SyncPoint submitPoint) noexcept;
void bindingTraceMarkAborted(
    const std::weak_ptr<BindingTraceState>& weakState, std::uint64_t captureToken) noexcept;
void bindingTraceMarkConservativelyRetired(
    const std::weak_ptr<BindingTraceState>& weakState,
    std::uint64_t captureToken,
    rhi::SyncPoint retirementFence) noexcept;

} // namespace detail

// Caller-owned on-demand Binding Trace session. Holds only owned value snapshots (never borrows
// RenderGraph arenas, tokens, or RHI device pointers after execute() returns).
// RenderGraph and RgExecutionReceipt hold only a weak handle to internal state, so destroying or
// detaching a session before receipt commit/abort/destruction is always memory-safe and never
// affects rendering, submission, or resource retirement.
class BindingTraceSession {
public:
    BindingTraceSession() = default;
    ~BindingTraceSession() = default;

    BindingTraceSession(const BindingTraceSession&) = delete;
    BindingTraceSession& operator=(const BindingTraceSession&) = delete;
    BindingTraceSession(BindingTraceSession&&) noexcept = default;
    BindingTraceSession& operator=(BindingTraceSession&&) noexcept = default;

    void setFilter(BindingTraceFilter filter);
    [[nodiscard]] const BindingTraceFilter& filter() const noexcept;

    // Configures the frame metadata for the next RenderGraph::execute() call.
    void setNextFrameContext(std::uint64_t frameIndex, std::uint32_t frameSlot) noexcept;

    [[nodiscard]] bool isEnabled() const noexcept;

    // Returns true only when tracing is enabled and the current frame matches the filter.
    [[nodiscard]] bool isCapturingActiveFrame() const noexcept;

    [[nodiscard]] bool matchesPass(std::string_view passName) const noexcept;

    // Lifecycle hooks (also reachable safely via weak state handles from RenderGraph/Receipt).
    std::uint64_t beginExecution(rhi::BindingBackend backend);
    void recordPass(BindingTracePassSnapshot&& passSnapshot);
    void markSubmitted(std::uint64_t captureToken, rhi::SyncPoint submitPoint) noexcept;
    void markAborted(std::uint64_t captureToken) noexcept;
    void markConservativelyRetired(
        std::uint64_t captureToken, rhi::SyncPoint retirementFence = {}) noexcept;

    [[nodiscard]] const std::optional<BindingTraceFrameSnapshot>& latestSnapshot() const noexcept;
    void clear() noexcept;

private:
    friend class RenderGraph;

    [[nodiscard]] std::shared_ptr<detail::BindingTraceState>& ensureState();
    [[nodiscard]] std::weak_ptr<detail::BindingTraceState> weakState();

    std::shared_ptr<detail::BindingTraceState> m_state{};
    std::uint64_t m_pendingFrameIndex = 0u;
    std::uint32_t m_pendingFrameSlot = 0u;
};

} // namespace ar::render
