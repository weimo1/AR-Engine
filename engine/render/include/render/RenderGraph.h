#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

#include "core/Error.h"
#include "core/Memory.h"
#include "core/Uuid.h"
#include "render/PassContext.h"
#include "render/RenderGraphTypes.h"
#include "rhi/Binding.h"
#include "rhi/Buffer.h"
#include "rhi/CommandContext.h"
#include "rhi/Device.h"
#include "rhi/Image.h"
#include "rhi/PresentationGraph.h"
#include "rhi/Queue.h"
#include "rhi/Swapchain.h"

namespace ar::render {

// ============================================================================
// Legacy static graph planner (retained for strangler coexistence until P4c-2).
// ============================================================================
using rhi::GraphLayout;
using rhi::GraphUsage;
using rhi::GraphUsageMask;

constexpr GraphUsageMask usageMask(GraphUsage usage) noexcept {
    return static_cast<GraphUsageMask>(usage);
}

enum class GraphAspect { Color, Depth };

struct GraphImage {
    std::uint32_t mipCount = 1;
    std::uint32_t layerCount = 1;
    GraphAspect aspect = GraphAspect::Color;
};

struct GraphAccess {
    std::uint32_t image;
    std::uint32_t mip;
    std::uint32_t layer;
    GraphUsage usage;
    bool discardContents = false;
};

struct GraphPass {
    std::span<const GraphAccess> accesses;
    bool readsIndirectResources = false;
    std::span<const GraphAccess> indirectReads{};
};

struct GraphSubresourceState {
    std::uint32_t image;
    std::uint32_t mip;
    std::uint32_t layer;
    GraphLayout layout;
    GraphUsageMask usages;
};

struct GraphDeclaration {
    std::span<const GraphImage> images;
    std::span<const GraphPass> passes;
    std::span<const GraphSubresourceState> imports{};
};

struct GraphBarrier {
    GraphAccess target;
    // A discard controls content preservation. Prior accesses remain in this mask.
    GraphUsageMask priorUsages;
    GraphUsageMask nextUsages;
    GraphLayout previousLayout;
    GraphLayout nextLayout;
};

struct GraphPlan {
    // Indexed by declaration order. Empty entries still correspond to a pass.
    std::vector<std::vector<GraphBarrier>> beforePass;
    std::vector<GraphSubresourceState> finalStates;
};

enum class GraphErrorCode {
    UninitializedRead,
    ConflictingAccess,
    OutOfRange,
    InvalidAccess,
    InvalidImport,
    MissingIndirectReads
};

struct GraphError {
    GraphErrorCode code;
    // An invalid import has pass == noPass.
    static constexpr std::size_t noPass = static_cast<std::size_t>(-1);
    std::size_t pass;
    std::uint32_t image;
    std::uint32_t mip;
    std::uint32_t layer;
};

std::expected<GraphPlan, GraphError> planRenderGraph(const GraphDeclaration& declaration);

// ============================================================================
// Phase 4 Dynamic RenderGraph (FrameLinearArena-backed, typed-token, narrow-context).
// ============================================================================

// Caches Bindless slots keyed by (ImageViewHandle, BindlessKind) and (BufferHandle, offset, size,
// BindlessKind) across frames so steady-state pooled transient views incur zero descriptor writes
// and zero slot churn. Evicted views/buffers are auto-unregistered by RHI cascade retirement and
// pruned lazily on lookup or via pruneInvalid().
class TransientBindingCache {
public:
    struct Impl;

    TransientBindingCache();
    ~TransientBindingCache();

    TransientBindingCache(const TransientBindingCache&) = delete;
    TransientBindingCache& operator=(const TransientBindingCache&) = delete;
    TransientBindingCache(TransientBindingCache&&) noexcept;
    TransientBindingCache& operator=(TransientBindingCache&&) noexcept;

    [[nodiscard]] std::expected<std::uint32_t, core::Error>
    resolveSampledImage(rhi::Device& device, rhi::ImageViewHandle view);
    [[nodiscard]] std::expected<std::uint32_t, core::Error>
    resolveStorageImage(rhi::Device& device, rhi::ImageViewHandle view);
    [[nodiscard]] std::expected<std::uint32_t, core::Error> resolveStorageBuffer(
        rhi::Device& device,
        rhi::BufferHandle buffer,
        std::uint64_t offset = 0u,
        std::uint64_t size = rhi::kWholeSize);
    [[nodiscard]] std::expected<std::uint32_t, core::Error> resolveUniformBuffer(
        rhi::Device& device,
        rhi::BufferHandle buffer,
        std::uint64_t offset = 0u,
        std::uint64_t size = rhi::kWholeSize);

    void pruneInvalid(const rhi::Device& device);
    void clear(rhi::BindingSystem& binding);

    [[nodiscard]] std::size_t cachedImageViewCount() const noexcept;
    [[nodiscard]] std::size_t cachedBufferCount() const noexcept;
    [[nodiscard]] std::uint64_t cacheHits() const noexcept;
    [[nodiscard]] std::uint64_t cacheMisses() const noexcept;

private:
    std::unique_ptr<Impl> m_impl;
};

// Tracks live transient pool checkouts acquired during RenderGraph::execute() when callers manage
// CommandContext::submit() externally; prefer RenderGraph::executeAndSubmit() for single-call
// transactional commit/rollback.
class RgExecutionReceipt {
public:
    RgExecutionReceipt() = default;
    ~RgExecutionReceipt() = default;

    RgExecutionReceipt(const RgExecutionReceipt&) = delete;
    RgExecutionReceipt& operator=(const RgExecutionReceipt&) = delete;
    RgExecutionReceipt(RgExecutionReceipt&&) noexcept = default;
    RgExecutionReceipt& operator=(RgExecutionReceipt&&) noexcept = default;

    [[nodiscard]] bool active() const noexcept {
        return !m_uniqueImages.empty() || !m_uniqueBuffers.empty();
    }

    void commit(rhi::Device& device, rhi::SyncPoint submitPoint) noexcept;
    void abort(rhi::Device& device) noexcept;

private:
    friend class RenderGraph;

    std::vector<rhi::ImageHandle> m_uniqueImages;
    std::vector<rhi::BufferHandle> m_uniqueBuffers;
};

// Per-frame dynamic RenderGraph backed by a caller-owned core::FrameLinearArena.
// Steady-state construction and compile() perform zero heap allocations (including Arena-hosted
// PassData and record lambdas). Single-thread owned.
class RenderGraph {
public:
    RenderGraph();
    ~RenderGraph();

    RenderGraph(const RenderGraph&) = delete;
    RenderGraph& operator=(const RenderGraph&) = delete;
    RenderGraph(RenderGraph&&) noexcept;
    RenderGraph& operator=(RenderGraph&&) noexcept;

    // Resets the graph for a new frame on `arena` (increments graphGen to invalidate prior-frame
    // handles and tokens). Does not reset `arena` itself so callers may share one frame arena
    // across multiple subsystems.
    void reset(core::FrameLinearArena& arena);
    // Releases callback captures and invalidates handles before the bound arena is reset.
    // Does not allocate; call reset() before declaring the next graph.
    void clear() noexcept;

    [[nodiscard]] std::uint32_t generation() const noexcept;

    // Metadata for input-range validation without exposing a physical resource or access token.
    [[nodiscard]] std::optional<std::uint64_t> bufferSize(RgBuffer buffer) const noexcept;
    [[nodiscard]] std::optional<RgTextureDesc> textureDesc(RgTexture texture) const noexcept;

    // Virtual transient resources (physical usage flags are inferred during compile()).
    [[nodiscard]] RgTexture createTexture(RgName name, const RgTextureDesc& desc);
    [[nodiscard]] RgBuffer createBuffer(RgName name, const RgBufferDesc& desc);

    // Imported persistent resources (auto-snapshotted from RHI stores).
    [[nodiscard]] RgTexture importTexture(
        RgName name,
        const rhi::ImageStore& images,
        rhi::ImageHandle handle,
        std::optional<rhi::ImageLayout> requiredFinalLayout = std::nullopt);
    [[nodiscard]] RgBuffer importBuffer(
        RgName name,
        const rhi::BufferStore& buffers,
        rhi::BufferHandle handle,
        RgBufferSyncState initialState = {},
        std::optional<RgBufferSyncState> requiredFinalState = std::nullopt);

    // Explicit-state import overloads (for offline compilation tests or pre-snapshotted states).
    [[nodiscard]] RgTexture importTexture(
        RgName name,
        const RgTextureDesc& desc,
        rhi::ImageHandle handle,
        std::span<const rhi::SubresourceStateSpan> initialStates,
        std::optional<rhi::ImageLayout> requiredFinalLayout = std::nullopt);
    [[nodiscard]] RgBuffer importBuffer(
        RgName name,
        const RgBufferDesc& desc,
        rhi::BufferHandle handle,
        RgBufferSyncState initialState = {},
        std::optional<RgBufferSyncState> requiredFinalState = std::nullopt);

    // Explicit versioned read-only Bindless group import (e.g. material textures or IBL bundle).
    [[nodiscard]] RgBindlessGroup importBindlessGroup(
        RgName name, const rhi::ImageStore& images, std::span<const rhi::ImageHandle> handles);

    template <typename PassData, typename SetupFn, typename RecordFn>
        requires std::is_default_constructible_v<PassData> &&
                 std::is_invocable_v<SetupFn&, RasterPassBuilder&, PassData&> &&
                 std::is_invocable_v<RecordFn&, RasterContext&, const PassData&>
    std::uint16_t addRasterPass(
        RgName name, SetupFn&& setup, RecordFn&& record, RgPassFlags flags = RgPassFlags::None) {
        return addPassImpl<PassData, RasterPassBuilder, RasterContext>(
            name,
            RgPassType::Raster,
            flags,
            std::forward<SetupFn>(setup),
            std::forward<RecordFn>(record));
    }

    template <typename PassData, typename SetupFn, typename RecordFn>
        requires std::is_default_constructible_v<PassData> &&
                 std::is_invocable_v<SetupFn&, ComputePassBuilder&, PassData&> &&
                 std::is_invocable_v<RecordFn&, ComputeContext&, const PassData&>
    std::uint16_t addComputePass(
        RgName name, SetupFn&& setup, RecordFn&& record, RgPassFlags flags = RgPassFlags::None) {
        return addPassImpl<PassData, ComputePassBuilder, ComputeContext>(
            name,
            RgPassType::Compute,
            flags,
            std::forward<SetupFn>(setup),
            std::forward<RecordFn>(record));
    }

    template <typename PassData, typename SetupFn, typename RecordFn>
        requires std::is_default_constructible_v<PassData> &&
                 std::is_invocable_v<SetupFn&, TransferPassBuilder&, PassData&> &&
                 std::is_invocable_v<RecordFn&, TransferContext&, const PassData&>
    std::uint16_t addTransferPass(
        RgName name, SetupFn&& setup, RecordFn&& record, RgPassFlags flags = RgPassFlags::None) {
        return addPassImpl<PassData, TransferPassBuilder, TransferContext>(
            name,
            RgPassType::Transfer,
            flags,
            std::forward<SetupFn>(setup),
            std::forward<RecordFn>(record));
    }

    // Explicit execution ordering dependency (producer must execute before consumer; if consumer
    // survives dead-pass culling, producer is also kept alive). Cycles are rejected in compile().
    void addDependency(std::uint16_t producerPass, std::uint16_t consumerPass);

    // Validates declarations, detects cycles/conflicts/uninitialized reads, performs reverse
    // dead-pass culling, infers minimal physical ImageUsage/BufferUsage, computes lifetimes, and
    // compiles coalesced subresource Sync2 barriers. Usable offline without a GPU device.
    [[nodiscard]] std::expected<RgCompileStats, core::Error> compile();

    // Records all surviving passes into an already-begun CommandContext. Callers MUST commit or
    // abort the returned RgExecutionReceipt based on CommandContext::submit() outcome.
    [[nodiscard]] std::expected<RgExecutionReceipt, core::Error>
    execute(rhi::Device& device, rhi::CommandContext& cmd, TransientBindingCache& bindingCache);

    // Transactional one-shot: cmd.begin() -> execute() -> cmd.submit() -> commit receipt.
    // On any error (recording or submit failure), calls cmd.discard() and aborts all transient
    // checkouts with zero external state pollution.
    [[nodiscard]] std::expected<rhi::SyncPoint, core::Error> executeAndSubmit(
        rhi::Device& device,
        rhi::CommandContext& cmd,
        TransientBindingCache& bindingCache,
        std::span<const rhi::QueueWait> waits = {},
        rhi::Swapchain* presentSwapchain = nullptr);

    // Read-only post-compile inspection (zero heap allocation, returns arena-backed spans).
    [[nodiscard]] bool isCompiled() const noexcept;
    [[nodiscard]] RgCompileStats compileStats() const noexcept;
    [[nodiscard]] bool isPassCulled(std::uint16_t passIndex) const noexcept;
    [[nodiscard]] std::span<const std::uint16_t> alivePassOrder() const noexcept;
    [[nodiscard]] rhi::ImageUsage inferredImageUsage(RgTexture texture) const noexcept;
    [[nodiscard]] rhi::BufferUsage inferredBufferUsage(RgBuffer buffer) const noexcept;
    [[nodiscard]] RgResourceLifetime textureLifetime(RgTexture texture) const noexcept;
    [[nodiscard]] RgResourceLifetime bufferLifetime(RgBuffer buffer) const noexcept;
    // Per mip/layer (mip * arrayLayers + layer). Empty before compile or for stale handles.
    [[nodiscard]] std::span<const RgReuseSourceScope>
    textureReuseSources(RgTexture texture) const noexcept;
    [[nodiscard]] RgReuseSourceScope bufferReuseSource(RgBuffer buffer) const noexcept;
    [[nodiscard]] std::span<const RgCompiledImageBarrier>
    passImageBarriers(std::uint16_t passIndex) const noexcept;
    [[nodiscard]] std::span<const RgCompiledBufferBarrier>
    passBufferBarriers(std::uint16_t passIndex) const noexcept;
    [[nodiscard]] std::span<const RgCompiledImageBarrier> epilogueImageBarriers() const noexcept;
    [[nodiscard]] std::span<const RgCompiledBufferBarrier> epilogueBufferBarriers() const noexcept;

private:
    using RecordInvokeFn = void (*)(void* fnStorage, void* context, const void* passData);
    using ArenaDestroyFn = void (*)(void* obj) noexcept;

    [[nodiscard]] void* allocateArenaRaw(std::size_t bytes, std::size_t alignment);
    void registerArenaDestructor(void* obj, ArenaDestroyFn dtor);
    [[nodiscard]] std::uint16_t beginPassEntry(
        RgName name,
        RgPassType type,
        RgPassFlags flags,
        const void* passData,
        void* fnStorage,
        RecordInvokeFn invokeFn);
    void finishPassEntry(std::uint16_t passIndex);

    template <
        typename PassData,
        typename BuilderT,
        typename ContextT,
        typename SetupFn,
        typename RecordFn>
    std::uint16_t addPassImpl(
        RgName name, RgPassType type, RgPassFlags flags, SetupFn&& setup, RecordFn&& record) {
        using StoredRecordFn = std::decay_t<RecordFn>;

        void* dataMem = allocateArenaRaw(sizeof(PassData), alignof(PassData));
        void* fnMem = allocateArenaRaw(sizeof(StoredRecordFn), alignof(StoredRecordFn));
        if (dataMem == nullptr || fnMem == nullptr) {
            return kInvalidRgResourceId;
        }
        PassData* passData = ::new (dataMem) PassData();
        if constexpr (!std::is_trivially_destructible_v<PassData>) {
            registerArenaDestructor(
                passData, +[](void* p) noexcept { static_cast<PassData*>(p)->~PassData(); });
        }

        StoredRecordFn* storedFn = ::new (fnMem) StoredRecordFn(std::forward<RecordFn>(record));
        if constexpr (!std::is_trivially_destructible_v<StoredRecordFn>) {
            registerArenaDestructor(
                storedFn,
                +[](void* p) noexcept { static_cast<StoredRecordFn*>(p)->~StoredRecordFn(); });
        }

        const RecordInvokeFn invokeFn = +[](void* rawFn, void* rawCtx, const void* rawData) {
            auto& fn = *static_cast<StoredRecordFn*>(rawFn);
            auto& ctx = *static_cast<ContextT*>(rawCtx);
            const auto& data = *static_cast<const PassData*>(rawData);
            fn(ctx, data);
        };

        const std::uint16_t passIndex =
            beginPassEntry(name, type, flags, passData, storedFn, invokeFn);
        if (passIndex != kInvalidRgResourceId) {
            BuilderT builder(*m_state, passIndex);
            setup(builder, *passData);
            finishPassEntry(passIndex);
        }
        return passIndex;
    }

    std::unique_ptr<detail::RgGraphState> m_state;
};

} // namespace ar::render
