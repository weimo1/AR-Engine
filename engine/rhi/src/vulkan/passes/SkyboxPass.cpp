#include "Presentation.h"

#include <cstdint>

#include "passes/PassDebugUtils.h"

namespace ar::rhi::detail {

void Presentation::recordSkyboxPass(
    VkCommandBuffer commands,
    VkQueryPool queryPool,
    const Image& output,
    const ViewportResources& viewport,
    const PresentationGraphPlan& plan) const {
    if (m_swapchain.skyboxPipeline == VK_NULL_HANDLE) {
        return;
    }
    const passes::ScopedPassLabel label(commands, "Skybox", {0.22F, 0.62F, 0.92F, 1.0F});
    const auto& slot = viewport.slots[m_frameIndex];
    writeTimestamp(
        commands, queryPool, TimestampSlot::SkyboxBegin, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT);
    recordGraphBarriers(commands, output, &viewport, plan, PresentationPass::Skybox);

    const std::uint32_t frameSlot = static_cast<std::uint32_t>(m_frameIndex);
    passes::FullscreenDrawParams draw{};
    draw.target = slot.hdr.view;
    draw.extent = viewport.extent;
    draw.pipeline = m_swapchain.skyboxPipeline;
    draw.layout = m_heapBinding ? VK_NULL_HANDLE : m_skyboxLayout;
    draw.descriptorSet = m_heapBinding ? VK_NULL_HANDLE : slot.skyboxSet;
    draw.heapBinding = m_heapBinding;
    draw.pushSize = m_heapBinding ? static_cast<std::uint32_t>(sizeof(frameSlot)) : 0u;
    draw.pushData = m_heapBinding ? static_cast<const void*>(&frameSlot) : nullptr;
    // Preserve foreground HDR written by DeferredLightingPass; skybox.frag writes transparent
    // black on foreground pixels and alpha=1 linear radiance where Reverse-Z depth == 0.0.
    draw.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    passes::recordFullscreenTriangle(commands, draw);

    writeTimestamp(
        commands, queryPool, TimestampSlot::SkyboxEnd, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT);
}

} // namespace ar::rhi::detail
