#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "core/Error.h"
#include "core/Memory.h"
#include "core/Uuid.h"
#include "render/graph/BindingTrace.h"
#include "render/graph/PassContext.h"
#include "render/graph/RenderGraphTypes.h"
#include "rhi/Binding.h"
#include "rhi/Buffer.h"
#include "rhi/CommandContext.h"
#include "rhi/Device.h"
#include "rhi/Image.h"
#include "rhi/Queue.h"
#include "rhi/Swapchain.h"

namespace ar::render {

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

    // Read-only diagnostic queries (do not mutate cache counters or register new slots).
    [[nodiscard]] std::optional<rhi::BindingInfo>
    findImageBindingInfo(rhi::ImageViewHandle view, rhi::BindlessKind kind) const noexcept;
    [[nodiscard]] std::optional<rhi::BindingInfo> findBufferBindingInfo(
        rhi::BufferHandle buffer,
        std::uint64_t offset,
        std::uint64_t size,
        rhi::BindlessKind kind) const noexcept;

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
// Lifetime contract:
// - The borrowed rhi::Device must outlive this receipt, and explicit commit()/abort() should run
//   before Device::close().
// - After a successful CommandContext::submit(), callers must call commit(device, submitPoint).
// - If an active receipt is destroyed or overwritten without an explicit commit()/abort(), it
//   retires checkouts conservatively against the queue's latest submitted SyncPoint (or immediate
//   abort when nothing has been submitted on that queue) so already-submitted GPU work is never
//   prematurely reused.
class RgExecutionReceipt {
public:
    RgExecutionReceipt() = default;
    ~RgExecutionReceipt() noexcept;

    RgExecutionReceipt(const RgExecutionReceipt&) = delete;
    RgExecutionReceipt& operator=(const RgExecutionReceipt&) = delete;
    RgExecutionReceipt(RgExecutionReceipt&& other) noexcept;
    RgExecutionReceipt& operator=(RgExecutionReceipt&& other) noexcept;

    [[nodiscard]] bool active() const noexcept {
        return !m_uniqueImages.empty() || !m_uniqueBuffers.empty();
    }

    void commit(rhi::Device& device, rhi::SyncPoint submitPoint) noexcept;
    void abort(rhi::Device& device) noexcept;

private:
    friend class RenderGraph;

    void retireConservatively() noexcept;

    rhi::Device* m_device = nullptr;
    rhi::QueueType m_queueRole = rhi::QueueType::Graphics;
    std::vector<rhi::ImageHandle> m_uniqueImages;
    std::vector<rhi::BufferHandle> m_uniqueBuffers;
    std::weak_ptr<detail::BindingTraceState> m_bindingTrace{};
    std::uint64_t m_traceCaptureToken = 0u;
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
    [[nodiscard]] RgGraphIdentity identity() const noexcept;
    [[nodiscard]] std::size_t frameCopiedBytes() const noexcept;
    [[nodiscard]] bool hasSetupError() const noexcept;
    [[nodiscard]] const std::optional<core::Error>& setupError() const noexcept;

    // Attaches or detaches a caller-owned on-demand BindingTraceSession via weak lifetime tracking.
    // Destroying the session before execute()/commit()/abort() is safe. When disabled or detached,
    // recording incurs zero per-draw heap allocations and zero std::string formatting (graph setup
    // retains small linear FrameLinearArena string copies for deferred-record lifetime safety).
    void setBindingTrace(BindingTraceSession* session) noexcept;
    [[nodiscard]] bool hasBindingTrace() const noexcept;

    // Copies a transient string into the bound FrameLinearArena so deferred recording callbacks
    // never hold dangling std::string_view references.
    [[nodiscard]] std::string_view internFrameString(std::string_view text);

    [[nodiscard]] static constexpr std::optional<std::size_t>
    checkedCopyByteCount(std::size_t elementCount, std::size_t elementBytes) noexcept {
        if (elementBytes == 0u || elementCount == 0u) {
            return std::size_t{0u};
        }
        if (elementCount > (std::numeric_limits<std::size_t>::max)() / elementBytes) {
            return std::nullopt;
        }
        return elementCount * elementBytes;
    }

    // Copies a whitelisted self-contained CPU slice into the bound frame arena and binds it to
    // this graph instance + generation. Empty inputs do not allocate arena bytes but still bind to
    // this graph identity. Allocation/overflow failure records setupError so the failed graph
    // cannot be compiled or submitted.
    template <typename T>
        requires kIsFrameCopyable<T>
    [[nodiscard]] std::expected<FrameArray<T>, core::Error>
    copyToFrame(std::span<const T> source, std::string_view ownerLabel = {}) {
        if (auto stateOk = validateCopyToFrameState(ownerLabel); !stateOk) {
            return std::unexpected(std::move(stateOk.error()));
        }
        const RgGraphIdentity owner = identity();
        if (source.empty()) {
            return FrameArray<T>{std::span<const T>{}, owner};
        }
        const auto byteCount = checkedCopyByteCount(source.size(), sizeof(T));
        if (!byteCount.has_value()) {
            return std::unexpected(recordFrameCopyOverflow(ownerLabel, source.size(), sizeof(T)));
        }
        auto mem = allocateFrameCopyBytes(*byteCount, alignof(T), ownerLabel);
        if (!mem) {
            return std::unexpected(std::move(mem.error()));
        }
        std::memcpy(*mem, source.data(), *byteCount);
        return FrameArray<T>{std::span<const T>{static_cast<const T*>(*mem), source.size()}, owner};
    }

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
    [[nodiscard]] std::expected<void, core::Error>
    validateCopyToFrameState(std::string_view ownerLabel);
    [[nodiscard]] core::Error
    recordFrameCopyOverflow(std::string_view ownerLabel, std::size_t count, std::size_t elemBytes);
    [[nodiscard]] std::expected<void*, core::Error>
    allocateFrameCopyBytes(std::size_t bytes, std::size_t alignment, std::string_view ownerLabel);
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
