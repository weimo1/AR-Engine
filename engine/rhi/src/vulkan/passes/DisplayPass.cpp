#include "Presentation.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "passes/PassDebugUtils.h"

namespace ar::rhi::detail {

void Presentation::recordDisplayPass(
    VkCommandBuffer commands,
    VkQueryPool queryPool,
    const Image& output,
    const ViewportResources& viewport,
    bool editorViewport,
    const PresentationGraphPlan& plan,
    DebugViewMode effectiveView) const {
    const passes::ScopedPassLabel label(commands, "Display", {0.72F, 0.34F, 0.78F, 1.0F});
    const auto& slot = viewport.slots[m_frameIndex];
    writeTimestamp(
        commands, queryPool, TimestampSlot::DisplayBegin, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT);
    recordGraphBarriers(commands, output, &viewport, plan, PresentationPass::Display);

    const VkImageView displayTargetView = editorViewport ? slot.viewportColor.view : output.view;
    const VkPipeline displayPipeline = (editorViewport && m_swapchain.viewportDisplayPipeline)
                                           ? m_swapchain.viewportDisplayPipeline
                                           : m_swapchain.displayPipeline;
    const VkFormat displayTargetFormat =
        editorViewport ? viewport.viewportColorFormat : m_swapchain.format;
    const bool srgb = isSrgbFormat(displayTargetFormat);
    const DisplayPushData display = m_spec.buildDisplayPush(
        DisplayPushParams{
            m_spec.displayExposureEV,
            srgb,
            effectiveView,
            m_frameView.nearPlane,
            m_frameView.farPlane});

    struct DisplayHeapPush {
        std::array<std::byte, 20> payload{};
        std::uint32_t frameSlot = 0u;
    };
    static_assert(sizeof(DisplayHeapPush) == 24u);
    DisplayHeapPush displayPush{};
    std::memcpy(displayPush.payload.data(), display.bytes.data(), display.size);
    displayPush.frameSlot = static_cast<std::uint32_t>(m_frameIndex);

    passes::FullscreenDrawParams draw{};
    draw.target = displayTargetView;
    draw.extent = viewport.extent;
    draw.pipeline = displayPipeline;
    draw.layout = m_heapBinding ? VK_NULL_HANDLE : m_displayLayout;
    draw.descriptorSet = m_heapBinding ? VK_NULL_HANDLE : slot.displaySet;
    draw.heapBinding = m_heapBinding;
    draw.pushSize = m_heapBinding ? static_cast<std::uint32_t>(sizeof(displayPush)) : display.size;
    draw.pushData = m_heapBinding ? static_cast<const void*>(&displayPush)
                                  : static_cast<const void*>(display.bytes.data());
    draw.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    passes::recordFullscreenTriangle(commands, draw);

    writeTimestamp(
        commands, queryPool, TimestampSlot::DisplayEnd, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT);
}

} // namespace ar::rhi::detail
