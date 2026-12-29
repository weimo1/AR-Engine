#include "core/Diagnostics.h"
#include "rhi/Buffer.h"
#include "rhi/Device.h"
#include "rhi/Image.h"
#include "rhi/Sampler.h"
#include "vulkan/core/RhiAccess.h"
#include "vulkan/resources/ImageStore.h"

#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <string>
#include <unordered_set>
#include <vector>

#include <catch2/catch_test_macros.hpp>

namespace {

namespace core = ar::core;
namespace rhi = ar::rhi;
namespace fs = std::filesystem;

fs::path testOutputRoot() {
    char* buffer = nullptr;
    std::size_t size = 0u;
    if (::_dupenv_s(&buffer, &size, "AR_TEST_OUTPUT_ROOT") == 0 && buffer != nullptr) {
        fs::path root(buffer);
        std::free(buffer);
        return root;
    }
#if defined(AR_DEFAULT_TEST_OUTPUT_ROOT)
    return fs::path(AR_DEFAULT_TEST_OUTPUT_ROOT);
#else
    return fs::current_path() / "build" / "test-output";
#endif
}

fs::path freshRunDir(const std::string& runId) {
    const fs::path dir = testOutputRoot() / "rhi-v2" / runId;
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return dir;
}

std::unique_ptr<core::DiagnosticSession> makeDiag(const fs::path& dir, const std::string& runId) {
    core::DiagnosticConfig cfg;
    cfg.outputRoot = dir;
    cfg.runId = runId;
    cfg.minLevel = core::LogLevel::Info;

    core::RunSummaryIdentity id;
    id.buildId = "rhi-v2-p2b";
    id.inputHash = "rhi-v2-p2b";
    id.configuration = "Test";
    id.source.revision = "test";
    id.source.dirty = false;

    auto session = core::DiagnosticSession::create(std::move(cfg), std::move(id));
    REQUIRE(session);
    return std::move(*session);
}

void finishDiag(core::DiagnosticSession& diag, const std::string& runId) {
    core::RunSummaryInput input;
    input.runId = runId;
    input.identity.buildId = "rhi-v2-p2b";
    input.identity.inputHash = "rhi-v2-p2b";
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

std::unique_ptr<rhi::Device> createTestDevice(core::DiagnosticSession& diag) {
    rhi::DeviceDesc desc;
    desc.requestedApi = rhi::kApiVersion1_4;
    desc.bindingBackend = rhi::BindingBackendPreference::Auto;
    desc.maxFramesInFlight = 2u;
    auto dev = rhi::Device::create(desc, diag);
    INFO((dev ? "" : dev.error().error.message));
    REQUIRE(dev);
    return std::move(*dev);
}

TEST_CASE(
    "P2b BufferStore, multi-mip/layer/cube/depth ImageStore, ViewCache dedup, and per-subresource "
    "state publication",
    "[rhi-resource-multimip-and-view-cache]") {
    const std::string runId = "rhi-resource-multimip-and-view-cache";
    const fs::path dir = freshRunDir(runId);
    auto diag = makeDiag(dir, runId);
    auto dev = createTestDevice(*diag);

    auto& buffers = dev->buffers();
    auto& images = dev->images();

    // 1. BufferStore validation, persistent mapping, BDA, and retirement
    {
        CHECK_FALSE(buffers.create(rhi::BufferDesc{0u, rhi::BufferUsage::StorageBuffer}));
        CHECK_FALSE(buffers.create(rhi::BufferDesc{64u, rhi::BufferUsage::None}));

        rhi::BufferDesc hostDesc;
        hostDesc.size = 256u;
        hostDesc.usage = rhi::BufferUsage::UniformBuffer | rhi::BufferUsage::TransferSrc;
        hostDesc.memory = rhi::MemoryDomain::CpuToGpu;
        hostDesc.debugName = "TestHostUbo";
        auto hostBuf = buffers.create(hostDesc);
        REQUIRE(hostBuf);
        CHECK(buffers.isValid(*hostBuf));
        CHECK(buffers.mappedSpan(*hostBuf).size() == 256u);

        const std::array<std::byte, 4> payload{
            std::byte{0x12}, std::byte{0x34}, std::byte{0x56}, std::byte{0x78}};
        REQUIRE(buffers.write(*hostBuf, 32u, payload));
        std::array<std::byte, 4> readBack{};
        REQUIRE(buffers.read(*hostBuf, 32u, readBack));
        CHECK(readBack == payload);
        CHECK_FALSE(buffers.write(*hostBuf, 254u, payload));

        rhi::BufferDesc gpuDesc;
        gpuDesc.size = 1024u;
        gpuDesc.usage = rhi::BufferUsage::StorageBuffer | rhi::BufferUsage::TransferDst |
                        rhi::BufferUsage::ShaderDeviceAddress;
        gpuDesc.memory = rhi::MemoryDomain::DeviceLocal;
        gpuDesc.debugName = "TestGpuSsbo";
        auto gpuBuf = buffers.create(gpuDesc);
        REQUIRE(gpuBuf);
        CHECK(buffers.mappedSpan(*gpuBuf).empty());
        CHECK_FALSE(buffers.write(*gpuBuf, 0u, payload));
        if (dev->caps().supportsBufferDeviceAddress) {
            CHECK(buffers.deviceAddress(*gpuBuf) != 0u);
        }

        REQUIRE(buffers.destroy(*hostBuf));
        CHECK_FALSE(buffers.isValid(*hostBuf));
        CHECK_FALSE(buffers.destroy(*hostBuf));
        CHECK_FALSE(buffers.write(*hostBuf, 0u, payload));
        REQUIRE(buffers.destroy(*gpuBuf));
    }

    // 2. ImageStore multi-mip HDR 2D, 2D Array, Cube, Depth-Stencil, and invalid descs
    {
        CHECK_FALSE(images.create(
            rhi::ImageDesc{.format = rhi::Format::Rgba8Unorm, .width = 0u, .height = 16u}));
        CHECK_FALSE(images.create(
            rhi::ImageDesc{.format = rhi::Format::Undefined, .width = 16u, .height = 16u}));
        CHECK_FALSE(images.create(
            rhi::ImageDesc{
                .format = rhi::Format::Rgba8Unorm, .width = 8u, .height = 8u, .mipLevels = 10u}));
        CHECK_FALSE(images.create(
            rhi::ImageDesc{
                .type = rhi::ImageType::ImageCube,
                .format = rhi::Format::Rgba16Float,
                .width = 16u,
                .height = 16u,
                .arrayLayers = 5u}));

        // Multi-mip HDR 2D image with mutable format support
        rhi::ImageDesc hdrDesc;
        hdrDesc.type = rhi::ImageType::Image2D;
        hdrDesc.format = rhi::Format::Rgba8Unorm;
        hdrDesc.width = 64u;
        hdrDesc.height = 64u;
        hdrDesc.mipLevels = 4u;
        hdrDesc.arrayLayers = 1u;
        hdrDesc.usage = rhi::ImageUsage::Sampled | rhi::ImageUsage::TransferDst |
                        rhi::ImageUsage::ColorAttachment | rhi::ImageUsage::MutableFormat;
        hdrDesc.debugName = "TestMultiMip2D";
        auto mipImg = images.create(hdrDesc);
        REQUIRE(mipImg);
        const auto mipInfo = images.info(*mipImg);
        REQUIRE(mipInfo.has_value());
        CHECK(mipInfo->mipLevels == 4u);

        // ViewCache deduplication for default view, mip sub-views, and sRGB format override
        auto def1 = images.getDefaultView(*mipImg);
        auto def2 = images.getDefaultView(*mipImg);
        REQUIRE(def1);
        REQUIRE(def2);
        CHECK(*def1 == *def2);

        const rhi::SubresourceRange mip0Range{rhi::ImageAspect::Color, 0u, 1u, 0u, 1u};
        const rhi::SubresourceRange mip2Range{rhi::ImageAspect::Color, 2u, 1u, 0u, 1u};
        auto vMip0A = images.getOrCreateSubView(*mipImg, mip0Range);
        auto vMip0B = images.getOrCreateSubView(*mipImg, mip0Range);
        auto vMip2 = images.getOrCreateSubView(*mipImg, mip2Range);
        auto vSrgb = images.getOrCreateSubView(*mipImg, mip0Range, rhi::Format::Rgba8Srgb);
        REQUIRE(vMip0A);
        REQUIRE(vMip0B);
        REQUIRE(vMip2);
        REQUIRE(vSrgb);
        CHECK(*vMip0A == *vMip0B);
        CHECK(*vMip0A != *vMip2);
        CHECK(*vMip0A != *vSrgb);

        // Per-(aspect, mip, layer) TrackedResourceState:
        // Initial state is Undefined; uncommitted deltas do NOT alter committed state;
        // publishSubmittedStates updates only covered subresources and coalesces snapshots.
        for (std::uint32_t m = 0u; m < 4u; ++m) {
            const auto st = images.querySubresourceState(*mipImg, rhi::ImageAspect::Color, m, 0u);
            REQUIRE(st.has_value());
            CHECK(st->layout == rhi::ImageLayout::Undefined);
        }

        const rhi::SyncPoint sp1{0u, 11u};
        const std::array<rhi::ImageStateDelta, 2> deltas{
            rhi::ImageStateDelta{
                *mipImg,
                mip0Range,
                rhi::SubresourceState{
                    rhi::ImageLayout::ShaderReadOnly,
                    rhi::PipelineStage::FragmentShader,
                    rhi::AccessFlags::ShaderSampledRead,
                    dev->caps().graphicsQueueFamily,
                    sp1}},
            rhi::ImageStateDelta{
                *mipImg,
                rhi::SubresourceRange{rhi::ImageAspect::Color, 1u, 2u, 0u, 1u},
                rhi::SubresourceState{
                    rhi::ImageLayout::TransferDst,
                    rhi::PipelineStage::Transfer,
                    rhi::AccessFlags::TransferWrite,
                    dev->caps().graphicsQueueFamily,
                    sp1}},
        };
        // Simulate aborted recording: before publishSubmittedStates, authoritative state is
        // unchanged
        CHECK(
            images.querySubresourceState(*mipImg, rhi::ImageAspect::Color, 0u, 0u)->layout ==
            rhi::ImageLayout::Undefined);

        // Now publish via internal submission path (as QueueScheduler::submit() does)
        ar::rhi::detail::RhiAccess::impl(images).publishSubmittedStates(deltas);
        CHECK(
            images.querySubresourceState(*mipImg, rhi::ImageAspect::Color, 0u, 0u)->layout ==
            rhi::ImageLayout::ShaderReadOnly);
        CHECK(
            images.querySubresourceState(*mipImg, rhi::ImageAspect::Color, 1u, 0u)->layout ==
            rhi::ImageLayout::TransferDst);
        CHECK(
            images.querySubresourceState(*mipImg, rhi::ImageAspect::Color, 2u, 0u)->layout ==
            rhi::ImageLayout::TransferDst);
        CHECK(
            images.querySubresourceState(*mipImg, rhi::ImageAspect::Color, 3u, 0u)->layout ==
            rhi::ImageLayout::Undefined);

        // Snapshot coalesces mip 1..2 into a single span -> 3 spans total (mip 0, mips 1..2, mip 3)
        const auto snapshot = images.snapshotStates(*mipImg);
        REQUIRE(snapshot.size() == 3u);
        CHECK(snapshot[0].range.baseMipLevel == 0u);
        CHECK(snapshot[0].range.levelCount == 1u);
        CHECK(snapshot[1].range.baseMipLevel == 1u);
        CHECK(snapshot[1].range.levelCount == 2u);
        CHECK(snapshot[2].range.baseMipLevel == 3u);
        CHECK(snapshot[2].range.levelCount == 1u);

        // Multi-mip Cubemap (6 layers, 5 mips, RGBA16F)
        rhi::ImageDesc cubeDesc;
        cubeDesc.type = rhi::ImageType::ImageCube;
        cubeDesc.format = rhi::Format::Rgba16Float;
        cubeDesc.width = 16u;
        cubeDesc.height = 16u;
        cubeDesc.mipLevels = 5u;
        cubeDesc.arrayLayers = 6u;
        cubeDesc.usage = rhi::ImageUsage::Sampled | rhi::ImageUsage::TransferDst;
        cubeDesc.debugName = "TestEnvCube";
        auto cubeImg = images.create(cubeDesc);
        REQUIRE(cubeImg);
        auto cubeDefault = images.getDefaultView(*cubeImg);
        REQUIRE(cubeDefault);
        auto cubeFace3Mip2 = images.getOrCreateSubView(
            *cubeImg,
            rhi::SubresourceRange{rhi::ImageAspect::Color, 2u, 1u, 3u, 1u},
            rhi::Format::Undefined,
            rhi::ImageViewType::View2D);
        REQUIRE(cubeFace3Mip2);
        CHECK(*cubeFace3Mip2 != *cubeDefault);

        // Depth-only + Depth-Stencil independent aspect tracking
        rhi::ImageDesc depthDesc;
        depthDesc.type = rhi::ImageType::Image2D;
        depthDesc.format = rhi::Format::D32SfloatS8Uint;
        depthDesc.width = 32u;
        depthDesc.height = 32u;
        depthDesc.mipLevels = 1u;
        depthDesc.arrayLayers = 1u;
        depthDesc.usage = rhi::ImageUsage::DepthStencilAttachment | rhi::ImageUsage::Sampled;
        auto dsImg = images.create(depthDesc);
        if (!dsImg) {
            depthDesc.format = rhi::Format::D32Sfloat;
            dsImg = images.create(depthDesc);
        }
        REQUIRE(dsImg);
        REQUIRE(images.getDefaultView(*dsImg));
        if (images.info(*dsImg)->format == rhi::Format::D32SfloatS8Uint) {
            const std::array<rhi::ImageStateDelta, 1> depthOnlyDelta{rhi::ImageStateDelta{
                *dsImg,
                rhi::SubresourceRange{rhi::ImageAspect::Depth, 0u, 1u, 0u, 1u},
                rhi::SubresourceState{
                    rhi::ImageLayout::DepthStencilReadOnly,
                    rhi::PipelineStage::FragmentShader,
                    rhi::AccessFlags::ShaderSampledRead,
                    dev->caps().graphicsQueueFamily,
                    sp1}}};
            ar::rhi::detail::RhiAccess::impl(images).publishSubmittedStates(depthOnlyDelta);
            CHECK(
                images.querySubresourceState(*dsImg, rhi::ImageAspect::Depth, 0u, 0u)->layout ==
                rhi::ImageLayout::DepthStencilReadOnly);
            CHECK(
                images.querySubresourceState(*dsImg, rhi::ImageAspect::Stencil, 0u, 0u)->layout ==
                rhi::ImageLayout::Undefined);
        }

        REQUIRE(images.destroy(*dsImg));
        REQUIRE(images.destroy(*cubeImg));
        REQUIRE(images.destroy(*mipImg));
    }

    REQUIRE(dev->beginFrame());
    const auto closed = dev->close();
    CHECK(closed.closed);
    CHECK(closed.resourcesReleased);
    CHECK(closed.errors.empty());
    CHECK_FALSE(hasValidationError(*diag));
    finishDiag(*diag, runId);
}

TEST_CASE(
    "P2b SamplerLibrary 8 presets and canonical Hash64 deduplication",
    "[rhi-sampler-presets-dedup]") {
    const std::string runId = "rhi-sampler-presets-dedup";
    const fs::path dir = freshRunDir(runId);
    auto diag = makeDiag(dir, runId);
    auto dev = createTestDevice(*diag);

    auto& samplers = dev->samplers();

    // 1. All 8 presets are valid at startup
    std::unordered_set<rhi::SamplerHandle> presetSet;
    for (std::size_t i = 0u; i < static_cast<std::size_t>(rhi::SamplerPreset::Count); ++i) {
        const auto h = samplers.preset(static_cast<rhi::SamplerPreset>(i));
        REQUIRE(h.valid());
        CHECK(samplers.isValid(h));
        CHECK(samplers.desc(h).has_value());
        presetSet.insert(h);
    }
    // If anisotropy is supported, all 8 presets are distinct; otherwise LinearAnisoRepeat
    // normalizes to LinearRepeat (7 distinct).
    const std::size_t expectedUniquePresets = dev->caps().supportsSamplerAnisotropy ? 8u : 7u;
    CHECK(presetSet.size() == expectedUniquePresets);
    CHECK(samplers.liveCount() == expectedUniquePresets);

    // 2. Identical descriptor (including -0.0F normalization & ignored borderColor) deduplicates
    const std::size_t countBefore = samplers.liveCount();
    rhi::SamplerDesc linearRepeatA;
    linearRepeatA.magFilter = rhi::Filter::Linear;
    linearRepeatA.minFilter = rhi::Filter::Linear;
    linearRepeatA.mipmapMode = rhi::SamplerMipmapMode::Linear;
    linearRepeatA.addressU = linearRepeatA.addressV = linearRepeatA.addressW =
        rhi::SamplerAddressMode::Repeat;
    linearRepeatA.mipLodBias = -0.0F;
    linearRepeatA.borderColor = rhi::BorderColor::FloatOpaqueWhite; // ignored for Repeat

    auto dedupHandle = samplers.getOrCreate(linearRepeatA);
    REQUIRE(dedupHandle);
    CHECK(*dedupHandle == samplers.preset(rhi::SamplerPreset::LinearRepeat));
    CHECK(samplers.liveCount() == countBefore);

    // 3. Distinct descriptor allocates exactly one new sampler and deduplicates on repeat
    rhi::SamplerDesc custom;
    custom.magFilter = rhi::Filter::Nearest;
    custom.minFilter = rhi::Filter::Linear;
    custom.addressU = rhi::SamplerAddressMode::MirroredRepeat;
    custom.addressV = rhi::SamplerAddressMode::MirroredRepeat;
    custom.addressW = rhi::SamplerAddressMode::MirroredRepeat;
    custom.minLod = 1.0F;
    custom.maxLod = 4.0F;
    auto customA = samplers.getOrCreate(custom);
    auto customB = samplers.getOrCreate(custom);
    REQUIRE(customA);
    REQUIRE(customB);
    CHECK(*customA == *customB);
    CHECK(*customA != samplers.preset(rhi::SamplerPreset::LinearRepeat));
    CHECK(samplers.liveCount() == countBefore + 1u);

    // 4. Invalid descriptors rejected cleanly
    rhi::SamplerDesc badLod;
    badLod.minLod = 5.0F;
    badLod.maxLod = 2.0F;
    CHECK_FALSE(samplers.getOrCreate(badLod));

    rhi::SamplerDesc badNan;
    badNan.mipLodBias = std::numeric_limits<float>::quiet_NaN();
    CHECK_FALSE(samplers.getOrCreate(badNan));

    rhi::SamplerDesc badAniso;
    badAniso.maxAnisotropy = 0.5F;
    CHECK_FALSE(samplers.getOrCreate(badAniso));

    const auto closed = dev->close();
    CHECK(closed.closed);
    CHECK(closed.resourcesReleased);
    CHECK(closed.errors.empty());
    CHECK_FALSE(hasValidationError(*diag));
    finishDiag(*diag, runId);
}

TEST_CASE(
    "P2b ImageStore destroy cascades to all cached & explicit dependent views under RetireQueue",
    "[rhi-image-destroy-cascade-views]") {
    const std::string runId = "rhi-image-destroy-cascade-views";
    const fs::path dir = freshRunDir(runId);
    auto diag = makeDiag(dir, runId);
    auto dev = createTestDevice(*diag);

    auto& images = dev->images();
    auto& rq = dev->retireQueue();
    const std::size_t baseImages = images.liveImageCount();
    const std::size_t baseViews = images.liveViewCount();

    rhi::ImageDesc desc;
    desc.type = rhi::ImageType::Image2D;
    desc.format = rhi::Format::Rgba8Unorm;
    desc.width = 32u;
    desc.height = 32u;
    desc.mipLevels = 3u;
    desc.arrayLayers = 2u;
    desc.usage = rhi::ImageUsage::Sampled | rhi::ImageUsage::TransferDst;
    desc.debugName = "CascadeParent";

    auto img = images.create(desc);
    REQUIRE(img);
    auto vDef = images.getDefaultView(*img);
    auto vSub0 = images.getOrCreateSubView(
        *img,
        rhi::SubresourceRange{rhi::ImageAspect::Color, 0u, 1u, 0u, 1u},
        rhi::Format::Undefined,
        rhi::ImageViewType::View2D);
    auto vSub1 = images.getOrCreateSubView(
        *img,
        rhi::SubresourceRange{rhi::ImageAspect::Color, 1u, 1u, 1u, 1u},
        rhi::Format::Undefined,
        rhi::ImageViewType::View2D);
    auto vExplicit = images.createView(
        rhi::ImageViewDesc{
            .image = *img,
            .viewType = rhi::ImageViewType::View2DArray,
            .format = rhi::Format::Undefined,
            .range = rhi::SubresourceRange{rhi::ImageAspect::Color, 0u, 2u, 0u, 2u},
            .debugName = "ExplicitArrayView",
        });
    REQUIRE(vDef);
    REQUIRE(vSub0);
    REQUIRE(vSub1);
    REQUIRE(vExplicit);
    CHECK(images.liveImageCount() == baseImages + 1u);
    CHECK(images.liveViewCount() == baseViews + 4u);

    // Explicit early destroyView removes only that view; recreating subview yields fresh handle
    REQUIRE(images.destroyView(*vSub1));
    CHECK_FALSE(images.isViewValid(*vSub1));
    CHECK(images.liveViewCount() == baseViews + 3u);
    auto vSub1New = images.getOrCreateSubView(
        *img,
        rhi::SubresourceRange{rhi::ImageAspect::Color, 1u, 1u, 1u, 1u},
        rhi::Format::Undefined,
        rhi::ImageViewType::View2D);
    REQUIRE(vSub1New);
    CHECK(*vSub1New != *vSub1);
    CHECK(images.liveViewCount() == baseViews + 4u);

    // Pin parent image & default view as if referenced by an active command recording
    const auto resolvedImg = ar::rhi::detail::RhiAccess::impl(images).resolveImage(*img);
    const auto resolvedDef = ar::rhi::detail::RhiAccess::impl(images).resolveView(*vDef);
    REQUIRE(resolvedImg.has_value());
    REQUIRE(resolvedDef.has_value());
    rq.pinForRecording(resolvedImg->retireId);
    rq.pinForRecording(resolvedDef->retireId);

    // Destroy parent image while recording holds pins:
    // All CPU handles MUST immediately become invalid, while GPU objects stay alive in RetireQueue.
    REQUIRE(images.destroy(*img));
    CHECK_FALSE(images.isValid(*img));
    CHECK_FALSE(images.isViewValid(*vDef));
    CHECK_FALSE(images.isViewValid(*vSub0));
    CHECK_FALSE(images.isViewValid(*vSub1New));
    CHECK_FALSE(images.isViewValid(*vExplicit));
    CHECK(images.liveImageCount() == baseImages);
    CHECK(images.liveViewCount() == baseViews);
    CHECK_FALSE(images.getDefaultView(*img));
    CHECK_FALSE(images.destroy(*img));

    // Even after beginFrame(), pinned parent & default view stay alive
    REQUIRE(dev->beginFrame());
    CHECK(rq.isTracked(resolvedImg->retireId));
    CHECK(rq.isTracked(resolvedDef->retireId));

    // Submit empty graphics SyncPoint, unpin with use point, wait, and reclaim via beginFrame()
    auto sp = dev->queues().submitEmptySignal(rhi::QueueType::Graphics);
    REQUIRE(sp);
    rq.unpinAndRecordUse(resolvedImg->retireId, *sp);
    rq.unpinAndRecordUse(resolvedDef->retireId, *sp);
    dev->endFrame(*sp);
    REQUIRE(dev->queues().wait(*sp));
    REQUIRE(dev->beginFrame());
    CHECK_FALSE(rq.isTracked(resolvedImg->retireId));
    CHECK_FALSE(rq.isTracked(resolvedDef->retireId));
    CHECK(rq.pendingRetireCount() == 0u);

    const auto closed = dev->close();
    CHECK(closed.closed);
    CHECK(closed.resourcesReleased);
    CHECK(closed.errors.empty());
    CHECK_FALSE(hasValidationError(*diag));
    finishDiag(*diag, runId);
}

} // namespace
