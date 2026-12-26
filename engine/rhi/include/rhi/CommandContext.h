#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>

#include "core/Error.h"
#include "core/Uuid.h"
#include "rhi/Handles.h"
#include "rhi/Queue.h"
#include "rhi/Types.h"

namespace ar::rhi {

namespace detail {
struct RhiAccess;
}

class Swapchain;

struct ColorAttachmentInfo {
    ImageViewHandle view{};
    ImageLayout layout = ImageLayout::ColorAttachment;
    LoadOp loadOp = LoadOp::Clear;
    StoreOp storeOp = StoreOp::Store;
    ClearColorValue clearValue{};
};

struct DepthAttachmentInfo {
    ImageViewHandle view{};
    ImageLayout layout = ImageLayout::DepthStencilAttachment;
    LoadOp loadOp = LoadOp::Clear;
    StoreOp storeOp = StoreOp::Store;
    ClearDepthStencilValue clearValue{};
};

struct RenderingInfo {
    Rect2D renderArea{};
    std::uint32_t layerCount = 1u;
    std::uint32_t viewMask = 0u;
    std::span<const ColorAttachmentInfo> colorAttachments;
    std::optional<DepthAttachmentInfo> depthAttachment;
    std::optional<DepthAttachmentInfo> stencilAttachment;
};

struct BufferCopyRegion {
    std::uint64_t srcOffset = 0u;
    std::uint64_t dstOffset = 0u;
    std::uint64_t size = 0u;
};

struct BufferImageCopyRegion {
    std::uint64_t bufferOffset = 0u;
    std::uint32_t bufferRowLength = 0u;
    std::uint32_t bufferImageHeight = 0u;
    ImageAspect aspect = ImageAspect::Color;
    std::uint32_t mipLevel = 0u;
    std::uint32_t baseArrayLayer = 0u;
    std::uint32_t layerCount = 1u;
    Offset3D imageOffset{};
    Extent3D imageExtent{};
};

struct ImageCopyRegion {
    ImageAspect srcAspect = ImageAspect::Color;
    std::uint32_t srcMipLevel = 0u;
    std::uint32_t srcBaseArrayLayer = 0u;
    std::uint32_t srcLayerCount = 1u;
    Offset3D srcOffset{};
    ImageAspect dstAspect = ImageAspect::Color;
    std::uint32_t dstMipLevel = 0u;
    std::uint32_t dstBaseArrayLayer = 0u;
    std::uint32_t dstLayerCount = 1u;
    Offset3D dstOffset{};
    Extent3D extent{};
};

struct ImageBlitRegion {
    ImageAspect srcAspect = ImageAspect::Color;
    std::uint32_t srcMipLevel = 0u;
    std::uint32_t srcBaseArrayLayer = 0u;
    std::uint32_t srcLayerCount = 1u;
    std::array<Offset3D, 2> srcOffsets{};
    ImageAspect dstAspect = ImageAspect::Color;
    std::uint32_t dstMipLevel = 0u;
    std::uint32_t dstBaseArrayLayer = 0u;
    std::uint32_t dstLayerCount = 1u;
    std::array<Offset3D, 2> dstOffsets{};
};

// Thin per-queue Vulkan command recorder owning per-frame-in-flight VkCommandPools.
// Automatically pins referenced resources in RetireQueue during recording; submit() converts
// pins into timeline SyncPoints and atomically publishes ImageStateDeltas, while discard() or
// submission failure releases pins immediately and discards all uncommitted image state deltas.
// Threading: single-context single-thread exclusive; distinct contexts may record independently.
class CommandContext {
public:
    struct Impl;

    ~CommandContext();

    CommandContext(const CommandContext&) = delete;
    CommandContext& operator=(const CommandContext&) = delete;
    CommandContext(CommandContext&&) = delete;
    CommandContext& operator=(CommandContext&&) = delete;

    [[nodiscard]] QueueType queueType() const noexcept;
    [[nodiscard]] bool isRecording() const noexcept;
    [[nodiscard]] std::uint32_t recordedDispatchCount() const noexcept;

    [[nodiscard]] std::expected<void, core::Error> begin();
    [[nodiscard]] std::expected<SyncPoint, core::Error>
    submit(std::span<const QueueWait> waits = {}, Swapchain* presentSwapchain = nullptr);
    void discard() noexcept;

    // Synchronization2 barriers
    void barrier(
        std::span<const BufferBarrier> bufferBarriers, std::span<const ImageBarrier> imageBarriers);
    void memoryBarrier(const MemoryBarrier& barrier);

    // Dynamic Rendering
    void beginRendering(const RenderingInfo& info);
    void endRendering();

    // Pipeline, global Bindless resources, push constants, and dynamic state
    void bindPipeline(PipelineHandle pipeline);
    void bindGlobalResources();
    void pushConstants(std::span<const std::byte> bytes, std::uint32_t offset = 0u);
    template <typename T>
        requires(std::is_trivially_copyable_v<T> && !std::is_pointer_v<T>)
    void pushConstants(const T& value, std::uint32_t offset = 0u) {
        pushConstants(std::as_bytes(std::span{&value, 1u}), offset);
    }

    void setViewport(const Viewport& viewport);
    void setScissor(const Rect2D& scissor);
    void setDepthBias(float constantFactor, float clamp, float slopeFactor);
    void bindVertexBuffer(std::uint32_t binding, BufferHandle buffer, std::uint64_t offset = 0u);
    void bindIndexBuffer(
        BufferHandle buffer, std::uint64_t offset = 0u, IndexType indexType = IndexType::Uint32);

    // Draw & Compute dispatch
    void draw(
        std::uint32_t vertexCount,
        std::uint32_t instanceCount = 1u,
        std::uint32_t firstVertex = 0u,
        std::uint32_t firstInstance = 0u);
    void drawIndexed(
        std::uint32_t indexCount,
        std::uint32_t instanceCount = 1u,
        std::uint32_t firstIndex = 0u,
        std::int32_t vertexOffset = 0,
        std::uint32_t firstInstance = 0u);
    void drawIndirect(
        BufferHandle buffer, std::uint64_t offset, std::uint32_t drawCount, std::uint32_t stride);
    void drawIndexedIndirect(
        BufferHandle buffer, std::uint64_t offset, std::uint32_t drawCount, std::uint32_t stride);
    void drawIndexedIndirectCount(
        BufferHandle buffer,
        std::uint64_t offset,
        BufferHandle countBuffer,
        std::uint64_t countOffset,
        std::uint32_t maxDrawCount,
        std::uint32_t stride);

    // Overflow-safe ceiling division for thread-to-workgroup dispatch conversion.
    // Returns 0 when either threads or groupSize is 0.
    [[nodiscard]] static constexpr std::uint32_t
    computeDispatchGroupCount(std::uint32_t threads, std::uint32_t groupSize) noexcept {
        if (threads == 0u || groupSize == 0u) {
            return 0u;
        }
        return (threads / groupSize) + ((threads % groupSize) != 0u ? 1u : 0u);
    }

    void dispatch(
        std::uint32_t groupCountX, std::uint32_t groupCountY = 1u, std::uint32_t groupCountZ = 1u);
    void dispatchThreads(
        std::uint32_t width,
        std::uint32_t height,
        std::uint32_t depth,
        std::uint32_t groupSizeX,
        std::uint32_t groupSizeY = 1u,
        std::uint32_t groupSizeZ = 1u);
    void dispatchIndirect(BufferHandle buffer, std::uint64_t offset);

    // Transfers, clears, and mipmap generation
    void copyBuffer(BufferHandle src, BufferHandle dst, std::span<const BufferCopyRegion> regions);
    void copyBufferToImage(
        BufferHandle src,
        ImageHandle dst,
        ImageLayout dstLayout,
        std::span<const BufferImageCopyRegion> regions);
    void copyImageToBuffer(
        ImageHandle src,
        ImageLayout srcLayout,
        BufferHandle dst,
        std::span<const BufferImageCopyRegion> regions);
    void copyImage(
        ImageHandle src,
        ImageLayout srcLayout,
        ImageHandle dst,
        ImageLayout dstLayout,
        std::span<const ImageCopyRegion> regions);
    void blitImage(
        ImageHandle src,
        ImageLayout srcLayout,
        ImageHandle dst,
        ImageLayout dstLayout,
        std::span<const ImageBlitRegion> regions,
        Filter filter = Filter::Linear);
    void fillBuffer(BufferHandle dst, std::uint64_t offset, std::uint64_t size, std::uint32_t data);
    void clearColorImage(
        ImageHandle dst,
        ImageLayout layout,
        const ClearColorValue& color,
        const SubresourceRange& range);
    void generateMipmaps(
        ImageHandle image,
        ImageLayout currentMip0Layout = ImageLayout::TransferDst,
        ImageLayout finalLayout = ImageLayout::ShaderReadOnly);

    // Debug labels & dynamic GPU timestamp pass markers
    void
    beginDebugLabel(std::string_view name, std::array<float, 4> rgba = {0.2F, 0.6F, 1.0F, 1.0F});
    void endDebugLabel();
    void
    insertDebugLabel(std::string_view name, std::array<float, 4> rgba = {0.2F, 0.6F, 1.0F, 1.0F});

    void beginGpuPass(core::NameId passName, std::string_view debugName = {});
    void endGpuPass();

private:
    friend struct detail::RhiAccess;

    explicit CommandContext(std::unique_ptr<Impl> impl) noexcept;

    [[nodiscard]] Impl& impl() noexcept {
        return *m_impl;
    }
    [[nodiscard]] const Impl& impl() const noexcept {
        return *m_impl;
    }

    std::unique_ptr<Impl> m_impl;
};

// Zero-overhead RAII guard pairing CommandContext::beginRendering / endRendering.
class ScopedRendering {
public:
    ScopedRendering(CommandContext& cmd, const RenderingInfo& info) : m_cmd(&cmd) {
        m_cmd->beginRendering(info);
    }
    ~ScopedRendering() {
        if (m_cmd != nullptr) {
            m_cmd->endRendering();
        }
    }

    ScopedRendering(const ScopedRendering&) = delete;
    ScopedRendering& operator=(const ScopedRendering&) = delete;
    ScopedRendering(ScopedRendering&& other) noexcept : m_cmd(other.m_cmd) {
        other.m_cmd = nullptr;
    }
    ScopedRendering& operator=(ScopedRendering&&) = delete;

private:
    CommandContext* m_cmd = nullptr;
};

// Zero-overhead RAII guard pairing CommandContext::beginDebugLabel / endDebugLabel.
class ScopedDebugLabel {
public:
    ScopedDebugLabel(
        CommandContext& cmd,
        std::string_view name,
        std::array<float, 4> rgba = {0.2F, 0.6F, 1.0F, 1.0F})
        : m_cmd(&cmd) {
        m_cmd->beginDebugLabel(name, rgba);
    }
    ~ScopedDebugLabel() {
        if (m_cmd != nullptr) {
            m_cmd->endDebugLabel();
        }
    }

    ScopedDebugLabel(const ScopedDebugLabel&) = delete;
    ScopedDebugLabel& operator=(const ScopedDebugLabel&) = delete;
    ScopedDebugLabel(ScopedDebugLabel&& other) noexcept : m_cmd(other.m_cmd) {
        other.m_cmd = nullptr;
    }
    ScopedDebugLabel& operator=(ScopedDebugLabel&&) = delete;

private:
    CommandContext* m_cmd = nullptr;
};

// Zero-overhead RAII guard pairing dynamic GPU pass timestamps (+ optional debug label).
class ScopedGpuPass {
public:
    ScopedGpuPass(
        CommandContext& cmd,
        core::NameId passName,
        std::string_view debugName = {},
        std::array<float, 4> rgba = {0.25F, 0.75F, 0.55F, 1.0F})
        : m_cmd(&cmd), m_hasLabel(!debugName.empty()) {
        if (m_hasLabel) {
            m_cmd->beginDebugLabel(debugName, rgba);
        }
        m_cmd->beginGpuPass(passName, debugName);
    }
    ~ScopedGpuPass() {
        if (m_cmd != nullptr) {
            m_cmd->endGpuPass();
            if (m_hasLabel) {
                m_cmd->endDebugLabel();
            }
        }
    }

    ScopedGpuPass(const ScopedGpuPass&) = delete;
    ScopedGpuPass& operator=(const ScopedGpuPass&) = delete;
    ScopedGpuPass(ScopedGpuPass&& other) noexcept
        : m_cmd(other.m_cmd), m_hasLabel(other.m_hasLabel) {
        other.m_cmd = nullptr;
        other.m_hasLabel = false;
    }
    ScopedGpuPass& operator=(ScopedGpuPass&&) = delete;

private:
    CommandContext* m_cmd = nullptr;
    bool m_hasLabel = false;
};

} // namespace ar::rhi
