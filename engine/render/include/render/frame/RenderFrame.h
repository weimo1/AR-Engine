#pragma once

#include <expected>
#include <optional>
#include <span>

#include "render/frame/PreparedView.h"
#include "render/frame/ViewPreparation.h"
#include "render/Renderer.h"
#include "render/RenderWorld.h"

namespace ar::render {

// A single submission scope. Renderer and the prepared world must outlive this scope.
// The frame owns the GPU snapshot. Each prepared view owns only its CPU data and graph identity.
class RenderFrame final {
public:
    [[nodiscard]] static std::expected<RenderFrame, core::Error> begin(Renderer& renderer);
    RenderFrame(const RenderFrame&) = delete;
    RenderFrame& operator=(const RenderFrame&) = delete;
    RenderFrame(RenderFrame&& other) noexcept;
    RenderFrame& operator=(RenderFrame&&) = delete;
    ~RenderFrame() noexcept;

    [[nodiscard]] FrameSlotInfo slot() const noexcept {
        return m_slot;
    }
    [[nodiscard]] const WorldFrame* worldFrame() const noexcept {
        return m_worldFrame && active() ? &*m_worldFrame : nullptr;
    }
    [[nodiscard]] std::expected<void, core::Error>
    prepareWorld(RenderWorld& world, const ViewWorkInput& firstView);
    [[nodiscard]] std::expected<PreparedView, core::Error>
    prepareView(const ViewWorkInput& input) const;
    [[nodiscard]] std::expected<void, core::Error>
    resizeProjection(PreparedView& view, const CameraData& camera, rhi::Extent2D extent) const;
    [[nodiscard]] std::expected<RenderPipelineOutputs, core::Error> appendSceneView(
        RenderOutputTarget target,
        const PreparedView& view,
        std::optional<OverlayPassInputs> overlay = std::nullopt);
    [[nodiscard]] std::expected<rhi::SyncPoint, core::Error>
    submit(rhi::Swapchain* swapchain = nullptr, std::span<const rhi::QueueWait> waits = {});
    void cancel() noexcept;

private:
    RenderFrame(Renderer& renderer, rhi::Device& device, FrameSlotInfo slot) noexcept;
    [[nodiscard]] bool active() const noexcept;
    [[nodiscard]] bool owns(const PreparedView& view) const noexcept;
    Renderer* m_renderer;
    rhi::Device* m_device;
    FrameSlotInfo m_slot;
    std::uint32_t m_generation;
    RenderWorld* m_world = nullptr;
    std::optional<WorldFrame> m_worldFrame;
    decltype(PackedLightGpu::bytes) m_lightBytes{};
};

} // namespace ar::render
