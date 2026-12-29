#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <span>

#include "InstanceGpu.h"
#include "MaterialGpu.h"
#include "render/RenderPipeline.h"
#include "rhi/GpuTimings.h"
#include "rhi/Queue.h"

namespace ar::rhi {
class Swapchain;
} // namespace ar::rhi

namespace ar::render {

struct FrameSlotInfo {
    std::uint64_t frameIndex = 0u;
    std::uint32_t slotIndex = 0u;
};

// Device is borrowed and must outlive this object. Close Renderer before closing Device.
class Renderer {
public:
    // Empty directory permits custom Graph passes preparing their own SPIR-V; built-in
    // renderView/renderOverlay still require prepareOutput and a loaded manifest.
    static std::expected<std::unique_ptr<Renderer>, core::Error>
    create(rhi::Device& device, const std::filesystem::path& shaderDirectory);
    ~Renderer();
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;

    // Cold preparation outside an active frame. Format-independent passes and shared samplers are
    // prepared once; only Display/Overlay PSOs are cached per output format.
    [[nodiscard]] std::expected<void, core::Error> prepareOutput(rhi::Format format);
    // Manual lifecycle for standalone graphs. RenderFrame owns its own submit/cancel rights.
    [[nodiscard]] std::expected<FrameSlotInfo, core::Error> prepareFrame();
    [[nodiscard]] std::optional<FrameSlotInfo> activeFrameSlot() const noexcept;

    // Extension point for resource imports and custom passes; valid until next prepareFrame.
    [[nodiscard]] RenderGraph& graph() noexcept;

    // Uploads camera data into the current safe frame slot; returned Graph handle is frame-local.
    [[nodiscard]] std::expected<RgBuffer, core::Error> prepareViewFrame(const ViewDesc& view);

    [[nodiscard]] std::expected<RenderPipelineOutputs, core::Error> renderView(
        const ViewDesc& view,
        RenderPipelineInputs inputs,
        std::span<const gpu::InstanceGpu> cpuInstances = {},
        std::span<const std::uint64_t> cpuObjectIds = {},
        std::span<const gpu::MaterialGpu> cpuMaterials = {});

    // Overlay-only composite into `target` (for EditorViewport Swapchain composition and 0x0
    // collapsed viewports where no 3D scene pass executes).
    [[nodiscard]] std::expected<RgTexture, core::Error>
    renderOverlay(const RenderOutputTarget& target, const OverlayPassInputs& overlay);

    [[nodiscard]] std::expected<rhi::SyncPoint, core::Error>
    endFrame(rhi::Swapchain* swapchain = nullptr, std::span<const rhi::QueueWait> waits = {});
    void cancelFrame() noexcept;

    [[nodiscard]] const rhi::GpuTimingFrame& lastGpuTimings() const noexcept;
    [[nodiscard]] const rhi::GpuTimingFrame& harvestGpuTimings();
    [[nodiscard]] const OitSupport& oitSupport() const noexcept;
    [[nodiscard]] const GtaoDepthComputeSupport& gtaoDepthComputeSupport() const noexcept;
    [[nodiscard]] const GtaoComputeSupport& gtaoComputeSupport() const noexcept;
    [[nodiscard]] const GtaoComputeSupport& gtaoTemporalSupport() const noexcept;
    [[nodiscard]] const MotionVectorSupport& motionVectorSupport() const noexcept;
    [[nodiscard]] const TaaSupport& taaSupport() const noexcept;
    [[nodiscard]] const SharpenSupport& sharpenSupport() const noexcept;
    [[nodiscard]] const HzbSupport& hzbSupport() const noexcept;

    // Destroys cross-frame history owned by `key`. When called outside an active frame (or for a
    // view not participating in the active frame), physical images are retired immediately. When
    // called while `key` is referenced by the active frame's graph, destruction is safely deferred
    // until that frame commits or cancels so in-flight Graph handles remain valid.
    void destroyViewHistory(ViewHistoryKey key) noexcept;
    [[nodiscard]] ViewHistoryStats viewHistoryStats(ViewHistoryKey key) const noexcept;
    [[nodiscard]] std::size_t activeViewHistoryCount() const noexcept;
    [[nodiscard]] std::uint64_t totalViewHistoryVramBytes() const noexcept;
    [[nodiscard]] std::uint64_t totalOcclusionHistoryVramBytes() const noexcept;
    [[nodiscard]] std::uint64_t totalShadowRangeHistoryVramBytes() const noexcept;
    [[nodiscard]] std::uint64_t totalTemporalObjectHistoryCopies() const noexcept;

    [[nodiscard]] std::expected<void, core::Error> close();

private:
    friend class RenderFrame;
    [[nodiscard]] std::expected<rhi::SyncPoint, core::Error>
    finishFrame(rhi::Swapchain* swapchain, std::span<const rhi::QueueWait> waits);
    void discardFrame() noexcept;
    struct Impl;
    explicit Renderer(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> m_impl;
};

} // namespace ar::render
