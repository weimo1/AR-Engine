#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <type_traits>

#include "core/Error.h"
#include "render/RenderGraphTypes.h"
#include "rhi/Binding.h"
#include "rhi/Buffer.h"
#include "rhi/Capabilities.h"
#include "rhi/CommandContext.h"
#include "rhi/Device.h"
#include "rhi/Handles.h"
#include "rhi/Image.h"
#include "rhi/Pipeline.h"
#include "rhi/Sampler.h"
#include "rhi/Shader.h"
#include "rhi/Types.h"

namespace ar::render {

class RenderGraph;

namespace detail {
struct RgGraphState;
struct RgExecutionState;
} // namespace detail

class PassPrepareContext;

// Named Bindless sampler slots shared across passes to avoid duplicate registration/rollback.
struct SharedSamplerSlots {
    std::uint32_t pointRepeat = 0u;
    std::uint32_t linearClamp = 0u;
    std::uint32_t linearMipClamp = 0u;
    std::uint32_t shadowComparison = 0u;
    std::uint64_t bindingEpoch = 0u;
    std::uint32_t materialRepeat = 0u;

    [[nodiscard]] constexpr bool valid() const noexcept {
        return pointRepeat != 0u && linearClamp != 0u && linearMipClamp != 0u &&
               shadowComparison != 0u && materialRepeat != 0u;
    }
};

// Owns the 4 standard Bindless samplers shared across scene, display, and overlay passes.
// Call release(binding) before BindingSystem shutdown.
class SharedSamplers {
public:
    SharedSamplers() = default;
    SharedSamplers(const SharedSamplers&) = delete;
    SharedSamplers& operator=(const SharedSamplers&) = delete;

    [[nodiscard]] std::expected<void, core::Error> prepare(PassPrepareContext& ctx);
    void release(rhi::BindingSystem& binding) noexcept;

    [[nodiscard]] const SharedSamplerSlots& slots() const noexcept {
        return m_slots;
    }
    [[nodiscard]] bool valid() const noexcept {
        return m_slots.valid();
    }
    [[nodiscard]] std::uint64_t bindingEpoch() const noexcept {
        return m_slots.bindingEpoch;
    }

private:
    rhi::BindlessHandle m_pointRepeat{};
    rhi::BindlessHandle m_linearClamp{};
    rhi::BindlessHandle m_linearMipClamp{};
    rhi::BindlessHandle m_shadowComparison{};
    rhi::BindlessHandle m_materialRepeat{};
    SharedSamplerSlots m_slots{};
};

// Narrow preparation context passed to effect passes during init / resize / hot-reload.
// Exposes capability queries, shader/pipeline caches, samplers, bindless registration, and
// read-only buffer/image metadata without exposing queue submission, command contexts, or device
// teardown.
class PassPrepareContext {
public:
    explicit PassPrepareContext(
        rhi::Device& device, const SharedSamplerSlots* sharedSamplers = nullptr) noexcept
        : m_device(&device), m_sharedSamplers(sharedSamplers) {}

    [[nodiscard]] PassPrepareContext
    withSharedSamplers(const SharedSamplerSlots& slots) const noexcept {
        return PassPrepareContext(*m_device, &slots);
    }
    [[nodiscard]] const SharedSamplerSlots* sharedSamplers() const noexcept {
        return m_sharedSamplers;
    }

    [[nodiscard]] const rhi::DeviceCaps& caps() const noexcept {
        return m_device->caps();
    }
    [[nodiscard]] rhi::FormatFeatures formatFeatures(rhi::Format format) const noexcept {
        return m_device->formatFeatures(format);
    }
    [[nodiscard]] std::expected<rhi::ImageFormatSupport, core::Error>
    queryImageFormatSupport(const rhi::ImageFormatQuery& query) const {
        return m_device->queryImageFormatSupport(query);
    }

    [[nodiscard]] rhi::ShaderLibrary& shaders() noexcept {
        return m_device->shaders();
    }
    [[nodiscard]] rhi::PipelineCache& pipelines() noexcept {
        return m_device->pipelines();
    }
    [[nodiscard]] rhi::SamplerLibrary& samplers() noexcept {
        return m_device->samplers();
    }
    [[nodiscard]] rhi::BindingSystem& binding() noexcept {
        return m_device->binding();
    }
    [[nodiscard]] const rhi::BufferStore& buffers() const noexcept {
        return m_device->buffers();
    }
    [[nodiscard]] const rhi::ImageStore& images() const noexcept {
        return m_device->images();
    }

private:
    rhi::Device* m_device = nullptr;
    const SharedSamplerSlots* m_sharedSamplers = nullptr;
};

// Setup-phase builder for Raster passes. Declares color/depth attachments and resource reads,
// returning pass-local access tokens and updated SSA handles.
class RasterPassBuilder {
public:
    RasterPassBuilder(const RasterPassBuilder&) = delete;
    RasterPassBuilder& operator=(const RasterPassBuilder&) = delete;

    [[nodiscard]] RgTexture writeColor(
        std::uint32_t slot,
        RgTexture target,
        rhi::LoadOp loadOp = rhi::LoadOp::Clear,
        rhi::StoreOp storeOp = rhi::StoreOp::Store,
        rhi::ClearColorValue clearValue = {},
        RgSubresourceRange subresource = RgSubresourceRange::mip(0u, 0u, 1u));

    [[nodiscard]] RgTexture writeDepth(
        RgTexture target,
        rhi::LoadOp loadOp = rhi::LoadOp::Clear,
        rhi::StoreOp storeOp = rhi::StoreOp::Store,
        rhi::ClearDepthStencilValue clearValue = {},
        RgSubresourceRange subresource = RgSubresourceRange::mip(0u, 0u, 1u));

    [[nodiscard]] RgTexture readDepthAttachment(
        RgTexture target, RgSubresourceRange subresource = RgSubresourceRange::mip(0u, 0u, 1u));

    [[nodiscard]] RgSampledTexture readTexture(
        RgTexture texture,
        rhi::ImageAspect aspect = rhi::ImageAspect::None,
        RgSubresourceRange subresource = RgSubresourceRange::all(),
        rhi::ShaderStage stages = rhi::ShaderStage::Fragment);

    [[nodiscard]] RgBufferRead readBuffer(
        RgBuffer buffer,
        rhi::ShaderStage stages = rhi::ShaderStage::AllGraphics,
        bool isUniform = false);

    [[nodiscard]] RgVertexBuffer useVertexBuffer(RgBuffer buffer);
    [[nodiscard]] RgIndexBuffer useIndexBuffer(RgBuffer buffer);
    [[nodiscard]] RgIndirectBuffer useIndirectBuffer(RgBuffer buffer);

    void
    readBindlessGroup(RgBindlessGroup group, rhi::ShaderStage stages = rhi::ShaderStage::Fragment);

    void setRenderArea(rhi::Rect2D area) noexcept;
    void setDebugColor(std::array<float, 4> rgba) noexcept;
    void markSideEffect() noexcept;

private:
    friend class RenderGraph;

    RasterPassBuilder(detail::RgGraphState& state, std::uint16_t passIndex) noexcept
        : m_state(&state), m_passIndex(passIndex) {}

    detail::RgGraphState* m_state = nullptr;
    std::uint16_t m_passIndex = kInvalidRgResourceId;
};

// Setup-phase builder for Compute passes.
class ComputePassBuilder {
public:
    ComputePassBuilder(const ComputePassBuilder&) = delete;
    ComputePassBuilder& operator=(const ComputePassBuilder&) = delete;

    [[nodiscard]] RgSampledTexture readTexture(
        RgTexture texture,
        rhi::ImageAspect aspect = rhi::ImageAspect::None,
        RgSubresourceRange subresource = RgSubresourceRange::all());

    [[nodiscard]] RgStorageTexture readStorageTexture(
        RgTexture texture, RgSubresourceRange subresource = RgSubresourceRange::mip(0u, 0u, 1u));

    [[nodiscard]] RgStorageTextureWriteResult writeStorageTexture(
        RgTexture texture, RgSubresourceRange subresource = RgSubresourceRange::mip(0u, 0u, 1u));

    [[nodiscard]] RgStorageTextureWriteResult readWriteStorageTexture(
        RgTexture texture, RgSubresourceRange subresource = RgSubresourceRange::mip(0u, 0u, 1u));

    [[nodiscard]] RgBufferRead readBuffer(RgBuffer buffer, bool isUniform = false);
    [[nodiscard]] RgBufferWriteResult writeBuffer(RgBuffer buffer);
    [[nodiscard]] RgBufferWriteResult readWriteBuffer(RgBuffer buffer);
    [[nodiscard]] RgIndirectBuffer useIndirectBuffer(RgBuffer buffer);

    void readBindlessGroup(RgBindlessGroup group);
    void setDebugColor(std::array<float, 4> rgba) noexcept;
    void markSideEffect() noexcept;

private:
    friend class RenderGraph;

    ComputePassBuilder(detail::RgGraphState& state, std::uint16_t passIndex) noexcept
        : m_state(&state), m_passIndex(passIndex) {}

    detail::RgGraphState* m_state = nullptr;
    std::uint16_t m_passIndex = kInvalidRgResourceId;
};

// Setup-phase builder for Transfer passes (copies, blits, clears, readbacks).
class TransferPassBuilder {
public:
    TransferPassBuilder(const TransferPassBuilder&) = delete;
    TransferPassBuilder& operator=(const TransferPassBuilder&) = delete;

    [[nodiscard]] RgTransferTexture
    readTexture(RgTexture texture, RgSubresourceRange subresource = RgSubresourceRange::all());

    [[nodiscard]] RgTransferTextureWriteResult
    writeTexture(RgTexture texture, RgSubresourceRange subresource = RgSubresourceRange::all());

    [[nodiscard]] RgTransferBuffer readBuffer(RgBuffer buffer);
    [[nodiscard]] RgTransferBufferWriteResult writeBuffer(RgBuffer buffer);

    void setDebugColor(std::array<float, 4> rgba) noexcept;
    void markSideEffect() noexcept;

private:
    friend class RenderGraph;

    TransferPassBuilder(detail::RgGraphState& state, std::uint16_t passIndex) noexcept
        : m_state(&state), m_passIndex(passIndex) {}

    detail::RgGraphState* m_state = nullptr;
    std::uint16_t m_passIndex = kInvalidRgResourceId;
};

// Narrow Raster recording context. Exposes only drawing, pipeline/push constants, dynamic state,
// and pass-local token resolution. Deliberately hides CommandContext::begin/submit/discard,
// barriers, beginRendering/endRendering, compute dispatches, and transfers.
class RasterContext {
public:
    RasterContext(const RasterContext&) = delete;
    RasterContext& operator=(const RasterContext&) = delete;

    void bindPipeline(rhi::PipelineHandle pipeline);
    void pushConstants(std::span<const std::byte> bytes, std::uint32_t offset = 0u);
    template <typename T>
        requires(std::is_trivially_copyable_v<T> && !std::is_pointer_v<T>)
    void pushConstants(const T& value, std::uint32_t offset = 0u) {
        pushConstants(std::as_bytes(std::span{&value, 1u}), offset);
    }

    void setViewport(const rhi::Viewport& viewport);
    void setScissor(const rhi::Rect2D& scissor);
    void setDepthBias(float constantFactor, float clamp, float slopeFactor);
    void bindVertexBuffer(std::uint32_t binding, RgVertexBuffer buffer, std::uint64_t offset = 0u);
    void bindIndexBuffer(
        RgIndexBuffer buffer,
        std::uint64_t offset = 0u,
        rhi::IndexType indexType = rhi::IndexType::Uint32);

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
        RgIndirectBuffer buffer,
        std::uint64_t offset,
        std::uint32_t drawCount,
        std::uint32_t stride);
    void drawIndexedIndirect(
        RgIndirectBuffer buffer,
        std::uint64_t offset,
        std::uint32_t drawCount,
        std::uint32_t stride);
    void drawIndexedIndirectCount(
        RgIndirectBuffer buffer,
        std::uint64_t offset,
        RgIndirectBuffer countBuffer,
        std::uint64_t countOffset,
        std::uint32_t maxDrawCount,
        std::uint32_t stride);

    [[nodiscard]] std::uint32_t sampledSlot(RgSampledTexture token);
    [[nodiscard]] std::uint32_t bufferSlot(RgBufferRead token);
    [[nodiscard]] rhi::BufferView bufferView(RgBufferRead token);
    [[nodiscard]] std::uint64_t deviceAddress(RgBufferRead token);
    [[nodiscard]] rhi::Rect2D renderArea() const noexcept;
    [[nodiscard]] rhi::Extent2D renderExtent() const noexcept;

    template <typename T>
        requires kIsFrameCopyable<T>
    [[nodiscard]] std::span<const T> readArray(const FrameArray<T>& data) {
        if (!validateFrameArrayOwner(data.owner())) {
            return {};
        }
        return data.m_values;
    }

private:
    friend class RenderGraph;
    friend struct detail::RgExecutionState;

    [[nodiscard]] bool validateFrameArrayOwner(RgGraphIdentity owner);

    RasterContext(
        detail::RgExecutionState& exec, std::uint16_t passIndex, rhi::Rect2D renderArea) noexcept
        : m_exec(&exec), m_passIndex(passIndex), m_renderArea(renderArea) {}

    detail::RgExecutionState* m_exec = nullptr;
    std::uint16_t m_passIndex = kInvalidRgResourceId;
    rhi::Rect2D m_renderArea{};
};

// Narrow Compute recording context. Exposes only compute pipeline/push constants, dispatches, and
// pass-local token resolution.
class ComputeContext {
public:
    ComputeContext(const ComputeContext&) = delete;
    ComputeContext& operator=(const ComputeContext&) = delete;

    void bindPipeline(rhi::PipelineHandle pipeline);
    void pushConstants(std::span<const std::byte> bytes, std::uint32_t offset = 0u);
    template <typename T>
        requires(std::is_trivially_copyable_v<T> && !std::is_pointer_v<T>)
    void pushConstants(const T& value, std::uint32_t offset = 0u) {
        pushConstants(std::as_bytes(std::span{&value, 1u}), offset);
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
    void dispatchIndirect(RgIndirectBuffer buffer, std::uint64_t offset);

    [[nodiscard]] std::uint32_t sampledSlot(RgSampledTexture token);
    [[nodiscard]] std::uint32_t storageSlot(RgStorageTexture token);
    [[nodiscard]] std::uint32_t bufferSlot(RgBufferRead token);
    [[nodiscard]] std::uint32_t bufferSlot(RgBufferWrite token);
    [[nodiscard]] rhi::BufferView bufferView(RgBufferRead token);
    [[nodiscard]] rhi::BufferView bufferView(RgBufferWrite token);
    [[nodiscard]] std::uint64_t deviceAddress(RgBufferRead token);
    [[nodiscard]] std::uint64_t deviceAddress(RgBufferWrite token);

    template <typename T>
        requires kIsFrameCopyable<T>
    [[nodiscard]] std::span<const T> readArray(const FrameArray<T>& data) {
        if (!validateFrameArrayOwner(data.owner())) {
            return {};
        }
        return data.m_values;
    }

private:
    friend class RenderGraph;
    friend struct detail::RgExecutionState;

    [[nodiscard]] bool validateFrameArrayOwner(RgGraphIdentity owner);

    ComputeContext(detail::RgExecutionState& exec, std::uint16_t passIndex) noexcept
        : m_exec(&exec), m_passIndex(passIndex) {}

    detail::RgExecutionState* m_exec = nullptr;
    std::uint16_t m_passIndex = kInvalidRgResourceId;
};

// Narrow Transfer recording context. Exposes only declared copy/blit/clear operations using
// pass-local transfer tokens.
class TransferContext {
public:
    TransferContext(const TransferContext&) = delete;
    TransferContext& operator=(const TransferContext&) = delete;

    void copyBuffer(
        RgTransferBuffer src, RgTransferBuffer dst, std::span<const rhi::BufferCopyRegion> regions);
    void copyBufferToImage(
        RgTransferBuffer src,
        RgTransferTexture dst,
        std::span<const rhi::BufferImageCopyRegion> regions);
    void copyImageToBuffer(
        RgTransferTexture src,
        RgTransferBuffer dst,
        std::span<const rhi::BufferImageCopyRegion> regions);
    void copyImage(
        RgTransferTexture src,
        RgTransferTexture dst,
        std::span<const rhi::ImageCopyRegion> regions);
    void blitImage(
        RgTransferTexture src,
        RgTransferTexture dst,
        std::span<const rhi::ImageBlitRegion> regions,
        rhi::Filter filter = rhi::Filter::Linear);
    void
    fillBuffer(RgTransferBuffer dst, std::uint64_t offset, std::uint64_t size, std::uint32_t data);
    void clearColorImage(
        RgTransferTexture dst,
        const rhi::ClearColorValue& color,
        const rhi::SubresourceRange& range);

    [[nodiscard]] rhi::Extent3D textureExtent(RgTransferTexture token);
    [[nodiscard]] std::uint64_t bufferSize(RgTransferBuffer token);

private:
    friend class RenderGraph;
    friend struct detail::RgExecutionState;

    TransferContext(detail::RgExecutionState& exec, std::uint16_t passIndex) noexcept
        : m_exec(&exec), m_passIndex(passIndex) {}

    detail::RgExecutionState* m_exec = nullptr;
    std::uint16_t m_passIndex = kInvalidRgResourceId;
};

} // namespace ar::render
