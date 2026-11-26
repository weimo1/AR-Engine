#include "Presentation.h"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>

#include "PresentationUtil.h"
#include "binding/DescriptorHeapTable.h"
#include "passes/PassDebugUtils.h"
#include "rhi/RhiSession.h"

namespace ar::rhi::detail {

using presentation::create;
using presentation::makeShadowCompareSamplerInfo;
using presentation::toVkFormat;

std::expected<void, core::Error> Presentation::createLightingLayout() {
    static_assert(sizeof(LightingFrameGpu) == 256);
    static_assert(offsetof(LightingFrameGpu, inverseProjection) == 0);
    static_assert(offsetof(LightingFrameGpu, viewToWorld) == 64);
    static_assert(offsetof(LightingFrameGpu, lightViewProj) == 128);
    static_assert(offsetof(LightingFrameGpu, lightDirView) == 192);
    static_assert(offsetof(LightingFrameGpu, lightColor) == 208);
    static_assert(offsetof(LightingFrameGpu, shadowParams) == 224);
    static_assert(offsetof(LightingFrameGpu, skyParams) == 240);

    VkSamplerCreateInfo sampler{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sampler.magFilter = VK_FILTER_NEAREST;
    sampler.minFilter = VK_FILTER_NEAREST;
    sampler.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (auto created =
            create(m_device, m_lightingSampler, sampler, vkCreateSampler, "lighting sampler");
        !created) {
        return created;
    }
    if (m_lighting->environmentLighting) {
        sampler.magFilter = VK_FILTER_LINEAR;
        sampler.minFilter = VK_FILTER_LINEAR;
        sampler.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
        sampler.maxLod = VK_LOD_CLAMP_NONE;
        if (auto created = create(
                m_device, m_environmentSampler, sampler, vkCreateSampler, "environment sampler");
            !created) {
            return created;
        }
    }
    if (m_lighting->shadow) {
        const VkSamplerCreateInfo shadowSampler = makeShadowCompareSamplerInfo(m_physical);
        if (auto created =
                create(m_device, m_shadowSampler, shadowSampler, vkCreateSampler, "shadow sampler");
            !created) {
            return created;
        }
    }

    std::array<VkDescriptorSetLayoutBinding, 10> bindings{};
    std::uint32_t bindingCount = 0;
    for (std::uint32_t i = 0; i < 4u; ++i) {
        bindings[bindingCount++] = {
            i,
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            1,
            VK_SHADER_STAGE_FRAGMENT_BIT,
            &m_lightingSampler};
    }
    if (m_lighting->environmentLighting) {
        for (std::uint32_t i = 0; i < 3u; ++i) {
            bindings[bindingCount++] = {
                4u + i,
                VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                1,
                VK_SHADER_STAGE_FRAGMENT_BIT,
                &m_environmentSampler};
        }
    }
    if (m_lighting->shadow) {
        bindings[bindingCount++] = {
            7u,
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            1,
            VK_SHADER_STAGE_FRAGMENT_BIT,
            &m_shadowSampler};
    }
    bindings[bindingCount++] = {
        8u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    bindings[bindingCount++] = {
        9u,
        VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        1,
        VK_SHADER_STAGE_FRAGMENT_BIT,
        &m_lightingSampler};

    VkDescriptorSetLayoutCreateInfo set{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    set.bindingCount = bindingCount;
    set.pBindings = bindings.data();
    if (auto created = create(
            m_device,
            m_lightingSetLayout,
            set,
            vkCreateDescriptorSetLayout,
            "lighting descriptor layout");
        !created) {
        return created;
    }
    VkPipelineLayoutCreateInfo lightingLayout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    lightingLayout.setLayoutCount = 1;
    lightingLayout.pSetLayouts = &m_lightingSetLayout;
    if (auto created = create(
            m_device,
            m_lightingLayout,
            lightingLayout,
            vkCreatePipelineLayout,
            "lighting pipeline layout");
        !created) {
        return created;
    }

    if (!m_lighting->skyboxFragment.empty()) {
        const std::array<VkDescriptorSetLayoutBinding, 3> skyboxBindings{{
            {0u,
             VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
             1u,
             VK_SHADER_STAGE_FRAGMENT_BIT,
             &m_lightingSampler},
            {1u,
             VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
             1u,
             VK_SHADER_STAGE_FRAGMENT_BIT,
             &m_environmentSampler},
            {2u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        }};
        VkDescriptorSetLayoutCreateInfo skySet{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        skySet.bindingCount = static_cast<std::uint32_t>(skyboxBindings.size());
        skySet.pBindings = skyboxBindings.data();
        if (auto created = create(
                m_device,
                m_skyboxSetLayout,
                skySet,
                vkCreateDescriptorSetLayout,
                "skybox descriptor layout");
            !created) {
            return created;
        }
        VkPipelineLayoutCreateInfo skyLayout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        skyLayout.setLayoutCount = 1u;
        skyLayout.pSetLayouts = &m_skyboxSetLayout;
        if (auto created = create(
                m_device,
                m_skyboxLayout,
                skyLayout,
                vkCreatePipelineLayout,
                "skybox pipeline layout");
            !created) {
            return created;
        }
    }

    std::array<VkDescriptorSetLayoutBinding, 7> displayBindings{};
    for (std::uint32_t i = 0; i < displayBindings.size(); ++i) {
        displayBindings[i] = {
            i,
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            1,
            VK_SHADER_STAGE_FRAGMENT_BIT,
            &m_lightingSampler};
    }
    VkDescriptorSetLayoutCreateInfo displaySet{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    displaySet.bindingCount = static_cast<std::uint32_t>(displayBindings.size());
    displaySet.pBindings = displayBindings.data();
    if (auto created = create(
            m_device,
            m_displaySetLayout,
            displaySet,
            vkCreateDescriptorSetLayout,
            "display descriptor layout");
        !created) {
        return created;
    }
    const VkPushConstantRange displayPush{
        VK_SHADER_STAGE_FRAGMENT_BIT,
        0,
        static_cast<std::uint32_t>(sizeof(DisplayPushData::bytes))};
    VkPipelineLayoutCreateInfo displayLayout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    displayLayout.setLayoutCount = 1;
    displayLayout.pSetLayouts = &m_displaySetLayout;
    displayLayout.pushConstantRangeCount = 1;
    displayLayout.pPushConstantRanges = &displayPush;
    return create(
        m_device,
        m_displayLayout,
        displayLayout,
        vkCreatePipelineLayout,
        "display pipeline layout");
}

std::expected<void, core::Error> Presentation::createPersistentLightingResources() {
    const LightingFrameGpu initialFrame{};
    for (std::uint32_t frame = 0; frame < kHeapLightingBufferCount; ++frame) {
        auto ubo = m_staticScene->createUniformBuffer(sizeof(LightingFrameGpu));
        if (!ubo) {
            return std::unexpected(std::move(ubo.error()));
        }
        m_lightingFrames[frame] = *ubo;
        if (auto written = m_staticScene->writeUniformBuffer(
                m_lightingFrames[frame], std::as_bytes(std::span{&initialFrame, 1}));
            !written) {
            return written;
        }
        if (m_heapBinding) {
            if (auto bound = m_heapBinding->writeBufferSlot(
                    kHeapLightingBufferBase + frame,
                    m_lightingFrames[frame].address,
                    VkDeviceSize{sizeof(LightingFrameGpu)},
                    VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
                !bound) {
                return bound;
            }
        }
    }

    if (!m_lighting->shadow) {
        return {};
    }

    const auto& shadow = *m_lighting->shadow;
    m_lightingState.normalBias = shadow.normalBias;
    m_lightingState.depthBias = shadow.depthBias;
    m_lightingState.pcfRadiusTexels = shadow.pcfRadiusTexels;

    const VkExtent2D shadowExtent{shadow.resolution, shadow.resolution};
    for (std::size_t frame = 0; frame < m_shadowDepth.size(); ++frame) {
        auto attachment = m_resources->createAttachment(
            shadowExtent,
            VK_FORMAT_D32_SFLOAT,
            VK_IMAGE_ASPECT_DEPTH_BIT,
            VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
        if (!attachment) {
            return std::unexpected(std::move(attachment.error()));
        }
        m_shadowDepth[frame] = *attachment;
    }
    if (m_heapBinding) {
        if (auto written = writeShadowHeapDescriptors(); !written) {
            resetShadowHeapDescriptors();
            return written;
        }
    }

    const bool indirect = m_staticScene && m_staticScene->indirectEnabled();
    if (!m_heapBinding) {
        const VkPushConstantRange push{VK_SHADER_STAGE_VERTEX_BIT, 0u, 64u};
        VkPipelineLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        layoutInfo.pushConstantRangeCount = 1u;
        layoutInfo.pPushConstantRanges = &push;
        if (indirect) {
            const VkDescriptorSetLayout indirectSetLayout = m_staticScene->indirectLayout();
            layoutInfo.setLayoutCount = 1u;
            layoutInfo.pSetLayouts = &indirectSetLayout;
            if (auto created = create(
                    m_device,
                    m_indirectShadowLayout,
                    layoutInfo,
                    vkCreatePipelineLayout,
                    "indirect shadow pipeline layout");
                !created) {
                return created;
            }
        } else {
            if (auto created = create(
                    m_device,
                    m_directShadowLayout,
                    layoutInfo,
                    vkCreatePipelineLayout,
                    "direct shadow pipeline layout");
                !created) {
                return created;
            }
        }
    }
    if (indirect) {
        return createShadowPipeline(
            true, shadow.indirectVertex, m_indirectShadowLayout, m_indirectShadowPipeline);
    }
    return createShadowPipeline(
        false, shadow.directVertex, m_directShadowLayout, m_directShadowPipeline);
}

std::expected<void, core::Error> Presentation::writeLightingFrame(
    std::size_t frameIndex, VkExtent2D sceneExtent, bool activeShadows) {
    LightingFrameGpu gpu{};
    gpu.inverseProjection = m_frameView.inverseProjection;
    gpu.inverseProjection[0] *=
        static_cast<float>(sceneExtent.width) / static_cast<float>(sceneExtent.height);
    gpu.viewToWorld = m_frameView.viewToWorld;
    gpu.lightViewProj = m_lightingState.lightViewProj;

    if (m_lightingState.legacyViewSpace) {
        gpu.lightDirView = {0.F, 0.F, 1.F, m_lightingState.intensity};
    } else {
        const float lx = -m_lightingState.directionWorld[0];
        const float ly = -m_lightingState.directionWorld[1];
        const float lz = -m_lightingState.directionWorld[2];
        const auto& view = m_frameView.view;
        float vx = view[0] * lx + view[4] * ly + view[8] * lz;
        float vy = view[1] * lx + view[5] * ly + view[9] * lz;
        float vz = view[2] * lx + view[6] * ly + view[10] * lz;
        const float length = std::sqrt(vx * vx + vy * vy + vz * vz);
        if (length > 1e-6F) {
            vx /= length;
            vy /= length;
            vz /= length;
        } else {
            vx = 0.F;
            vy = 0.F;
            vz = 1.F;
        }
        gpu.lightDirView = {vx, vy, vz, m_lightingState.intensity};
    }

    gpu.lightColor = {
        m_lightingState.color[0],
        m_lightingState.color[1],
        m_lightingState.color[2],
        activeShadows ? 1.0F : 0.0F};
    const float invResolution = (m_lighting && m_lighting->shadow)
                                    ? (1.0F / static_cast<float>(m_lighting->shadow->resolution))
                                    : 0.0F;
    gpu.shadowParams = {
        m_lightingState.normalBias,
        m_lightingState.depthBias,
        invResolution,
        m_lightingState.pcfRadiusTexels};
    const float maxSpecularMip = (m_environmentReady && m_environment.specularMipCount > 0u)
                                     ? static_cast<float>(m_environment.specularMipCount - 1u)
                                     : 4.F;
    gpu.skyParams = {
        m_skySettings.intensity,
        m_skySettings.rotationRadians,
        maxSpecularMip,
        m_skySettings.renderSkybox ? 1.F : 0.F};

    return m_staticScene->writeUniformBuffer(
        m_lightingFrames[frameIndex], std::as_bytes(std::span{&gpu, 1}));
}

std::expected<void, core::Error> Presentation::writeAttachmentHeapDescriptorsForSlot(
    std::size_t frameIndex, const ViewportResources& vp) {
    if (!m_heapBinding) {
        return {};
    }
    const auto make2DView = [](VkImage image, VkFormat format, VkImageAspectFlags aspect) {
        VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        view.image = image;
        view.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view.format = format;
        view.components = {
            VK_COMPONENT_SWIZZLE_IDENTITY,
            VK_COMPONENT_SWIZZLE_IDENTITY,
            VK_COMPONENT_SWIZZLE_IDENTITY,
            VK_COMPONENT_SWIZZLE_IDENTITY};
        view.subresourceRange = {aspect, 0, 1, 0, 1};
        return view;
    };
    const VkFormat depthFormat = toVkFormat(m_spec.depthFormat);
    const VkFormat hdrFormat = toVkFormat(m_spec.hdrFormat);
    const auto& slot = vp.slots[frameIndex];
    const auto base = static_cast<std::uint32_t>(
        kHeapExternalImageBase + frameIndex * kHeapAttachmentSlotsPerFrame);
    const std::array<VkImageViewCreateInfo, kHeapAttachmentSlotsPerFrame> views{
        make2DView(
            slot.gbuffer[0].image, toVkFormat(m_spec.gbufferFormats[0]), VK_IMAGE_ASPECT_COLOR_BIT),
        make2DView(
            slot.gbuffer[1].image, toVkFormat(m_spec.gbufferFormats[1]), VK_IMAGE_ASPECT_COLOR_BIT),
        make2DView(
            slot.gbuffer[2].image, toVkFormat(m_spec.gbufferFormats[2]), VK_IMAGE_ASPECT_COLOR_BIT),
        make2DView(
            slot.gbuffer[3].image, toVkFormat(m_spec.gbufferFormats[3]), VK_IMAGE_ASPECT_COLOR_BIT),
        make2DView(slot.depth.image, depthFormat, VK_IMAGE_ASPECT_DEPTH_BIT),
        make2DView(slot.hdr.image, hdrFormat, VK_IMAGE_ASPECT_COLOR_BIT),
    };
    for (std::uint32_t i = 0; i < views.size(); ++i) {
        if (auto written = m_heapBinding->writeExternalImageSlot(base + i, views[i]); !written) {
            return written;
        }
    }
    return {};
}

void Presentation::resetAttachmentHeapDescriptors() noexcept {
    if (!m_heapBinding) {
        return;
    }
    constexpr std::uint32_t count = kHeapFrameSlotCount * kHeapAttachmentSlotsPerFrame;
    for (std::uint32_t i = 0; i < count; ++i) {
        static_cast<void>(
            m_heapBinding->resetExternalImageSlotToDefault(kHeapExternalImageBase + i));
    }
}

std::expected<void, core::Error>
Presentation::writeEnvironmentHeapDescriptors(const StaticSceneDraw::Environment& environment) {
    if (!m_heapBinding) {
        return {};
    }
    const auto makeEnvView = [](VkImage image,
                                VkImageViewType viewType,
                                VkFormat format,
                                std::uint32_t levels,
                                std::uint32_t layers) {
        VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        view.image = image;
        view.viewType = viewType;
        view.format = format;
        view.components = {
            VK_COMPONENT_SWIZZLE_IDENTITY,
            VK_COMPONENT_SWIZZLE_IDENTITY,
            VK_COMPONENT_SWIZZLE_IDENTITY,
            VK_COMPONENT_SWIZZLE_IDENTITY};
        view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, layers};
        return view;
    };
    const std::array<VkImageViewCreateInfo, kHeapEnvironmentImageCount> views{
        makeEnvView(
            environment.diffuse.image,
            VK_IMAGE_VIEW_TYPE_CUBE,
            VK_FORMAT_R16G16B16A16_SFLOAT,
            1u,
            6u),
        makeEnvView(
            environment.specular.image,
            VK_IMAGE_VIEW_TYPE_CUBE,
            VK_FORMAT_R16G16B16A16_SFLOAT,
            environment.specularMipCount,
            6u),
        makeEnvView(environment.brdf.image, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R16G16_SFLOAT, 1u, 1u),
        makeEnvView(
            environment.effectiveSkybox().image,
            VK_IMAGE_VIEW_TYPE_CUBE,
            VK_FORMAT_R16G16B16A16_SFLOAT,
            environment.effectiveSkyboxMipCount(),
            6u),
    };
    for (std::uint32_t i = 0; i < views.size(); ++i) {
        if (auto written =
                m_heapBinding->writeExternalImageSlot(kHeapEnvironmentImageBase + i, views[i]);
            !written) {
            return written;
        }
    }
    return {};
}

void Presentation::resetEnvironmentHeapDescriptors() noexcept {
    if (!m_heapBinding) {
        return;
    }
    for (std::uint32_t i = 0; i < kHeapEnvironmentImageCount; ++i) {
        static_cast<void>(
            m_heapBinding->resetExternalImageSlotToDefault(kHeapEnvironmentImageBase + i));
    }
}

void Presentation::recordDeferredLightingPass(
    VkCommandBuffer commands,
    VkQueryPool queryPool,
    const Image& output,
    const ViewportResources& viewport,
    const PresentationGraphPlan& plan) const {
    const passes::ScopedPassLabel label(commands, "DeferredLighting", {0.86F, 0.56F, 0.16F, 1.0F});
    const auto& slot = viewport.slots[m_frameIndex];
    writeTimestamp(
        commands, queryPool, TimestampSlot::LightingBegin, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT);
    recordGraphBarriers(commands, output, &viewport, plan, PresentationPass::Lighting);

    const std::uint32_t frameSlot = static_cast<std::uint32_t>(m_frameIndex);
    passes::FullscreenDrawParams draw{};
    draw.target = slot.hdr.view;
    draw.extent = viewport.extent;
    draw.pipeline = m_swapchain.directPipeline;
    draw.layout = m_heapBinding ? VK_NULL_HANDLE : m_lightingLayout;
    draw.descriptorSet = m_heapBinding ? VK_NULL_HANDLE : slot.directSet;
    draw.heapBinding = m_heapBinding;
    draw.pushSize = m_heapBinding ? static_cast<std::uint32_t>(sizeof(frameSlot)) : 0u;
    draw.pushData = m_heapBinding ? static_cast<const void*>(&frameSlot) : nullptr;
    draw.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    passes::recordFullscreenTriangle(commands, draw);

    writeTimestamp(
        commands, queryPool, TimestampSlot::LightingEnd, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT);
}

} // namespace ar::rhi::detail
