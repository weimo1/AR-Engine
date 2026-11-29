#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <volk.h>

#include "core/Diagnostics.h"
#include "rhi/Binding.h"
#include "rhi/Buffer.h"
#include "rhi/Device.h"
#include "rhi/Image.h"
#include "rhi/Pipeline.h"
#include "rhi/Readback.h"
#include "rhi/Sampler.h"
#include "rhi/Shader.h"
#include "rhi/Uploader.h"
#include "vulkan/binding/BindingSystem.h"
#include "vulkan/core/DeviceInternal.h"
#include "vulkan/core/QueueScheduler.h"
#include "vulkan/core/RhiAccess.h"
#include "vulkan/pipeline/PipelineCache.h"
#include "vulkan/resources/BufferStore.h"
#include "vulkan/resources/ImageStore.h"

namespace {

using namespace ar;
using namespace ar::rhi;

struct ParityPushData {
    std::uint32_t sampledImageSlot = 0u;
    std::uint32_t storageImageSlot = 0u;
    std::uint32_t storageBufferSlot = 0u;
    std::uint32_t uniformBufferSlot = 0u;
    std::uint32_t samplerSlot = 0u;
    std::uint32_t outputIndex = 0u;
    float u = 0.0F;
    float v = 0.0F;
};
static_assert(sizeof(ParityPushData) == 32u);

struct ParityUboData {
    std::array<float, 4> tint{1.0F, 1.0F, 1.0F, 1.0F};
    std::array<float, 4> bias{0.0F, 0.0F, 0.0F, 0.0F};
};
static_assert(sizeof(ParityUboData) == 32u);

struct Vec4 {
    float x = 0.0F;
    float y = 0.0F;
    float z = 0.0F;
    float w = 0.0F;
};
static_assert(sizeof(Vec4) == 16u);

std::filesystem::path parityShaderPath() {
    return std::filesystem::path(AR_BINDLESS_PARITY_SHADER);
}

std::filesystem::path scratchDirFor(const char* name) {
    char* buffer = nullptr;
    std::size_t size = 0u;
    std::filesystem::path root = std::filesystem::current_path() / "build" / "temp";
    if (::_dupenv_s(&buffer, &size, "AR_TEST_OUTPUT_ROOT") == 0 && buffer != nullptr) {
        root = std::filesystem::path(buffer);
        std::free(buffer);
    }
    const std::filesystem::path dir = root / "rhi-v2" / name;
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    return dir;
}

std::unique_ptr<core::DiagnosticSession>
openDiagnostics(const std::filesystem::path& dir, const std::string& runId) {
    core::DiagnosticConfig cfg{};
    cfg.outputRoot = dir;
    cfg.runId = runId;
    cfg.minLevel = core::LogLevel::Info;

    core::RunSummaryIdentity id{};
    id.buildId = "rhi-v2-p2d";
    id.inputHash = "rhi-v2-p2d";
    id.configuration = "Test";
    id.source.revision = "test";
    id.source.dirty = false;

    auto diag = core::DiagnosticSession::create(std::move(cfg), std::move(id));
    REQUIRE(diag.has_value());
    return std::move(*diag);
}

void finishDiagnostics(core::DiagnosticSession& diag, const std::string& runId) {
    core::RunSummaryInput input{};
    input.runId = runId;
    input.identity.buildId = "rhi-v2-p2d";
    input.identity.inputHash = "rhi-v2-p2d";
    input.identity.configuration = "Test";
    input.identity.source.revision = "test";
    input.identity.source.dirty = false;
    const auto end = diag.finish(input);
    CHECK(end.diagnosticsComplete);
}

bool hasValidationError(const core::DiagnosticSession& diag) {
    const auto snapshot = diag.recentEntries(core::LogLevel::Error, 0u);
    for (const auto& entry : snapshot.entries) {
        if (entry.eventId == "rhi.validation.error") {
            return true;
        }
    }
    return false;
}

std::unique_ptr<Device> createDeviceForBackend(
    BindingBackendPreference pref, core::DiagnosticSession& diag, BindingPoolLimits limits = {}) {
    DeviceDesc desc{};
    desc.requestedApi =
        (pref == BindingBackendPreference::DescriptorSet13) ? kApiVersion1_3 : kApiVersion1_4;
    desc.bindingBackend = pref;
    desc.bindingLimits = limits;
    desc.enableValidation = true;
    auto dev = Device::create(desc, diag);
    if (!dev.has_value()) {
        INFO("Device::create failed: " << dev.error().error.message);
        REQUIRE(dev.has_value());
    }
    return std::move(*dev);
}

struct OneShotCmd {
    const detail::VulkanDevice* vulkan = nullptr;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;

    OneShotCmd() = default;
    ~OneShotCmd() {
        reset();
    }
    OneShotCmd(const OneShotCmd&) = delete;
    OneShotCmd& operator=(const OneShotCmd&) = delete;

    void reset() noexcept {
        if (vulkan != nullptr && pool != VK_NULL_HANDLE) {
            vulkan->table().vkDestroyCommandPool(vulkan->vkDevice(), pool, nullptr);
            pool = VK_NULL_HANDLE;
            cmd = VK_NULL_HANDLE;
        }
    }

    void begin(Device& device) {
        reset();
        vulkan = &ar::rhi::detail::RhiAccess::impl(device).vulkan;
        const QueueInfo gi = device.queues().queueInfo(QueueType::Graphics);
        VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        pci.queueFamilyIndex = gi.familyIndex;
        REQUIRE(
            vulkan->table().vkCreateCommandPool(vulkan->vkDevice(), &pci, nullptr, &pool) ==
            VK_SUCCESS);

        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1u;
        REQUIRE(
            vulkan->table().vkAllocateCommandBuffers(vulkan->vkDevice(), &ai, &cmd) == VK_SUCCESS);

        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        REQUIRE(vulkan->table().vkBeginCommandBuffer(cmd, &bi) == VK_SUCCESS);
    }

    SyncPoint submitGraphics(Device& device, std::span<const QueueWait> waits = {}) {
        REQUIRE(vulkan->table().vkEndCommandBuffer(cmd) == VK_SUCCESS);
        VkCommandBufferSubmitInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
        cbi.commandBuffer = cmd;
        auto sp = ar::rhi::detail::RhiAccess::impl(device.queues())
                      .submitCommands(QueueType::Graphics, std::span{&cbi, 1u}, waits);
        REQUIRE(sp.has_value());
        return *sp;
    }
};

struct ParityOutputs {
    std::array<Vec4, 4> ssbo{};
    std::array<std::uint8_t, 16> storagePixels{};
};

void uploadRgbaImage(
    Device& device,
    ImageHandle img,
    std::uint32_t width,
    std::uint32_t height,
    std::span<const std::uint8_t> rgba) {
    ImageUploadRegion reg{};
    reg.aspect = ImageAspect::Color;
    reg.mipLevel = 0u;
    reg.baseArrayLayer = 0u;
    reg.layerCount = 1u;
    reg.imageExtent = {width, height, 1u};
    reg.finalLayout = ImageLayout::ShaderReadOnly;
    reg.finalStage = PipelineStage::ComputeShader;
    reg.finalAccess = AccessFlags::ShaderSampledRead;
    REQUIRE(device.uploader().enqueueImageUpload(img, reg, std::as_bytes(rgba)).has_value());
    auto batch = device.uploader().flush();
    REQUIRE(batch.has_value());
    auto sp = device.uploader().acquireOnGraphics(*batch);
    REQUIRE(sp.has_value());
    REQUIRE(device.queues().wait(*sp).has_value());
}

void transitionStorageImageToGeneral(Device& device, ImageHandle img) {
    const auto resolved = ar::rhi::detail::RhiAccess::impl(device.images()).resolveImage(img);
    REQUIRE(resolved.has_value());
    OneShotCmd rec;
    rec.begin(device);
    VkImageMemoryBarrier2 bar{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    bar.srcStageMask = VK_PIPELINE_STAGE_2_NONE;
    bar.srcAccessMask = VK_ACCESS_2_NONE;
    bar.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    bar.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    bar.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    bar.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    bar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.image = resolved->image;
    bar.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.imageMemoryBarrierCount = 1u;
    dep.pImageMemoryBarriers = &bar;
    ar::rhi::detail::RhiAccess::impl(device).vulkan.table().vkCmdPipelineBarrier2(rec.cmd, &dep);
    const SyncPoint sp = rec.submitGraphics(device);
    REQUIRE(device.queues().wait(sp).has_value());
    const QueueInfo gi = device.queues().queueInfo(QueueType::Graphics);
    const ImageStateDelta delta{
        img,
        SubresourceRange{ImageAspect::Color, 0u, 1u, 0u, 1u},
        SubresourceState{
            ImageLayout::General,
            PipelineStage::ComputeShader,
            AccessFlags::ShaderStorageWrite,
            gi.familyIndex,
            sp}};
    ar::rhi::detail::RhiAccess::impl(device.images()).publishSubmittedStates(std::span{&delta, 1u});
}

ParityOutputs runBindlessParityBackend(BindingBackendPreference pref, const char* tag) {
    const auto dir = scratchDirFor(tag);
    auto diag = openDiagnostics(dir, tag);
    auto device = createDeviceForBackend(pref, *diag);

    const BindingBackend expectedBackend = (pref == BindingBackendPreference::DescriptorSet13)
                                               ? BindingBackend::DescriptorSet13
                                               : BindingBackend::DescriptorHeap14;
    REQUIRE(device->caps().bindingBackend == expectedBackend);
    REQUIRE(device->binding().backend() == expectedBackend);

    // Load the EXACT SAME SPIR-V binary on both 1.3 Set and 1.4 Heap!
    ShaderMeta meta{};
    meta.id = core::NameId::fromLiteral("rhi_bindless_parity.comp");
    meta.stage = ShaderStage::Compute;
    meta.pushConstantBytes = sizeof(ParityPushData);
    auto shader = device->shaders().createFromFile(parityShaderPath(), meta);
    REQUIRE(shader.has_value());

    ComputePipelineDesc pdesc{};
    pdesc.computeShader = *shader;
    pdesc.debugName = "rhi.parity.compute";
    auto pipe = device->pipelines().getOrCreateComputePipeline(pdesc);
    REQUIRE(pipe.has_value());
    // Cache hit returns identical PipelineHandle without recreating PSO.
    auto pipeCached = device->pipelines().getOrCreateComputePipeline(pdesc);
    REQUIRE(pipeCached.has_value());
    REQUIRE(*pipeCached == *pipe);
    REQUIRE(device->pipelines().cachedPipelineCount() == 1u);

    // 1. SampledImage (2x2 distinct quadrants: Red, Green, Blue, Yellow)
    auto sampledImg = device->images().create(
        ImageDesc{
            ImageType::Image2D,
            Format::Rgba8Unorm,
            2u,
            2u,
            1u,
            1u,
            1u,
            SampleCount::Count1,
            ImageUsage::Sampled | ImageUsage::TransferDst,
            "parity.sampled"});
    REQUIRE(sampledImg.has_value());
    const std::array<std::uint8_t, 16> texPixels{
        255u,
        0u,
        0u,
        255u, // (0,0) red
        0u,
        255u,
        0u,
        255u, // (1,0) green
        0u,
        0u,
        255u,
        255u, // (0,1) blue
        255u,
        255u,
        0u,
        255u, // (1,1) yellow
    };
    uploadRgbaImage(*device, *sampledImg, 2u, 2u, texPixels);
    auto sampledView = device->images().getDefaultView(*sampledImg);
    REQUIRE(sampledView.has_value());
    auto sampledBind = device->binding().registerSampledImage(*sampledView);
    REQUIRE(sampledBind.has_value());
    REQUIRE(sampledBind->shaderIndex >= 1u);

    // 2. StorageImage (4x1 RGBA8)
    auto storageImg = device->images().create(
        ImageDesc{
            ImageType::Image2D,
            Format::Rgba8Unorm,
            4u,
            1u,
            1u,
            1u,
            1u,
            SampleCount::Count1,
            ImageUsage::Storage | ImageUsage::TransferSrc,
            "parity.storageImg"});
    REQUIRE(storageImg.has_value());
    transitionStorageImageToGeneral(*device, *storageImg);
    auto storageView = device->images().getDefaultView(*storageImg);
    REQUIRE(storageView.has_value());
    auto storageImgBind = device->binding().registerStorageImage(*storageView);
    REQUIRE(storageImgBind.has_value());
    REQUIRE(storageImgBind->shaderIndex >= 1u);

    // 3. StorageBuffer (4x vec4)
    auto ssbo = device->buffers().create(
        BufferDesc{
            sizeof(ParityOutputs::ssbo),
            BufferUsage::StorageBuffer | BufferUsage::TransferSrc,
            MemoryDomain::DeviceLocal,
            "parity.ssbo"});
    REQUIRE(ssbo.has_value());
    auto ssboBind = device->binding().registerStorageBuffer(*ssbo);
    REQUIRE(ssboBind.has_value());
    REQUIRE(ssboBind->shaderIndex >= 1u);

    // 4. Two UniformBuffers (multi-slot UBO selection)
    auto uboA = device->buffers().create(
        BufferDesc{
            sizeof(ParityUboData),
            BufferUsage::UniformBuffer,
            MemoryDomain::CpuToGpu,
            "parity.uboA"});
    auto uboB = device->buffers().create(
        BufferDesc{
            sizeof(ParityUboData),
            BufferUsage::UniformBuffer,
            MemoryDomain::CpuToGpu,
            "parity.uboB"});
    REQUIRE(uboA.has_value());
    REQUIRE(uboB.has_value());
    const ParityUboData dataA{{0.5F, 0.5F, 0.5F, 1.0F}, {0.25F, 0.0F, 0.0F, 0.0F}};
    const ParityUboData dataB{{1.0F, 0.5F, 0.25F, 1.0F}, {0.0F, 0.25F, 0.0F, 0.0F}};
    REQUIRE(device->buffers().write(*uboA, 0u, std::as_bytes(std::span{&dataA, 1u})).has_value());
    REQUIRE(device->buffers().write(*uboB, 0u, std::as_bytes(std::span{&dataB, 1u})).has_value());
    auto uboABind = device->binding().registerUniformBuffer(*uboA);
    auto uboBBind = device->binding().registerUniformBuffer(*uboB);
    REQUIRE(uboABind.has_value());
    REQUIRE(uboBBind.has_value());
    REQUIRE(uboABind->shaderIndex != uboBBind->shaderIndex);

    // 5. Sampler (PointClamp)
    const SamplerHandle nearest = device->samplers().preset(SamplerPreset::PointClamp);
    auto sampBind = device->binding().registerSampler(nearest);
    REQUIRE(sampBind.has_value());
    REQUIRE(sampBind->shaderIndex >= 1u);

    // Dispatch 4 queries exercising all 5 kinds + slot 0 default fallback
    const auto resolvedPipe = ar::rhi::detail::RhiAccess::impl(device->pipelines()).resolve(*pipe);
    REQUIRE(resolvedPipe.has_value());
    const auto resolvedSsbo = ar::rhi::detail::RhiAccess::impl(device->buffers()).resolve(*ssbo);
    const auto resolvedStorageImg =
        ar::rhi::detail::RhiAccess::impl(device->images()).resolveImage(*storageImg);
    REQUIRE(resolvedSsbo.has_value());
    REQUIRE(resolvedStorageImg.has_value());

    OneShotCmd rec;
    rec.begin(*device);
    const std::uint64_t recToken =
        ar::rhi::detail::RhiAccess::impl(device->binding()).beginGlobalRecordingUse();
    const auto& tbl = ar::rhi::detail::RhiAccess::impl(*device).vulkan.table();
    tbl.vkCmdBindPipeline(rec.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, resolvedPipe->pipeline);
    ar::rhi::detail::RhiAccess::impl(device->binding())
        .bindGlobalResources(rec.cmd, VK_PIPELINE_BIND_POINT_COMPUTE);

    const std::array<ParityPushData, 4> queries{{
        // Query 0: Red texel * uboA.tint + uboA.bias = (0.75, 0.0, 0.0, 1.0)
        {sampledBind->shaderIndex,
         storageImgBind->shaderIndex,
         ssboBind->shaderIndex,
         uboABind->shaderIndex,
         sampBind->shaderIndex,
         0u,
         0.25F,
         0.25F},
        // Query 1: Green texel * uboB.tint + uboB.bias = (0.0, 0.75, 0.0, 1.0)
        {sampledBind->shaderIndex,
         storageImgBind->shaderIndex,
         ssboBind->shaderIndex,
         uboBBind->shaderIndex,
         sampBind->shaderIndex,
         1u,
         0.75F,
         0.25F},
        // Query 2: Slot 0 default white sampled texture + Slot 0 default sampler * uboA = (0.75,
        // 0.5, 0.5, 1.0)
        {kBindlessDefaultSlot,
         storageImgBind->shaderIndex,
         ssboBind->shaderIndex,
         uboABind->shaderIndex,
         kBindlessDefaultSlot,
         2u,
         0.5F,
         0.5F},
        // Query 3: Slot 0 default zeroed UBO -> (0, 0, 0, 0)
        {sampledBind->shaderIndex,
         storageImgBind->shaderIndex,
         ssboBind->shaderIndex,
         kBindlessDefaultSlot,
         sampBind->shaderIndex,
         3u,
         0.25F,
         0.75F},
    }};

    for (const auto& q : queries) {
        ar::rhi::detail::RhiAccess::impl(device->binding())
            .pushConstants(rec.cmd, std::as_bytes(std::span{&q, 1u}), 0u);
        tbl.vkCmdDispatch(rec.cmd, 1u, 1u, 1u);
    }

    // Memory barrier before readback copy
    VkBufferMemoryBarrier2 bufBar{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
    bufBar.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    bufBar.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    bufBar.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
    bufBar.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
    bufBar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bufBar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bufBar.buffer = resolvedSsbo->buffer;
    bufBar.offset = 0u;
    bufBar.size = VK_WHOLE_SIZE;

    VkImageMemoryBarrier2 imgBar{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    imgBar.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    imgBar.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    imgBar.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
    imgBar.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
    imgBar.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    imgBar.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    imgBar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    imgBar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    imgBar.image = resolvedStorageImg->image;
    imgBar.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};

    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.bufferMemoryBarrierCount = 1u;
    dep.pBufferMemoryBarriers = &bufBar;
    dep.imageMemoryBarrierCount = 1u;
    dep.pImageMemoryBarriers = &imgBar;
    tbl.vkCmdPipelineBarrier2(rec.cmd, &dep);

    const SyncPoint dispPt = rec.submitGraphics(*device);
    ar::rhi::detail::RhiAccess::impl(device->binding()).endGlobalRecordingUse(recToken, dispPt);
    REQUIRE(device->queues().wait(dispPt).has_value());

    // Readback SSBO + StorageImage
    ParityOutputs out{};
    auto rbBuf = device->readback().readbackBuffer(*ssbo, 0u, sizeof(out.ssbo));
    REQUIRE(rbBuf.has_value());
    auto bufBytes = device->readback().wait(*rbBuf);
    REQUIRE(bufBytes.has_value());
    REQUIRE(bufBytes->size() == sizeof(out.ssbo));
    std::memcpy(out.ssbo.data(), bufBytes->data(), sizeof(out.ssbo));
    device->readback().release(*rbBuf);

    ImageReadbackDesc imgRbDesc{};
    imgRbDesc.aspect = ImageAspect::Color;
    imgRbDesc.mipLevel = 0u;
    imgRbDesc.arrayLayer = 0u;
    imgRbDesc.currentLayout = ImageLayout::General;
    auto rbImg = device->readback().readbackImage(*storageImg, imgRbDesc);
    REQUIRE(rbImg.has_value());
    auto imgBytes = device->readback().wait(*rbImg);
    REQUIRE(imgBytes.has_value());
    REQUIRE(imgBytes->size() == out.storagePixels.size());
    std::memcpy(out.storagePixels.data(), imgBytes->data(), out.storagePixels.size());
    device->readback().release(*rbImg);

    rec.reset();

    // Check math accuracy
    const auto nearEq = [](float a, float b) { return std::fabs(a - b) < 1e-3F; };
    REQUIRE(nearEq(out.ssbo[0].x, 0.75F));
    REQUIRE(nearEq(out.ssbo[0].y, 0.0F));
    REQUIRE(nearEq(out.ssbo[0].z, 0.0F));
    REQUIRE(nearEq(out.ssbo[0].w, 1.0F));

    REQUIRE(nearEq(out.ssbo[1].x, 0.0F));
    REQUIRE(nearEq(out.ssbo[1].y, 0.75F));
    REQUIRE(nearEq(out.ssbo[1].z, 0.0F));
    REQUIRE(nearEq(out.ssbo[1].w, 1.0F));

    REQUIRE(nearEq(out.ssbo[2].x, 0.75F));
    REQUIRE(nearEq(out.ssbo[2].y, 0.5F));
    REQUIRE(nearEq(out.ssbo[2].z, 0.5F));
    REQUIRE(nearEq(out.ssbo[2].w, 1.0F));

    REQUIRE(nearEq(out.ssbo[3].x, 0.0F));
    REQUIRE(nearEq(out.ssbo[3].y, 0.0F));
    REQUIRE(nearEq(out.ssbo[3].z, 0.0F));
    REQUIRE(nearEq(out.ssbo[3].w, 0.0F));

    const CloseResult closed = device->close();
    REQUIRE(closed.closed);
    REQUIRE(closed.resourcesReleased);
    REQUIRE(closed.errors.empty());
    REQUIRE_FALSE(hasValidationError(*diag));
    finishDiagnostics(*diag, tag);
    return out;
}

void runRetireNoHazardBackend(BindingBackendPreference pref, const char* tag) {
    const auto dir = scratchDirFor(tag);
    auto diag = openDiagnostics(dir, tag);
    auto device = createDeviceForBackend(pref, *diag);

    ShaderMeta meta{};
    meta.id = core::NameId::fromLiteral("rhi_bindless_parity.comp");
    meta.stage = ShaderStage::Compute;
    meta.pushConstantBytes = sizeof(ParityPushData);
    auto shader = device->shaders().createFromFile(parityShaderPath(), meta);
    REQUIRE(shader.has_value());

    ComputePipelineDesc pdesc{};
    pdesc.computeShader = *shader;
    auto pipe = device->pipelines().getOrCreateComputePipeline(pdesc);
    REQUIRE(pipe.has_value());
    const auto resolvedPipe = ar::rhi::detail::RhiAccess::impl(device->pipelines()).resolve(*pipe);
    REQUIRE(resolvedPipe.has_value());

    // Shared output SSBO + identity UBO (tint=1, bias=0)
    auto ssbo = device->buffers().create(
        BufferDesc{
            sizeof(Vec4) * 4u,
            BufferUsage::StorageBuffer | BufferUsage::TransferSrc,
            MemoryDomain::DeviceLocal,
            "hazard.ssbo"});
    REQUIRE(ssbo.has_value());
    auto ssboBind = device->binding().registerStorageBuffer(*ssbo);
    REQUIRE(ssboBind.has_value());

    auto ubo = device->buffers().create(
        BufferDesc{
            sizeof(ParityUboData),
            BufferUsage::UniformBuffer,
            MemoryDomain::CpuToGpu,
            "hazard.ubo"});
    REQUIRE(ubo.has_value());
    const ParityUboData identityUbo{{1.0F, 1.0F, 1.0F, 1.0F}, {0.0F, 0.0F, 0.0F, 0.0F}};
    REQUIRE(
        device->buffers().write(*ubo, 0u, std::as_bytes(std::span{&identityUbo, 1u})).has_value());
    auto uboBind = device->binding().registerUniformBuffer(*ubo);
    REQUIRE(uboBind.has_value());

    const auto makeSolidTex = [&](std::uint8_t r, std::uint8_t g, std::uint8_t b) {
        auto img = device->images().create(
            ImageDesc{
                ImageType::Image2D,
                Format::Rgba8Unorm,
                1u,
                1u,
                1u,
                1u,
                1u,
                SampleCount::Count1,
                ImageUsage::Sampled | ImageUsage::TransferDst,
                "hazard.tex"});
        REQUIRE(img.has_value());
        const std::array<std::uint8_t, 4> px{r, g, b, 255u};
        uploadRgbaImage(*device, *img, 1u, 1u, px);
        return *img;
    };

    const auto readSsboSlot = [&](std::uint32_t idx) -> Vec4 {
        auto rb = device->readback().readbackBuffer(*ssbo, idx * sizeof(Vec4), sizeof(Vec4));
        REQUIRE(rb.has_value());
        auto bytes = device->readback().wait(*rb);
        REQUIRE(bytes.has_value());
        Vec4 v{};
        std::memcpy(&v, bytes->data(), sizeof(Vec4));
        device->readback().release(*rb);
        return v;
    };

    // --- Sub-test A: Unregister + destroy DURING active recording, THEN submit ---
    {
        const ImageHandle imgA = makeSolidTex(255u, 0u, 0u); // red
        auto viewA = device->images().getDefaultView(imgA);
        REQUIRE(viewA.has_value());
        auto bindA = device->binding().registerSampledImage(*viewA);
        REQUIRE(bindA.has_value());
        const std::uint32_t slotA = bindA->shaderIndex;

        OneShotCmd rec;
        rec.begin(*device);
        const std::uint64_t tok =
            ar::rhi::detail::RhiAccess::impl(device->binding()).beginGlobalRecordingUse();
        const auto& tbl = ar::rhi::detail::RhiAccess::impl(*device).vulkan.table();
        tbl.vkCmdBindPipeline(rec.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, resolvedPipe->pipeline);
        ar::rhi::detail::RhiAccess::impl(device->binding())
            .bindGlobalResources(rec.cmd, VK_PIPELINE_BIND_POINT_COMPUTE);
        const ParityPushData pushA{
            slotA, 0u, ssboBind->shaderIndex, uboBind->shaderIndex, 0u, 0u, 0.5F, 0.5F};
        ar::rhi::detail::RhiAccess::impl(device->binding())
            .pushConstants(rec.cmd, std::as_bytes(std::span{&pushA, 1u}), 0u);
        tbl.vkCmdDispatch(rec.cmd, 1u, 1u, 1u);

        const auto resolvedSsbo =
            ar::rhi::detail::RhiAccess::impl(device->buffers()).resolve(*ssbo);
        REQUIRE(resolvedSsbo.has_value());
        VkBufferMemoryBarrier2 ssboBar{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
        ssboBar.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        ssboBar.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
        ssboBar.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        ssboBar.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
        ssboBar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ssboBar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ssboBar.buffer = resolvedSsbo->buffer;
        ssboBar.offset = 0u;
        ssboBar.size = VK_WHOLE_SIZE;
        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.bufferMemoryBarrierCount = 1u;
        dep.pBufferMemoryBarriers = &ssboBar;
        tbl.vkCmdPipelineBarrier2(rec.cmd, &dep);

        // Destroy imgA WHILE command buffer is STILL RECORDING!
        device->binding().unregister(bindA->handle);
        REQUIRE(device->images().destroy(imgA).has_value());

        // CPU handle must be immediately invalidated, yet slotA MUST stay retired-pending!
        REQUIRE_FALSE(device->binding().resolve(bindA->handle).has_value());
        REQUIRE(device->binding().retiredPendingCount(BindlessKind::SampledImage) == 1u);

        // Reclaiming right now MUST NOT free slotA or imgA because recording borrow > 0!
        REQUIRE(device->retireQueue().reclaim(device->queues().completedValues()) == 0u);
        REQUIRE(device->binding().retiredPendingCount(BindlessKind::SampledImage) == 1u);

        // Registering texB right now MUST allocate a DIFFERENT slot (zero premature reuse!)
        const ImageHandle imgB = makeSolidTex(0u, 255u, 0u); // green
        auto viewB = device->images().getDefaultView(imgB);
        REQUIRE(viewB.has_value());
        auto bindB = device->binding().registerSampledImage(*viewB);
        REQUIRE(bindB.has_value());
        REQUIRE(bindB->shaderIndex != slotA);

        // Now submit the recorded command buffer using slotA!
        const SyncPoint sp = rec.submitGraphics(*device);
        ar::rhi::detail::RhiAccess::impl(device->binding()).endGlobalRecordingUse(tok, sp);
        REQUIRE(device->queues().wait(sp).has_value());
        rec.reset();

        // Output MUST be pure red (1, 0, 0, 1) — zero hazard or overwrite!
        const Vec4 outA = readSsboSlot(0u);
        REQUIRE(std::fabs(outA.x - 1.0F) < 1e-3F);
        REQUIRE(std::fabs(outA.y - 0.0F) < 1e-3F);
        REQUIRE(std::fabs(outA.z - 0.0F) < 1e-3F);

        // Now reclaim: slotA resets to slot 0 white default and returns to free pool!
        const auto completed = device->queues().completedValues();
        REQUIRE(device->retireQueue().reclaim(completed) >= 3u); // slot + view + image
        REQUIRE(device->binding().retiredPendingCount(BindlessKind::SampledImage) == 0u);

        // Dispatch sampling the now-retired slotA BEFORE reuse must yield default white (1,1,1,1)!
        rec.begin(*device);
        const std::uint64_t tok2 =
            ar::rhi::detail::RhiAccess::impl(device->binding()).beginGlobalRecordingUse();
        tbl.vkCmdBindPipeline(rec.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, resolvedPipe->pipeline);
        ar::rhi::detail::RhiAccess::impl(device->binding())
            .bindGlobalResources(rec.cmd, VK_PIPELINE_BIND_POINT_COMPUTE);
        const ParityPushData pushDefault{
            slotA, 0u, ssboBind->shaderIndex, uboBind->shaderIndex, 0u, 1u, 0.5F, 0.5F};
        ar::rhi::detail::RhiAccess::impl(device->binding())
            .pushConstants(rec.cmd, std::as_bytes(std::span{&pushDefault, 1u}), 0u);
        tbl.vkCmdDispatch(rec.cmd, 1u, 1u, 1u);
        tbl.vkCmdPipelineBarrier2(rec.cmd, &dep);
        const SyncPoint sp2 = rec.submitGraphics(*device);
        ar::rhi::detail::RhiAccess::impl(device->binding()).endGlobalRecordingUse(tok2, sp2);
        REQUIRE(device->queues().wait(sp2).has_value());
        rec.reset();

        const Vec4 outDefault = readSsboSlot(1u);
        REQUIRE(std::fabs(outDefault.x - 1.0F) < 1e-3F);
        REQUIRE(std::fabs(outDefault.y - 1.0F) < 1e-3F);
        REQUIRE(std::fabs(outDefault.z - 1.0F) < 1e-3F);

        // Next registration recycles slotA cleanly!
        const ImageHandle imgC = makeSolidTex(0u, 0u, 255u); // blue
        auto viewC = device->images().getDefaultView(imgC);
        REQUIRE(viewC.has_value());
        auto bindC = device->binding().registerSampledImage(*viewC);
        REQUIRE(bindC.has_value());
        REQUIRE(bindC->shaderIndex == slotA);
        REQUIRE(bindC->handle != bindA->handle);

        REQUIRE(device->images().destroy(imgB).has_value());
        REQUIRE(device->images().destroy(imgC).has_value());
        REQUIRE(device->queues().waitIdle().has_value());
        static_cast<void>(device->retireQueue().reclaim(device->queues().completedValues()));
    }

    // --- Sub-test B: Unregister during recording, THEN discard (immediate release, no GPU wait)
    // ---
    {
        const ImageHandle imgD = makeSolidTex(128u, 128u, 0u);
        auto viewD = device->images().getDefaultView(imgD);
        REQUIRE(viewD.has_value());
        auto bindD = device->binding().registerSampledImage(*viewD);
        REQUIRE(bindD.has_value());

        const std::uint64_t tok =
            ar::rhi::detail::RhiAccess::impl(device->binding()).beginGlobalRecordingUse();
        // Cascade destroy directly via ImageStore without calling unregister manually!
        REQUIRE(device->images().destroy(imgD).has_value());
        REQUIRE_FALSE(device->binding().resolve(bindD->handle).has_value());
        REQUIRE(device->binding().retiredPendingCount(BindlessKind::SampledImage) == 1u);
        // Still pinned while recording is active
        REQUIRE(device->retireQueue().reclaim(device->queues().completedValues()) == 0u);

        // Discard recording -> unpins immediately -> reclaim frees slot + view + image!
        ar::rhi::detail::RhiAccess::impl(device->binding())
            .endGlobalRecordingUse(tok, std::nullopt);
        REQUIRE(device->retireQueue().reclaim(device->queues().completedValues()) >= 3u);
        REQUIRE(device->binding().retiredPendingCount(BindlessKind::SampledImage) == 0u);
    }

    const CloseResult closed = device->close();
    REQUIRE(closed.closed);
    REQUIRE(closed.resourcesReleased);
    REQUIRE(closed.errors.empty());
    REQUIRE_FALSE(hasValidationError(*diag));
    finishDiagnostics(*diag, tag);
}

} // namespace

TEST_CASE(
    "BindingSystem 1.3 Set and 1.4 Heap produce identical results from same SPIR-V",
    "[rhi-binding-set-and-heap-parity]") {
    const ParityOutputs setOut = runBindlessParityBackend(
        BindingBackendPreference::DescriptorSet13, "rhi-binding-parity-13");
    const ParityOutputs heapOut = runBindlessParityBackend(
        BindingBackendPreference::DescriptorHeap14, "rhi-binding-parity-14");

    for (std::size_t i = 0u; i < setOut.ssbo.size(); ++i) {
        REQUIRE(std::fabs(setOut.ssbo[i].x - heapOut.ssbo[i].x) < 1e-5F);
        REQUIRE(std::fabs(setOut.ssbo[i].y - heapOut.ssbo[i].y) < 1e-5F);
        REQUIRE(std::fabs(setOut.ssbo[i].z - heapOut.ssbo[i].z) < 1e-5F);
        REQUIRE(std::fabs(setOut.ssbo[i].w - heapOut.ssbo[i].w) < 1e-5F);
    }
    REQUIRE(setOut.storagePixels == heapOut.storagePixels);
}

TEST_CASE(
    "BindingSystem deferred slot retirement prevents use-after-free and hazards",
    "[rhi-binding-slot-retire-no-hazard]") {
    runRetireNoHazardBackend(BindingBackendPreference::DescriptorSet13, "rhi-binding-retire-13");
    runRetireNoHazardBackend(BindingBackendPreference::DescriptorHeap14, "rhi-binding-retire-14");
}
