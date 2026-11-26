#include "Presentation.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "PresentationUtil.h"
#include "binding/DescriptorHeapTable.h"
#include "rhi/RhiSession.h"

namespace ar::rhi::detail {

using presentation::create;
using presentation::failed;
using presentation::toVkFormat;

// Per-effect pass orchestration after Geometry/GBuffer:
//   DeferredLightingPass (passes/DeferredLightingPass.cpp)
//   -> optional SkyboxPass (passes/SkyboxPass.cpp)
//   -> DisplayPass (passes/DisplayPass.cpp)
void Presentation::recordLighting(
    VkCommandBuffer commands,
    VkQueryPool queryPool,
    const Image& output,
    const ViewportResources& viewport,
    bool editorViewport,
    bool activeSkybox,
    const PresentationGraphPlan& plan,
    DebugViewMode effectiveView) const {
    recordDeferredLightingPass(commands, queryPool, output, viewport, plan);
    if (activeSkybox) {
        recordSkyboxPass(commands, queryPool, output, viewport, plan);
    }
    recordDisplayPass(commands, queryPool, output, viewport, editorViewport, plan, effectiveView);
}

std::expected<void, core::Error> Presentation::createGraphicsPipeline(
    VkFormat format,
    const std::vector<std::uint32_t>& vertexCode,
    const std::vector<std::uint32_t>& fragmentCode,
    VkPipeline& output,
    PipelineKind kind) {
    const bool fullscreen = kind == PipelineKind::DeferredLighting ||
                            kind == PipelineKind::Skybox || kind == PipelineKind::Display;
    const bool geometry = m_staticScene && !fullscreen;
    const bool gbuffer = m_enableGBuffer && !fullscreen;
    struct ShaderModules {
        VkDevice device;
        std::array<VkShaderModule, 2> handles{};
        ~ShaderModules() {
            for (auto handle : handles) {
                if (handle) {
                    vkDestroyShaderModule(device, handle, nullptr);
                }
            }
        }
    } modules{m_device};

    const std::array bytecode{&vertexCode, &fragmentCode};
    const std::array stages{VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT};
    std::array<VkPipelineShaderStageCreateInfo, 2> stageInfos{};
    for (std::size_t i = 0; i < stageInfos.size(); ++i) {
        VkShaderModuleCreateInfo module{};
        module.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        module.codeSize = bytecode[i]->size() * sizeof(std::uint32_t);
        module.pCode = bytecode[i]->data();
        if (auto created = create(
                m_device, modules.handles[i], module, vkCreateShaderModule, "vkCreateShaderModule");
            !created) {
            return created;
        }
        stageInfos[i].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stageInfos[i].stage = stages[i];
        stageInfos[i].module = modules.handles[i];
        stageInfos[i].pName = "main";
    }

    VkPipelineVertexInputStateCreateInfo vertex{};
    vertex.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    const VkVertexInputBindingDescription positions{
        0, 3 * sizeof(float), VK_VERTEX_INPUT_RATE_VERTEX};
    const VkVertexInputAttributeDescription position{0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0};
    const VkVertexInputBindingDescription meshBinding{
        0, sizeof(StaticVertex), VK_VERTEX_INPUT_RATE_VERTEX};
    const std::array meshAttributes{
        VkVertexInputAttributeDescription{
            0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(StaticVertex, position)},
        VkVertexInputAttributeDescription{
            1, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(StaticVertex, uv)},
        VkVertexInputAttributeDescription{
            2, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(StaticVertex, normal)},
        VkVertexInputAttributeDescription{
            3, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(StaticVertex, tangent)}};
    if (m_cullFrames.front() && !fullscreen) {
        vertex.vertexBindingDescriptionCount = 1;
        vertex.pVertexBindingDescriptions = &positions;
        vertex.vertexAttributeDescriptionCount = 1;
        vertex.pVertexAttributeDescriptions = &position;
    }
    if (geometry) {
        vertex.vertexBindingDescriptionCount = 1;
        vertex.pVertexBindingDescriptions = &meshBinding;
        vertex.vertexAttributeDescriptionCount = gbuffer ? 4u : 2u;
        vertex.pVertexAttributeDescriptions = meshAttributes.data();
    }
    VkPipelineInputAssemblyStateCreateInfo assembly{};
    assembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo viewportState{};
    viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    viewportState.viewportCount = 1;
    viewportState.scissorCount = 1;
    constexpr std::array dynamicStates{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamicState{
        VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamicState.dynamicStateCount = static_cast<std::uint32_t>(dynamicStates.size());
    dynamicState.pDynamicStates = dynamicStates.data();
    VkPipelineRasterizationStateCreateInfo raster{};
    raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.lineWidth = 1.0F;
    VkPipelineMultisampleStateCreateInfo multisample{};
    multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState color{};
    color.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                           VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    if (kind == PipelineKind::Skybox) {
        // Premultiplied alpha-over: foreground pixels emit (0,0,0,0) -> dst preserved verbatim;
        // background sky pixels (depth==0) emit (skyRadiance, 1) -> sky replaces background.
        color.blendEnable = VK_TRUE;
        color.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
        color.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        color.colorBlendOp = VK_BLEND_OP_ADD;
        color.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        color.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        color.alphaBlendOp = VK_BLEND_OP_ADD;
    }
    VkPipelineColorBlendStateCreateInfo blend{};
    blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    const std::array colors{color, color, color, color, color};
    blend.attachmentCount = gbuffer ? static_cast<std::uint32_t>(colors.size()) : 1;
    blend.pAttachments = colors.data();
    VkPipelineRenderingCreateInfo rendering{};
    rendering.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    const std::array formats{
        format,
        toVkFormat(m_spec.gbufferFormats[0]),
        toVkFormat(m_spec.gbufferFormats[1]),
        toVkFormat(m_spec.gbufferFormats[2]),
        toVkFormat(m_spec.gbufferFormats[3])};
    rendering.colorAttachmentCount = blend.attachmentCount;
    rendering.pColorAttachmentFormats = formats.data();
    VkPipelineDepthStencilStateCreateInfo depth{
        VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    if (geometry) {
        rendering.depthAttachmentFormat = toVkFormat(m_spec.depthFormat);
        depth.depthTestEnable = VK_TRUE;
        depth.depthWriteEnable = VK_TRUE;
        depth.depthCompareOp = m_spec.depthReverseZ ? VK_COMPARE_OP_GREATER : VK_COMPARE_OP_LESS;
    }
    VkPipelineCreateFlags2CreateInfo flags2{VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO};
    std::array<VkDescriptorSetAndBindingMappingEXT, 2> vertexMappings{};
    std::uint32_t vertexMappingCount = 0;
    VkShaderDescriptorSetAndBindingMappingInfoEXT vertexMappingInfo{
        VK_STRUCTURE_TYPE_SHADER_DESCRIPTOR_SET_AND_BINDING_MAPPING_INFO_EXT};
    std::array<VkDescriptorSetAndBindingMappingEXT, 10> fragmentMappings{};
    std::uint32_t fragmentMappingCount = 0;
    VkShaderDescriptorSetAndBindingMappingInfoEXT fragmentMappingInfo{
        VK_STRUCTURE_TYPE_SHADER_DESCRIPTOR_SET_AND_BINDING_MAPPING_INFO_EXT};
    if (m_heapBinding) {
        const auto& plan = m_heapBinding->plan();
        const auto imageStride = static_cast<std::uint32_t>(plan.imageStride);
        const auto samplerStride = static_cast<std::uint32_t>(plan.samplerStride);
        const auto bufferBase = static_cast<std::uint32_t>(plan.bufferBaseOffset);
        const auto bufferStride = static_cast<std::uint32_t>(plan.bufferStride);
        const auto frameAttachmentStride = kHeapAttachmentSlotsPerFrame * imageStride;

        const auto addConstant = [](VkDescriptorSetAndBindingMappingEXT& dst,
                                    std::uint32_t set,
                                    std::uint32_t binding,
                                    VkSpirvResourceTypeFlagsEXT mask,
                                    std::uint32_t heapOffset,
                                    std::uint32_t arrayStride,
                                    std::uint32_t samplerHeapOffset = 0u) {
            dst = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_AND_BINDING_MAPPING_EXT};
            dst.descriptorSet = set;
            dst.firstBinding = binding;
            dst.bindingCount = 1;
            dst.resourceMask = mask;
            dst.source = VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_CONSTANT_OFFSET_EXT;
            dst.sourceData.constantOffset.heapOffset = heapOffset;
            dst.sourceData.constantOffset.heapArrayStride = arrayStride;
            dst.sourceData.constantOffset.pEmbeddedSampler = nullptr;
            dst.sourceData.constantOffset.samplerHeapOffset = samplerHeapOffset;
            dst.sourceData.constantOffset.samplerHeapArrayStride = 0;
        };

        const auto addPushIndex = [](VkDescriptorSetAndBindingMappingEXT& dst,
                                     std::uint32_t set,
                                     std::uint32_t binding,
                                     VkSpirvResourceTypeFlagsEXT mask,
                                     std::uint32_t heapOffset,
                                     std::uint32_t pushOffset,
                                     std::uint32_t indexStride,
                                     std::uint32_t samplerHeapOffset = 0u) {
            dst = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_AND_BINDING_MAPPING_EXT};
            dst.descriptorSet = set;
            dst.firstBinding = binding;
            dst.bindingCount = 1;
            dst.resourceMask = mask;
            dst.source = VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_PUSH_INDEX_EXT;
            dst.sourceData.pushIndex.heapOffset = heapOffset;
            dst.sourceData.pushIndex.pushOffset = pushOffset;
            dst.sourceData.pushIndex.heapIndexStride = indexStride;
            dst.sourceData.pushIndex.heapArrayStride = 0;
            dst.sourceData.pushIndex.pEmbeddedSampler = nullptr;
            dst.sourceData.pushIndex.useCombinedImageSamplerIndex = VK_FALSE;
            dst.sourceData.pushIndex.samplerHeapOffset = samplerHeapOffset;
            dst.sourceData.pushIndex.samplerPushOffset = pushOffset;
            dst.sourceData.pushIndex.samplerHeapIndexStride = 0;
            dst.sourceData.pushIndex.samplerHeapArrayStride = 0;
        };

        switch (kind) {
        case PipelineKind::DirectGeometry:
            addConstant(
                fragmentMappings[fragmentMappingCount++],
                0u,
                0u,
                VK_SPIRV_RESOURCE_TYPE_SAMPLED_IMAGE_BIT_EXT,
                0u,
                imageStride);
            addConstant(
                fragmentMappings[fragmentMappingCount++],
                0u,
                1u,
                VK_SPIRV_RESOURCE_TYPE_SAMPLER_BIT_EXT,
                0u,
                0u);
            break;
        case PipelineKind::IndirectGeometry:
            addConstant(
                vertexMappings[vertexMappingCount++],
                1u,
                0u,
                VK_SPIRV_RESOURCE_TYPE_READ_ONLY_STORAGE_BUFFER_BIT_EXT,
                bufferBase,
                0u);
            addPushIndex(
                vertexMappings[vertexMappingCount++],
                1u,
                4u,
                VK_SPIRV_RESOURCE_TYPE_UNIFORM_BUFFER_BIT_EXT,
                bufferBase + 6u * bufferStride,
                0u,
                bufferStride);
            addConstant(
                fragmentMappings[fragmentMappingCount++],
                0u,
                0u,
                VK_SPIRV_RESOURCE_TYPE_SAMPLED_IMAGE_BIT_EXT,
                0u,
                imageStride);
            addConstant(
                fragmentMappings[fragmentMappingCount++],
                0u,
                1u,
                VK_SPIRV_RESOURCE_TYPE_SAMPLER_BIT_EXT,
                0u,
                0u);
            addConstant(
                fragmentMappings[fragmentMappingCount++],
                1u,
                1u,
                VK_SPIRV_RESOURCE_TYPE_READ_ONLY_STORAGE_BUFFER_BIT_EXT,
                bufferBase + 1u * bufferStride,
                0u);
            break;
        case PipelineKind::DeferredLighting:
            // Attachment heap layout per frame slot: +0 BaseColor, +1 Normal, +2 Material,
            // +3 EmissiveAo, +4 Depth, +5 Hdr.
            for (std::uint32_t b = 0; b < 3u; ++b) {
                addPushIndex(
                    fragmentMappings[fragmentMappingCount++],
                    0u,
                    b,
                    VK_SPIRV_RESOURCE_TYPE_COMBINED_SAMPLED_IMAGE_BIT_EXT,
                    (kHeapExternalImageBase + b) * imageStride,
                    0u,
                    frameAttachmentStride,
                    1u * samplerStride);
            }
            addPushIndex(
                fragmentMappings[fragmentMappingCount++],
                0u,
                3u,
                VK_SPIRV_RESOURCE_TYPE_COMBINED_SAMPLED_IMAGE_BIT_EXT,
                (kHeapExternalImageBase + 4u) * imageStride,
                0u,
                frameAttachmentStride,
                1u * samplerStride);
            if (m_lighting && m_lighting->environmentLighting) {
                for (std::uint32_t k = 0; k < 3u; ++k) {
                    addConstant(
                        fragmentMappings[fragmentMappingCount++],
                        0u,
                        4u + k,
                        VK_SPIRV_RESOURCE_TYPE_COMBINED_SAMPLED_IMAGE_BIT_EXT,
                        (kHeapEnvironmentImageBase + k) * imageStride,
                        0u,
                        2u * samplerStride);
                }
            }
            if (m_lighting && m_lighting->shadow) {
                addPushIndex(
                    fragmentMappings[fragmentMappingCount++],
                    0u,
                    7u,
                    VK_SPIRV_RESOURCE_TYPE_COMBINED_SAMPLED_IMAGE_BIT_EXT,
                    kHeapShadowImageBase * imageStride,
                    0u,
                    imageStride,
                    3u * samplerStride);
            }
            addPushIndex(
                fragmentMappings[fragmentMappingCount++],
                0u,
                8u,
                VK_SPIRV_RESOURCE_TYPE_UNIFORM_BUFFER_BIT_EXT,
                bufferBase + kHeapLightingBufferBase * bufferStride,
                0u,
                bufferStride);
            addPushIndex(
                fragmentMappings[fragmentMappingCount++],
                0u,
                9u,
                VK_SPIRV_RESOURCE_TYPE_COMBINED_SAMPLED_IMAGE_BIT_EXT,
                (kHeapExternalImageBase + 3u) * imageStride,
                0u,
                frameAttachmentStride,
                1u * samplerStride);
            break;
        case PipelineKind::Skybox:
            // Binding 0=Depth (+4), 1=Skybox cubemap (env base + 3, sampler 2), 2=LightingFrame.
            addPushIndex(
                fragmentMappings[fragmentMappingCount++],
                0u,
                0u,
                VK_SPIRV_RESOURCE_TYPE_COMBINED_SAMPLED_IMAGE_BIT_EXT,
                (kHeapExternalImageBase + 4u) * imageStride,
                0u,
                frameAttachmentStride,
                1u * samplerStride);
            addConstant(
                fragmentMappings[fragmentMappingCount++],
                0u,
                1u,
                VK_SPIRV_RESOURCE_TYPE_COMBINED_SAMPLED_IMAGE_BIT_EXT,
                (kHeapEnvironmentImageBase + 3u) * imageStride,
                0u,
                2u * samplerStride);
            addPushIndex(
                fragmentMappings[fragmentMappingCount++],
                0u,
                2u,
                VK_SPIRV_RESOURCE_TYPE_UNIFORM_BUFFER_BIT_EXT,
                bufferBase + kHeapLightingBufferBase * bufferStride,
                0u,
                bufferStride);
            break;
        case PipelineKind::Display:
            // Binding 0=HDR (+5), 1=BaseColor (+0), 2=Normal (+1), 3=Material (+2), 4=MainDepth
            // (+4), 5=ShadowDepth (or MainDepth +4 fallback), 6=EmissiveAo (+3).
            addPushIndex(
                fragmentMappings[fragmentMappingCount++],
                0u,
                0u,
                VK_SPIRV_RESOURCE_TYPE_COMBINED_SAMPLED_IMAGE_BIT_EXT,
                (kHeapExternalImageBase + 5u) * imageStride,
                20u,
                frameAttachmentStride,
                1u * samplerStride);
            for (std::uint32_t b = 0u; b < 3u; ++b) {
                addPushIndex(
                    fragmentMappings[fragmentMappingCount++],
                    0u,
                    1u + b,
                    VK_SPIRV_RESOURCE_TYPE_COMBINED_SAMPLED_IMAGE_BIT_EXT,
                    (kHeapExternalImageBase + b) * imageStride,
                    20u,
                    frameAttachmentStride,
                    1u * samplerStride);
            }
            addPushIndex(
                fragmentMappings[fragmentMappingCount++],
                0u,
                4u,
                VK_SPIRV_RESOURCE_TYPE_COMBINED_SAMPLED_IMAGE_BIT_EXT,
                (kHeapExternalImageBase + 4u) * imageStride,
                20u,
                frameAttachmentStride,
                1u * samplerStride);
            if (m_lighting && m_lighting->shadow) {
                addPushIndex(
                    fragmentMappings[fragmentMappingCount++],
                    0u,
                    5u,
                    VK_SPIRV_RESOURCE_TYPE_COMBINED_SAMPLED_IMAGE_BIT_EXT,
                    kHeapShadowImageBase * imageStride,
                    20u,
                    imageStride,
                    1u * samplerStride);
            } else {
                addPushIndex(
                    fragmentMappings[fragmentMappingCount++],
                    0u,
                    5u,
                    VK_SPIRV_RESOURCE_TYPE_COMBINED_SAMPLED_IMAGE_BIT_EXT,
                    (kHeapExternalImageBase + 4u) * imageStride,
                    20u,
                    frameAttachmentStride,
                    1u * samplerStride);
            }
            addPushIndex(
                fragmentMappings[fragmentMappingCount++],
                0u,
                6u,
                VK_SPIRV_RESOURCE_TYPE_COMBINED_SAMPLED_IMAGE_BIT_EXT,
                (kHeapExternalImageBase + 3u) * imageStride,
                20u,
                frameAttachmentStride,
                1u * samplerStride);
            break;
        }

        if (vertexMappingCount > 0) {
            vertexMappingInfo.mappingCount = vertexMappingCount;
            vertexMappingInfo.pMappings = vertexMappings.data();
            stageInfos[0].pNext = &vertexMappingInfo;
        }
        if (fragmentMappingCount > 0) {
            fragmentMappingInfo.mappingCount = fragmentMappingCount;
            fragmentMappingInfo.pMappings = fragmentMappings.data();
            stageInfos[1].pNext = &fragmentMappingInfo;
        }

        flags2.flags = VK_PIPELINE_CREATE_2_DESCRIPTOR_HEAP_BIT_EXT;
        flags2.pNext = &rendering;
    }
    VkGraphicsPipelineCreateInfo pipeline{};
    pipeline.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    pipeline.pNext =
        m_heapBinding ? static_cast<const void*>(&flags2) : static_cast<const void*>(&rendering);
    pipeline.stageCount = static_cast<std::uint32_t>(stageInfos.size());
    pipeline.pStages = stageInfos.data();
    pipeline.pVertexInputState = &vertex;
    pipeline.pInputAssemblyState = &assembly;
    pipeline.pViewportState = &viewportState;
    pipeline.pRasterizationState = &raster;
    pipeline.pMultisampleState = &multisample;
    pipeline.pColorBlendState = &blend;
    pipeline.pDynamicState = &dynamicState;
    if (geometry) {
        pipeline.pDepthStencilState = &depth;
    }
    pipeline.layout =
        m_heapBinding ? VK_NULL_HANDLE
        : kind == PipelineKind::Display
            ? m_displayLayout
            : (kind == PipelineKind::DeferredLighting
                   ? m_lightingLayout
                   : (kind == PipelineKind::Skybox ? m_skyboxLayout : m_pipelineLayout));
    const VkResult result =
        vkCreateGraphicsPipelines(m_device, VK_NULL_HANDLE, 1, &pipeline, nullptr, &output);
    if (result != VK_SUCCESS) {
        return std::unexpected(failed("vkCreateGraphicsPipelines", result));
    }
    return {};
}

} // namespace ar::rhi::detail
