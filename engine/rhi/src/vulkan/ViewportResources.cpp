#include "ViewportResources.h"

#include <utility>

#include "PresentationUtil.h"
#include "core/Profile.h"

namespace ar::rhi::detail {

using presentation::create;
using presentation::failed;
using presentation::toVkFormat;

ViewportResources::~ViewportResources() {
    destroy();
}

void ViewportResources::destroy() noexcept {
    if (device && lightingPool) {
        vkDestroyDescriptorPool(device, std::exchange(lightingPool, VK_NULL_HANDLE), nullptr);
    }
    if (resources) {
        for (auto& slot : slots) {
            for (auto& attachment : slot.gbuffer) {
                resources->destroyAttachment(attachment);
            }
            resources->destroyAttachment(slot.hdr);
            resources->destroyAttachment(slot.depth);
            resources->destroyAttachment(slot.viewportColor);
            slot.directSet = VK_NULL_HANDLE;
            slot.displaySet = VK_NULL_HANDLE;
            slot.skyboxSet = VK_NULL_HANDLE;
            slot.graphStates = {};
        }
    } else {
        slots = {};
    }
    hasViewportColor = false;
    extent = {};
}

std::expected<std::shared_ptr<ViewportResources>, core::Error>
ViewportResources::create(const CreateParams& params) {
    AR_PROFILE_SCOPE_N("Viewport.Prepare");
    if (!params.device || !params.spec || params.extent.width == 0u || params.extent.height == 0u) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "viewport resources require a valid device, spec, and positive extent",
                std::nullopt});
    }

    auto vp = std::make_shared<ViewportResources>();
    vp->device = params.device;
    vp->resources = params.resources;
    vp->extent = params.extent;
    vp->viewportColorFormat = params.viewportColorFormat;
    vp->generation = params.generation;
    vp->hasViewportColor = params.createViewportColor;
    vp->heapMode = params.heapMode;

    if (params.resources && params.enableDepth) {
        const VkFormat depthFormat = toVkFormat(params.spec->depthFormat);
        const VkImageUsageFlags readUsage =
            VK_IMAGE_USAGE_SAMPLED_BIT |
            (params.enableScreenshot
                 ? static_cast<VkImageUsageFlags>(VK_IMAGE_USAGE_TRANSFER_SRC_BIT)
                 : 0u);
        for (auto& slot : vp->slots) {
            auto depth = params.resources->createAttachment(
                params.extent,
                depthFormat,
                VK_IMAGE_ASPECT_DEPTH_BIT,
                VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                    (params.enableGBuffer ? readUsage : 0u));
            if (!depth) {
                return std::unexpected(depth.error());
            }
            slot.depth = *depth;
            if (params.enableGBuffer) {
                for (std::size_t index = 0u; index < params.spec->gbufferFormats.size(); ++index) {
                    auto gbuf = params.resources->createAttachment(
                        params.extent,
                        toVkFormat(params.spec->gbufferFormats[index]),
                        VK_IMAGE_ASPECT_COLOR_BIT,
                        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | readUsage);
                    if (!gbuf) {
                        return std::unexpected(gbuf.error());
                    }
                    slot.gbuffer[index] = *gbuf;
                }
            }
        }
    }

    if (params.enableLighting && params.resources) {
        const VkFormat hdrFormat = toVkFormat(params.spec->hdrFormat);
        VkImageUsageFlags hdrUsage =
            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        if (params.enableScreenshot) {
            hdrUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        }
        for (auto& slot : vp->slots) {
            auto hdr = params.resources->createAttachment(
                params.extent, hdrFormat, VK_IMAGE_ASPECT_COLOR_BIT, hdrUsage);
            if (!hdr) {
                return std::unexpected(hdr.error());
            }
            slot.hdr = *hdr;
            if (params.createViewportColor) {
                auto color = params.resources->createAttachment(
                    params.extent,
                    params.viewportColorFormat,
                    VK_IMAGE_ASPECT_COLOR_BIT,
                    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
                if (!color) {
                    return std::unexpected(color.error());
                }
                slot.viewportColor = *color;
            }
        }

        if (!params.heapMode) {
            const bool allocateSkybox =
                params.enableSkybox && params.skyboxSetLayout != VK_NULL_HANDLE;
            const std::uint32_t setsPerSlot = allocateSkybox ? 3u : 2u;
            constexpr std::uint32_t gbufferBindings = 5u;
            const std::uint32_t combinedPerDirect = gbufferBindings +
                                                    (params.enableEnvironment ? 3u : 0u) +
                                                    (params.enableShadow ? 1u : 0u);
            constexpr std::uint32_t displayBindings = 7u;
            const std::uint32_t skyboxCombined = allocateSkybox ? 2u : 0u;
            const std::uint32_t uboPerSlot = allocateSkybox ? 2u : 1u;
            const auto slotCount = static_cast<std::uint32_t>(vp->slots.size());
            const std::array<VkDescriptorPoolSize, 2> poolSizes{{
                {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                 slotCount * (combinedPerDirect + displayBindings + skyboxCombined)},
                {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, slotCount * uboPerSlot},
            }};
            VkDescriptorPoolCreateInfo pool{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
            pool.maxSets = setsPerSlot * slotCount;
            pool.poolSizeCount = static_cast<std::uint32_t>(poolSizes.size());
            pool.pPoolSizes = poolSizes.data();
            if (auto created = presentation::create(
                    params.device,
                    vp->lightingPool,
                    pool,
                    vkCreateDescriptorPool,
                    "viewport lighting descriptor pool");
                !created) {
                return std::unexpected(std::move(created.error()));
            }

            for (std::size_t frame = 0u; frame < vp->slots.size(); ++frame) {
                auto& slot = vp->slots[frame];
                const std::array<VkDescriptorSetLayout, 3> layouts{
                    params.lightingSetLayout, params.displaySetLayout, params.skyboxSetLayout};
                std::array<VkDescriptorSet, 3> sets{};
                VkDescriptorSetAllocateInfo allocate{
                    VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
                allocate.descriptorPool = vp->lightingPool;
                allocate.descriptorSetCount = setsPerSlot;
                allocate.pSetLayouts = layouts.data();
                const VkResult result =
                    vkAllocateDescriptorSets(params.device, &allocate, sets.data());
                if (result != VK_SUCCESS) {
                    return std::unexpected(
                        failed("allocating viewport lighting descriptor sets", result));
                }
                slot.directSet = sets[0];
                slot.displaySet = sets[1];
                slot.skyboxSet = allocateSkybox ? sets[2] : VK_NULL_HANDLE;
                const std::array directViews{
                    slot.gbuffer[0].view,
                    slot.gbuffer[1].view,
                    slot.gbuffer[2].view,
                    slot.depth.view};
                const std::array displayViews{
                    slot.hdr.view,
                    slot.gbuffer[0].view,
                    slot.gbuffer[1].view,
                    slot.gbuffer[2].view,
                    slot.depth.view,
                    (params.enableShadow && params.shadowDepth) ? (*params.shadowDepth)[frame].view
                                                                : slot.depth.view,
                    slot.gbuffer[3].view};
                // Keep all VkDescriptorImageInfo / VkDescriptorBufferInfo in outer scope until
                // vkUpdateDescriptorSets returns (prevents dangling stack pointers under /O2).
                std::array<VkDescriptorImageInfo, 15> images{};
                std::array<VkDescriptorBufferInfo, 2> buffers{};
                std::array<VkWriteDescriptorSet, 17> writes{};
                std::uint32_t imageCount = 0u;
                std::uint32_t bufferCount = 0u;
                std::uint32_t writeCount = 0u;
                for (std::uint32_t i = 0u; i < directViews.size(); ++i) {
                    images[imageCount] = {
                        VK_NULL_HANDLE, directViews[i], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                    auto& write = writes[writeCount++];
                    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                    write.dstSet = slot.directSet;
                    write.dstBinding = i;
                    write.descriptorCount = 1u;
                    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                    write.pImageInfo = &images[imageCount++];
                }
                {
                    images[imageCount] = {
                        VK_NULL_HANDLE,
                        slot.gbuffer[3].view,
                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                    auto& write = writes[writeCount++];
                    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                    write.dstSet = slot.directSet;
                    write.dstBinding = 9u;
                    write.descriptorCount = 1u;
                    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                    write.pImageInfo = &images[imageCount++];
                }
                for (std::uint32_t i = 0u; i < displayViews.size(); ++i) {
                    images[imageCount] = {
                        VK_NULL_HANDLE, displayViews[i], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                    auto& write = writes[writeCount++];
                    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                    write.dstSet = slot.displaySet;
                    write.dstBinding = i;
                    write.descriptorCount = 1u;
                    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                    write.pImageInfo = &images[imageCount++];
                }
                if (params.enableShadow && params.shadowDepth) {
                    images[imageCount] = {
                        VK_NULL_HANDLE,
                        (*params.shadowDepth)[frame].view,
                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                    auto& write = writes[writeCount++];
                    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                    write.dstSet = slot.directSet;
                    write.dstBinding = 7u;
                    write.descriptorCount = 1u;
                    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                    write.pImageInfo = &images[imageCount++];
                }
                if (params.lightingFrameBuffers[frame] != VK_NULL_HANDLE) {
                    buffers[bufferCount] = {
                        params.lightingFrameBuffers[frame], 0u, VkDeviceSize{256u}};
                    auto& uboWrite = writes[writeCount++];
                    uboWrite.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                    uboWrite.dstSet = slot.directSet;
                    uboWrite.dstBinding = 8u;
                    uboWrite.descriptorCount = 1u;
                    uboWrite.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
                    uboWrite.pBufferInfo = &buffers[bufferCount++];
                }
                if (allocateSkybox) {
                    images[imageCount] = {
                        VK_NULL_HANDLE, slot.depth.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                    auto& depthWrite = writes[writeCount++];
                    depthWrite.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                    depthWrite.dstSet = slot.skyboxSet;
                    depthWrite.dstBinding = 0u;
                    depthWrite.descriptorCount = 1u;
                    depthWrite.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                    depthWrite.pImageInfo = &images[imageCount++];

                    if (params.lightingFrameBuffers[frame] != VK_NULL_HANDLE) {
                        buffers[bufferCount] = {
                            params.lightingFrameBuffers[frame], 0u, VkDeviceSize{256u}};
                        auto& skyUbo = writes[writeCount++];
                        skyUbo.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                        skyUbo.dstSet = slot.skyboxSet;
                        skyUbo.dstBinding = 2u;
                        skyUbo.descriptorCount = 1u;
                        skyUbo.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
                        skyUbo.pBufferInfo = &buffers[bufferCount++];
                    }
                }
                vkUpdateDescriptorSets(params.device, writeCount, writes.data(), 0u, nullptr);
            }
            if (params.environmentReady && params.environment) {
                vp->writeEnvironmentDescriptors(*params.environment);
            }
        }
    }

    return vp;
}

void ViewportResources::writeEnvironmentDescriptors(const Environment& environment) const {
    if (heapMode || !lightingPool) {
        return;
    }
    const std::array<VkImageView, 3> envViews{
        environment.diffuse.view, environment.specular.view, environment.brdf.view};
    const VkImageView skyView = environment.effectiveSkybox().view;
    for (const auto& slot : slots) {
        if (!slot.directSet) {
            continue;
        }
        std::array<VkDescriptorImageInfo, 4> images{};
        std::array<VkWriteDescriptorSet, 4> writes{};
        std::uint32_t writeCount = 0u;
        for (std::uint32_t i = 0u; i < 3u; ++i) {
            images[writeCount] = {
                VK_NULL_HANDLE, envViews[i], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            writes[writeCount] = {
                VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                nullptr,
                slot.directSet,
                4u + i,
                0u,
                1u,
                VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                &images[writeCount],
                nullptr,
                nullptr};
            ++writeCount;
        }
        if (slot.skyboxSet != VK_NULL_HANDLE && skyView != VK_NULL_HANDLE) {
            images[writeCount] = {
                VK_NULL_HANDLE, skyView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            writes[writeCount] = {
                VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                nullptr,
                slot.skyboxSet,
                1u,
                0u,
                1u,
                VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                &images[writeCount],
                nullptr,
                nullptr};
            ++writeCount;
        }
        vkUpdateDescriptorSets(device, writeCount, writes.data(), 0u, nullptr);
    }
}

} // namespace ar::rhi::detail
