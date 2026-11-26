#include "Presentation.h"

#include <array>
#include <cstddef>

#include "passes/PassDebugUtils.h"
#include "resources/DeviceResources.h"

namespace ar::rhi::detail {

void Presentation::recordGeometryPass(
    Frame& frame,
    const Image& image,
    const ViewportResources* viewport,
    VkExtent2D sceneExtent,
    float inverseAspect,
    bool capture,
    const PresentationGraphPlan* plan,
    VkDependencyInfo& outputDependency) const {
    VkCommandBuffer commands = frame.commands;
    if (plan) {
        recordGraphBarriers(commands, image, viewport, *plan, PresentationPass::Geometry);
        outputDependency.imageMemoryBarrierCount = 0u;
        outputDependency.pImageMemoryBarriers = nullptr;
    } else {
        vkCmdPipelineBarrier2(commands, &outputDependency);
    }

    VkRenderingAttachmentInfo color{};
    color.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    color.imageView = image.view;
    color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    color.clearValue.color = {
        {m_spec.clearColor[0], m_spec.clearColor[1], m_spec.clearColor[2], m_spec.clearColor[3]}};

    VkRenderingInfo rendering{};
    rendering.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    rendering.renderArea.extent = sceneExtent;
    rendering.layerCount = 1u;
    rendering.colorAttachmentCount = 1u;
    std::array<VkRenderingAttachmentInfo, 5> colors{};
    colors[0] = color;
    if (m_lighting) {
        colors[0].imageView = VK_NULL_HANDLE;
    }
    rendering.pColorAttachments = colors.data();
    if (m_enableGBuffer && viewport) {
        const auto& attachments = viewport->slots[m_frameIndex].gbuffer;
        for (std::size_t index = 0u; index < attachments.size(); ++index) {
            auto& target = colors[index + 1u];
            target = color;
            target.imageView = attachments[index].view;
            if (index == 3u) {
                target.clearValue.color = {{0.F, 0.F, 0.F, 1.F}};
            } else {
                target.clearValue = {};
            }
        }
        rendering.colorAttachmentCount = static_cast<std::uint32_t>(colors.size());
    }

    VkRenderingAttachmentInfo depthAttachment{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    if (m_staticScene && viewport) {
        const auto& depth = viewport->slots[m_frameIndex].depth;
        if (!plan) {
            VkImageMemoryBarrier2 transition{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            transition.srcStageMask = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                                      VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
            transition.srcAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            transition.dstStageMask = transition.srcStageMask;
            transition.dstAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                       VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            transition.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            transition.newLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
            transition.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            transition.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            transition.image = depth.image;
            transition.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0u, 1u, 0u, 1u};
            VkDependencyInfo depthDependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            depthDependency.imageMemoryBarrierCount = 1u;
            depthDependency.pImageMemoryBarriers = &transition;
            vkCmdPipelineBarrier2(commands, &depthDependency);
        }
        depthAttachment.imageView = depth.view;
        depthAttachment.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        depthAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        depthAttachment.storeOp =
            m_enableGBuffer ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
        depthAttachment.clearValue.depthStencil = {m_spec.depthClear, 0u};
        rendering.pDepthAttachment = &depthAttachment;
    }

    const auto* cull = m_cullFrames[m_frameIndex];
    const bool gpuCullActive =
        (cull != nullptr) || (m_staticScene && plan && m_staticScene->gpuCullEnabled());
    if (gpuCullActive) {
        const passes::ScopedPassLabel cullLabel(commands, "GpuCull", {0.72F, 0.52F, 0.18F, 1.0F});
        frame.timestampPassMask |= kPassCull;
        writeTimestamp(
            commands,
            frame.queryPool,
            TimestampSlot::CullBegin,
            VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT);
        if (cull) {
            cull->recordCull(commands, m_cullObjects, true);
        }
        if (m_staticScene && plan && m_staticScene->gpuCullEnabled()) {
            m_staticScene->cull(commands, m_frameIndex, *plan);
        }
        writeTimestamp(
            commands,
            frame.queryPool,
            TimestampSlot::CullEnd,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT);
    }

    {
        const passes::ScopedPassLabel geomLabel(
            commands, m_enableGBuffer ? "GBuffer" : "Geometry", {0.20F, 0.56F, 0.36F, 1.0F});
        writeTimestamp(
            commands,
            frame.queryPool,
            TimestampSlot::GeometryBegin,
            VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT);
        vkCmdBeginRendering(commands, &rendering);
        if (m_swapchain.pipeline) {
            vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, m_swapchain.pipeline);
            const float h = static_cast<float>(sceneExtent.height);
            const VkViewport vp{
                0.F,
                m_enableGBuffer ? h : 0.F,
                static_cast<float>(sceneExtent.width),
                m_enableGBuffer ? -h : h,
                0.F,
                1.F};
            const VkRect2D scissor{{0, 0}, sceneExtent};
            vkCmdSetViewport(commands, 0u, 1u, &vp);
            vkCmdSetScissor(commands, 0u, 1u, &scissor);
            if (m_bindingSet) {
                vkCmdBindDescriptorSets(
                    commands,
                    VK_PIPELINE_BIND_POINT_GRAPHICS,
                    m_pipelineLayout,
                    0u,
                    1u,
                    &m_bindingSet,
                    0u,
                    nullptr);
            }
            if (cull) {
                cull->drawCull(commands);
            } else if (m_staticScene) {
                m_staticScene->record(
                    commands, m_pipelineLayout, m_frameView, inverseAspect, m_frameIndex);
            } else {
                vkCmdDraw(commands, 3u, 1u, 0u, 0u);
            }
        }
        vkCmdEndRendering(commands);
        writeTimestamp(
            commands,
            frame.queryPool,
            TimestampSlot::GeometryEnd,
            VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT);
    }

    if (m_staticScene && plan && m_staticScene->gpuCullEnabled() &&
        (capture || m_staticScene->readIndirectCountsEnabled())) {
        m_staticScene->indirectReadback(commands, m_frameIndex, *plan);
    }
}

} // namespace ar::rhi::detail
