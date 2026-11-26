#include "Presentation.h"

#include "passes/PassDebugUtils.h"

namespace ar::rhi::detail {

void Presentation::recordOverlayPass(
    Frame& frame,
    const Image& image,
    const ViewportResources* viewport,
    bool editorViewport,
    const PresentationGraphPlan* plan,
    const OverlayDrawList* overlay) const {
    if (!m_overlay) {
        return;
    }
    VkCommandBuffer commands = frame.commands;
    const passes::ScopedPassLabel label(commands, "Overlay", {0.30F, 0.78F, 0.72F, 1.0F});
    frame.timestampPassMask |= kPassOverlay;
    writeTimestamp(
        commands,
        frame.queryPool,
        TimestampSlot::OverlayBegin,
        VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT);
    if (plan) {
        recordGraphBarriers(commands, image, viewport, *plan, PresentationPass::Overlay);
    }
    const bool srgb = isSrgbFormat(m_swapchain.format);
    m_overlay->record(
        commands, image.view, m_swapchain.extent, srgb, editorViewport, m_frameIndex, overlay);
    writeTimestamp(
        commands,
        frame.queryPool,
        TimestampSlot::OverlayEnd,
        VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT);
}

} // namespace ar::rhi::detail
