#pragma once

#include <array>
#include <cstdint>

#include <volk.h>

#include "binding/DescriptorHeapTable.h"

namespace ar::rhi::detail::passes {

// RAII RenderDoc / VK_EXT_debug_utils command-buffer region label. Safe no-op when debug utils
// entry points are not loaded (e.g. non-validation Release runs without RenderDoc).
class ScopedPassLabel {
public:
    ScopedPassLabel(
        VkCommandBuffer commands,
        const char* name,
        std::array<float, 4> color = {0.25F, 0.55F, 0.85F, 1.0F}) noexcept
        : m_commands(commands),
          m_active(
              commands != VK_NULL_HANDLE && name != nullptr &&
              vkCmdBeginDebugUtilsLabelEXT != nullptr && vkCmdEndDebugUtilsLabelEXT != nullptr) {
        if (m_active) {
            VkDebugUtilsLabelEXT label{VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT};
            label.pLabelName = name;
            label.color[0] = color[0];
            label.color[1] = color[1];
            label.color[2] = color[2];
            label.color[3] = color[3];
            vkCmdBeginDebugUtilsLabelEXT(m_commands, &label);
        }
    }

    ~ScopedPassLabel() noexcept {
        if (m_active) {
            vkCmdEndDebugUtilsLabelEXT(m_commands);
        }
    }

    ScopedPassLabel(const ScopedPassLabel&) = delete;
    ScopedPassLabel& operator=(const ScopedPassLabel&) = delete;

private:
    VkCommandBuffer m_commands = VK_NULL_HANDLE;
    bool m_active = false;
};

struct FullscreenDrawParams {
    VkImageView target = VK_NULL_HANDLE;
    VkExtent2D extent{};
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkDescriptorSet descriptorSet = VK_NULL_HANDLE;
    const DescriptorHeapTable* heapBinding = nullptr;
    std::uint32_t pushSize = 0u;
    const void* pushData = nullptr;
    VkAttachmentLoadOp loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
};

inline void
recordFullscreenTriangle(VkCommandBuffer commands, const FullscreenDrawParams& params) noexcept {
    VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    color.imageView = params.target;
    color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    color.loadOp = params.loadOp;
    color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;

    VkRenderingInfo render{VK_STRUCTURE_TYPE_RENDERING_INFO};
    render.renderArea.extent = params.extent;
    render.layerCount = 1u;
    render.colorAttachmentCount = 1u;
    render.pColorAttachments = &color;

    vkCmdBeginRendering(commands, &render);
    vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, params.pipeline);
    const VkViewport vp{
        0.F,
        0.F,
        static_cast<float>(params.extent.width),
        static_cast<float>(params.extent.height),
        0.F,
        1.F};
    const VkRect2D scissor{{0, 0}, params.extent};
    vkCmdSetViewport(commands, 0u, 1u, &vp);
    vkCmdSetScissor(commands, 0u, 1u, &scissor);
    if (params.heapBinding != nullptr) {
        VkPushDataInfoEXT pushInfo{VK_STRUCTURE_TYPE_PUSH_DATA_INFO_EXT};
        pushInfo.offset = 0u;
        pushInfo.data = {params.pushData, params.pushSize};
        params.heapBinding->dispatch().cmdPushData(commands, &pushInfo);
    } else {
        vkCmdBindDescriptorSets(
            commands,
            VK_PIPELINE_BIND_POINT_GRAPHICS,
            params.layout,
            0u,
            1u,
            &params.descriptorSet,
            0u,
            nullptr);
        if (params.pushSize > 0u && params.pushData != nullptr) {
            vkCmdPushConstants(
                commands,
                params.layout,
                VK_SHADER_STAGE_FRAGMENT_BIT,
                0u,
                params.pushSize,
                params.pushData);
        }
    }
    vkCmdDraw(commands, 3u, 1u, 0u, 0u);
    vkCmdEndRendering(commands);
}

} // namespace ar::rhi::detail::passes
