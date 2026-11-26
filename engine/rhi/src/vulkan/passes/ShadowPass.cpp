#include "Presentation.h"

#include <cstddef>
#include <cstdint>
#include <vector>

#include "PresentationUtil.h"
#include "binding/DescriptorHeapTable.h"
#include "passes/PassDebugUtils.h"
#include "rhi/RhiSession.h"

namespace ar::rhi::detail {

using presentation::create;
using presentation::failed;

std::expected<void, core::Error> Presentation::writeShadowHeapDescriptors() {
    if (!m_heapBinding || !m_lighting || !m_lighting->shadow) {
        return {};
    }
    for (std::uint32_t frame = 0; frame < kHeapShadowImageCount; ++frame) {
        VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        view.image = m_shadowDepth[frame].image;
        view.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view.format = VK_FORMAT_D32_SFLOAT;
        view.components = {
            VK_COMPONENT_SWIZZLE_IDENTITY,
            VK_COMPONENT_SWIZZLE_IDENTITY,
            VK_COMPONENT_SWIZZLE_IDENTITY,
            VK_COMPONENT_SWIZZLE_IDENTITY};
        view.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
        if (auto written =
                m_heapBinding->writeExternalImageSlot(kHeapShadowImageBase + frame, view);
            !written) {
            return written;
        }
    }
    return {};
}

void Presentation::resetShadowHeapDescriptors() noexcept {
    if (!m_heapBinding) {
        return;
    }
    for (std::uint32_t frame = 0; frame < kHeapShadowImageCount; ++frame) {
        static_cast<void>(
            m_heapBinding->resetExternalImageSlotToDefault(kHeapShadowImageBase + frame));
    }
}

std::expected<void, core::Error> Presentation::createShadowPipeline(
    bool indirect,
    const std::vector<std::uint32_t>& vertexCode,
    VkPipelineLayout layout,
    VkPipeline& output) {
    struct ShaderModule {
        VkDevice device;
        VkShaderModule handle = VK_NULL_HANDLE;
        ~ShaderModule() {
            if (handle) {
                vkDestroyShaderModule(device, handle, nullptr);
            }
        }
    } module{m_device};

    VkShaderModuleCreateInfo moduleInfo{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    moduleInfo.codeSize = vertexCode.size() * sizeof(std::uint32_t);
    moduleInfo.pCode = vertexCode.data();
    if (auto created = create(
            m_device, module.handle, moduleInfo, vkCreateShaderModule, "shadow shader module");
        !created) {
        return created;
    }

    VkPipelineShaderStageCreateInfo stageInfo{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    stageInfo.stage = VK_SHADER_STAGE_VERTEX_BIT;
    stageInfo.module = module.handle;
    stageInfo.pName = "main";

    VkDescriptorSetAndBindingMappingEXT indirectMapping{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_AND_BINDING_MAPPING_EXT};
    VkShaderDescriptorSetAndBindingMappingInfoEXT mappingInfo{
        VK_STRUCTURE_TYPE_SHADER_DESCRIPTOR_SET_AND_BINDING_MAPPING_INFO_EXT};
    VkPipelineCreateFlags2CreateInfo flags2{VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO};

    const VkVertexInputBindingDescription binding{
        0, sizeof(StaticVertex), VK_VERTEX_INPUT_RATE_VERTEX};
    const VkVertexInputAttributeDescription position{
        0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(StaticVertex, position)};
    VkPipelineVertexInputStateCreateInfo vertex{
        VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vertex.vertexBindingDescriptionCount = 1;
    vertex.pVertexBindingDescriptions = &binding;
    vertex.vertexAttributeDescriptionCount = 1;
    vertex.pVertexAttributeDescriptions = &position;

    VkPipelineInputAssemblyStateCreateInfo assembly{
        VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    const std::uint32_t resolution = m_lighting->shadow->resolution;
    const float extent = static_cast<float>(resolution);
    const VkViewport viewport{0.F, 0.F, extent, extent, 0.F, 1.F};
    const VkRect2D scissor{{0, 0}, {resolution, resolution}};
    VkPipelineViewportStateCreateInfo viewportState{
        VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewportState.viewportCount = 1;
    viewportState.pViewports = &viewport;
    viewportState.scissorCount = 1;
    viewportState.pScissors = &scissor;

    VkPipelineRasterizationStateCreateInfo raster{
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.depthBiasEnable = VK_TRUE;
    raster.depthBiasConstantFactor = 1.5F;
    raster.depthBiasClamp = 0.0F;
    raster.depthBiasSlopeFactor = 2.0F;
    raster.lineWidth = 1.0F;

    VkPipelineMultisampleStateCreateInfo multisample{
        VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    VkPipelineDepthStencilStateCreateInfo depth{
        VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    depth.depthTestEnable = VK_TRUE;
    depth.depthWriteEnable = VK_TRUE;
    depth.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;

    VkPipelineColorBlendStateCreateInfo blend{
        VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blend.attachmentCount = 0;
    blend.pAttachments = nullptr;

    VkPipelineRenderingCreateInfo rendering{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    rendering.colorAttachmentCount = 0;
    rendering.pColorAttachmentFormats = nullptr;
    rendering.depthAttachmentFormat = VK_FORMAT_D32_SFLOAT;

    if (m_heapBinding) {
        if (indirect) {
            const auto& plan = m_heapBinding->plan();
            indirectMapping.descriptorSet = 0u;
            indirectMapping.firstBinding = 0u;
            indirectMapping.bindingCount = 1u;
            indirectMapping.resourceMask = VK_SPIRV_RESOURCE_TYPE_READ_ONLY_STORAGE_BUFFER_BIT_EXT;
            indirectMapping.source = VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_CONSTANT_OFFSET_EXT;
            indirectMapping.sourceData.constantOffset.heapOffset =
                static_cast<std::uint32_t>(plan.bufferBaseOffset);
            indirectMapping.sourceData.constantOffset.heapArrayStride = 0u;
            mappingInfo.mappingCount = 1u;
            mappingInfo.pMappings = &indirectMapping;
            stageInfo.pNext = &mappingInfo;
        }
        flags2.flags = VK_PIPELINE_CREATE_2_DESCRIPTOR_HEAP_BIT_EXT;
        flags2.pNext = &rendering;
    }

    VkGraphicsPipelineCreateInfo pipeline{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    pipeline.pNext =
        m_heapBinding ? static_cast<const void*>(&flags2) : static_cast<const void*>(&rendering);
    pipeline.stageCount = 1u;
    pipeline.pStages = &stageInfo;
    pipeline.pVertexInputState = &vertex;
    pipeline.pInputAssemblyState = &assembly;
    pipeline.pViewportState = &viewportState;
    pipeline.pRasterizationState = &raster;
    pipeline.pMultisampleState = &multisample;
    pipeline.pDepthStencilState = &depth;
    pipeline.pColorBlendState = &blend;
    pipeline.layout = m_heapBinding ? VK_NULL_HANDLE : layout;
    const VkResult result =
        vkCreateGraphicsPipelines(m_device, VK_NULL_HANDLE, 1, &pipeline, nullptr, &output);
    if (result != VK_SUCCESS) {
        return std::unexpected(failed("vkCreateGraphicsPipelines(shadow)", result));
    }
    return {};
}

void Presentation::recordShadow(
    VkCommandBuffer commands,
    VkQueryPool queryPool,
    const Image& output,
    const ViewportResources* viewport,
    const PresentationGraphPlan& plan) const {
    const passes::ScopedPassLabel label(commands, "Shadow", {0.42F, 0.36F, 0.62F, 1.0F});
    writeTimestamp(
        commands, queryPool, TimestampSlot::ShadowBegin, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT);
    recordGraphBarriers(commands, output, viewport, plan, PresentationPass::Shadow);

    const std::uint32_t resolution = m_lighting->shadow->resolution;
    VkRenderingAttachmentInfo depthAttachment{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    depthAttachment.imageView = m_shadowDepth[m_frameIndex].view;
    depthAttachment.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
    depthAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    depthAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    depthAttachment.clearValue.depthStencil = {1.0F, 0};

    VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
    rendering.renderArea = {{0, 0}, {resolution, resolution}};
    rendering.layerCount = 1u;
    rendering.colorAttachmentCount = 0u;
    rendering.pColorAttachments = nullptr;
    rendering.pDepthAttachment = &depthAttachment;

    vkCmdBeginRendering(commands, &rendering);
    const bool indirect = m_staticScene && m_staticScene->indirectEnabled();
    const VkPipeline pipeline = indirect ? m_indirectShadowPipeline : m_directShadowPipeline;
    const VkPipelineLayout layout = indirect ? m_indirectShadowLayout : m_directShadowLayout;
    if (pipeline && m_staticScene) {
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        m_staticScene->recordShadow(commands, layout, m_lightingState.lightViewProj, m_frameIndex);
    }
    vkCmdEndRendering(commands);
    writeTimestamp(
        commands, queryPool, TimestampSlot::ShadowEnd, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT);
}

} // namespace ar::rhi::detail
