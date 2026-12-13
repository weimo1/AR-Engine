#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "core/Diagnostics.h"
#include "core/Uuid.h"
#include "platform/Window.h"
#include "rhi/Binding.h"
#include "rhi/Buffer.h"
#include "rhi/CommandContext.h"
#include "rhi/Device.h"
#include "rhi/GpuTimings.h"
#include "rhi/Image.h"
#include "rhi/Pipeline.h"
#include "rhi/Readback.h"
#include "rhi/Sampler.h"
#include "rhi/Shader.h"
#include "rhi/Swapchain.h"
#include "rhi/Uploader.h"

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

struct ParityUboData {
    std::array<float, 4> tint{1.0F, 1.0F, 1.0F, 1.0F};
    std::array<float, 4> bias{0.0F, 0.0F, 0.0F, 0.0F};
};

struct QuadPushData {
    std::uint32_t sampledImageSlot = 0u;
    std::uint32_t samplerSlot = 0u;
    std::uint32_t pad0 = 0u;
    std::uint32_t pad1 = 0u;
};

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
    id.buildId = "rhi-v2-p2e";
    id.inputHash = "rhi-v2-p2e";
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
    input.identity.buildId = "rhi-v2-p2e";
    input.identity.inputHash = "rhi-v2-p2e";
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

std::unique_ptr<Device> createDevice(
    BindingBackendPreference pref,
    core::DiagnosticSession& diag,
    bool enableSwapchain = false,
    std::vector<std::string> extraInstExts = {}) {
    DeviceDesc desc{};
    desc.requestedApi =
        (pref == BindingBackendPreference::DescriptorSet13) ? kApiVersion1_3 : kApiVersion1_4;
    desc.bindingBackend = pref;
    desc.enableValidation = true;
    desc.enableSwapchain = enableSwapchain;
    desc.requiredInstanceExtensions = std::move(extraInstExts);
    auto dev = Device::create(desc, diag);
    if (!dev.has_value()) {
        INFO("Device::create failed: " << dev.error().error.message);
        REQUIRE(dev.has_value());
    }
    return std::move(*dev);
}

struct OffscreenResult {
    std::vector<std::byte> mip0Pixels;
    std::vector<std::byte> mip1Pixels;
};

OffscreenResult runOffscreenComputeAndGraphics(BindingBackendPreference pref, const char* tag) {
    const auto dir = scratchDirFor(tag);
    auto diag = openDiagnostics(dir, tag);
    auto device = createDevice(pref, *diag);

    auto cmd = device->createCommandContext(QueueType::Graphics);
    REQUIRE(cmd.has_value());

    // Load shared Compute + Graphics SPIR-V binaries (identical across 1.3 Set and 1.4 Heap).
    ShaderMeta compMeta{};
    compMeta.id = core::NameId::fromLiteral("rhi_bindless_parity.comp");
    compMeta.stage = ShaderStage::Compute;
    compMeta.pushConstantBytes = sizeof(ParityPushData);
    auto compShader = device->shaders().createFromFile(
        std::filesystem::path(AR_BINDLESS_PARITY_SHADER), compMeta);
    REQUIRE(compShader.has_value());

    ShaderMeta vertMeta{};
    vertMeta.id = core::NameId::fromLiteral("rhi_offscreen_quad.vert");
    vertMeta.stage = ShaderStage::Vertex;
    auto vertShader = device->shaders().createFromFile(
        std::filesystem::path(AR_OFFSCREEN_QUAD_VERT_SHADER), vertMeta);
    REQUIRE(vertShader.has_value());

    ShaderMeta fragMeta{};
    fragMeta.id = core::NameId::fromLiteral("rhi_offscreen_quad.frag");
    fragMeta.stage = ShaderStage::Fragment;
    fragMeta.pushConstantBytes = sizeof(QuadPushData);
    fragMeta.colorOutputCount = 1u;
    auto fragShader = device->shaders().createFromFile(
        std::filesystem::path(AR_OFFSCREEN_QUAD_FRAG_SHADER), fragMeta);
    REQUIRE(fragShader.has_value());

    auto compPipe = device->pipelines().getOrCreateComputePipeline(
        ComputePipelineDesc{*compShader, {}, "offscreen.compute"});
    REQUIRE(compPipe.has_value());

    GraphicsPipelineDesc gfxDesc{};
    gfxDesc.vertexShader = *vertShader;
    gfxDesc.fragmentShader = *fragShader;
    gfxDesc.raster.cullMode = CullMode::None;
    gfxDesc.colorFormatCount = 1u;
    gfxDesc.colorFormats[0] = Format::Rgba8Unorm;
    gfxDesc.debugName = "offscreen.quad";
    auto gfxPipe = device->pipelines().getOrCreateGraphicsPipeline(gfxDesc);
    REQUIRE(gfxPipe.has_value());
    // Cache hit verification
    auto gfxPipe2 = device->pipelines().getOrCreateGraphicsPipeline(gfxDesc);
    REQUIRE(gfxPipe2.has_value());
    REQUIRE(*gfxPipe2 == *gfxPipe);

    // 4x1 RGBA8 intermediate texture written by Compute, sampled by Graphics.
    auto stripeImg = device->images().create(
        ImageDesc{
            ImageType::Image2D,
            Format::Rgba8Unorm,
            4u,
            1u,
            1u,
            1u,
            1u,
            SampleCount::Count1,
            ImageUsage::Storage | ImageUsage::Sampled,
            "offscreen.stripe"});
    REQUIRE(stripeImg.has_value());
    auto stripeView = device->images().getDefaultView(*stripeImg);
    REQUIRE(stripeView.has_value());
    auto stripeStorageBind = device->binding().registerStorageImage(*stripeView);
    auto stripeSampledBind = device->binding().registerSampledImage(*stripeView);
    REQUIRE(stripeStorageBind.has_value());
    REQUIRE(stripeSampledBind.has_value());

    auto scratchSsbo = device->buffers().create(
        BufferDesc{64u, BufferUsage::StorageBuffer, MemoryDomain::DeviceLocal, "offscreen.ssbo"});
    REQUIRE(scratchSsbo.has_value());
    auto ssboBind = device->binding().registerStorageBuffer(*scratchSsbo);
    REQUIRE(ssboBind.has_value());

    // 4 UBOs producing pure Red, Green, Blue, White stripes from default white slot 0 texture!
    const std::array<ParityUboData, 4> stripeUbos{{
        {{1.0F, 0.0F, 0.0F, 1.0F}, {0.0F, 0.0F, 0.0F, 0.0F}}, // red
        {{0.0F, 1.0F, 0.0F, 1.0F}, {0.0F, 0.0F, 0.0F, 0.0F}}, // green
        {{0.0F, 0.0F, 1.0F, 1.0F}, {0.0F, 0.0F, 0.0F, 0.0F}}, // blue
        {{1.0F, 1.0F, 1.0F, 1.0F}, {0.0F, 0.0F, 0.0F, 0.0F}}, // white
    }};
    std::array<BufferHandle, 4> uboBufs{};
    std::array<BindingInfo, 4> uboBinds{};
    for (std::size_t i = 0u; i < 4u; ++i) {
        auto ub = device->buffers().create(
            BufferDesc{
                sizeof(ParityUboData),
                BufferUsage::UniformBuffer,
                MemoryDomain::CpuToGpu,
                "offscreen.ubo"});
        REQUIRE(ub.has_value());
        REQUIRE(device->buffers()
                    .write(*ub, 0u, std::as_bytes(std::span{&stripeUbos[i], 1u}))
                    .has_value());
        auto bi = device->binding().registerUniformBuffer(*ub);
        REQUIRE(bi.has_value());
        uboBufs[i] = *ub;
        uboBinds[i] = *bi;
    }

    auto pointSampBind =
        device->binding().registerSampler(device->samplers().preset(SamplerPreset::PointClamp));
    REQUIRE(pointSampBind.has_value());

    // 64x64 2-mip offscreen render target (ColorAttachment + TransferSrc + TransferDst + Sampled)
    auto rtImg = device->images().create(
        ImageDesc{
            ImageType::Image2D,
            Format::Rgba8Unorm,
            64u,
            64u,
            1u,
            2u,
            1u,
            SampleCount::Count1,
            ImageUsage::ColorAttachment | ImageUsage::TransferSrc | ImageUsage::TransferDst |
                ImageUsage::Sampled,
            "offscreen.rt"});
    REQUIRE(rtImg.has_value());
    auto rtMip0View = device->images().getOrCreateSubView(
        *rtImg, SubresourceRange{ImageAspect::Color, 0u, 1u, 0u, 1u});
    REQUIRE(rtMip0View.has_value());

    // 1. Verify discarded CommandContext NEVER mutates ImageStore committed subresource state!
    REQUIRE((*cmd)->begin().has_value());
    {
        const ImageBarrier dummyBar{
            *rtImg,
            SubresourceRange{ImageAspect::Color, 0u, 1u, 0u, 1u},
            ImageLayout::Undefined,
            ImageLayout::ColorAttachment,
            PipelineStage::None,
            AccessFlags::None,
            PipelineStage::ColorAttachmentOutput,
            AccessFlags::ColorAttachmentWrite};
        (*cmd)->barrier({}, std::span{&dummyBar, 1u});
    }
    (*cmd)->discard();
    const auto stateAfterDiscard =
        device->images().querySubresourceState(*rtImg, ImageAspect::Color, 0u, 0u);
    REQUIRE(stateAfterDiscard.has_value());
    REQUIRE(stateAfterDiscard->layout == ImageLayout::Undefined);

    // 2. Real Compute -> Barrier -> Graphics -> GenerateMipmaps command buffer!
    REQUIRE((*cmd)->begin().has_value());
    {
        ScopedDebugLabel frameLabel(**cmd, "OffscreenComputeGraphicsFrame");

        // Transition stripeImg -> General, rtImg mip0 -> ColorAttachment
        const std::array<ImageBarrier, 2> preBars{{
            {*stripeImg,
             SubresourceRange{ImageAspect::Color, 0u, 1u, 0u, 1u},
             ImageLayout::Undefined,
             ImageLayout::General,
             PipelineStage::None,
             AccessFlags::None,
             PipelineStage::ComputeShader,
             AccessFlags::ShaderStorageWrite},
            {*rtImg,
             SubresourceRange{ImageAspect::Color, 0u, 1u, 0u, 1u},
             ImageLayout::Undefined,
             ImageLayout::ColorAttachment,
             PipelineStage::None,
             AccessFlags::None,
             PipelineStage::ColorAttachmentOutput,
             AccessFlags::ColorAttachmentWrite},
        }};
        (*cmd)->barrier({}, preBars);

        // Pass 1: Compute writes 4 distinct stripes
        {
            ScopedGpuPass pass(
                **cmd, core::NameId::fromLiteral("ComputeStripes"), "ComputeStripes");
            (*cmd)->bindPipeline(*compPipe);
            (*cmd)->bindGlobalResources();
            for (std::uint32_t i = 0u; i < 4u; ++i) {
                const ParityPushData pc{
                    kBindlessDefaultSlot,
                    stripeStorageBind->shaderIndex,
                    ssboBind->shaderIndex,
                    uboBinds[i].shaderIndex,
                    kBindlessDefaultSlot,
                    i,
                    0.5F,
                    0.5F};
                (*cmd)->pushConstants(pc);
                (*cmd)->dispatchThreads(1u, 1u, 1u, 1u, 1u, 1u);
            }
        }

        // Barrier: stripeImg General -> ShaderReadOnly for Fragment sampling
        const ImageBarrier stripeToSample{
            *stripeImg,
            SubresourceRange{ImageAspect::Color, 0u, 1u, 0u, 1u},
            ImageLayout::General,
            ImageLayout::ShaderReadOnly,
            PipelineStage::ComputeShader,
            AccessFlags::ShaderStorageWrite,
            PipelineStage::FragmentShader,
            AccessFlags::ShaderSampledRead};
        (*cmd)->barrier({}, std::span{&stripeToSample, 1u});

        // Pass 2: Graphics fullscreen quad renders stripes into 64x64 mip 0
        {
            ScopedGpuPass pass(
                **cmd, core::NameId::fromLiteral("FullscreenQuad"), "FullscreenQuad");
            ColorAttachmentInfo colorAtt{};
            colorAtt.view = *rtMip0View;
            colorAtt.layout = ImageLayout::ColorAttachment;
            colorAtt.loadOp = LoadOp::Clear;
            colorAtt.storeOp = StoreOp::Store;
            colorAtt.clearValue = {{0.0F, 0.0F, 0.0F, 1.0F}};

            RenderingInfo ri{};
            ri.renderArea = {{0, 0}, {64u, 64u}};
            ri.colorAttachments = std::span{&colorAtt, 1u};

            ScopedRendering rendering(**cmd, ri);
            (*cmd)->bindPipeline(*gfxPipe);
            (*cmd)->bindGlobalResources();
            (*cmd)->setViewport(Viewport{0.0F, 0.0F, 64.0F, 64.0F, 0.0F, 1.0F});
            (*cmd)->setScissor(Rect2D{{0, 0}, {64u, 64u}});
            const QuadPushData qpc{
                stripeSampledBind->shaderIndex, pointSampBind->shaderIndex, 0u, 0u};
            (*cmd)->pushConstants(qpc);
            (*cmd)->draw(3u);
        }

        // Pass 3: Generate mip 1 (32x32) and transition both mips to ShaderReadOnly
        {
            ScopedGpuPass pass(**cmd, core::NameId::fromLiteral("GenerateMips"), "GenerateMips");
            (*cmd)->generateMipmaps(
                *rtImg, ImageLayout::ColorAttachment, ImageLayout::ShaderReadOnly);
        }
    }

    auto sp = (*cmd)->submit();
    REQUIRE(sp.has_value());
    REQUIRE(device->queues().wait(*sp).has_value());

    // Committed ImageStore state must now reflect ShaderReadOnly on BOTH mip 0 and mip 1!
    for (std::uint32_t mip = 0u; mip < 2u; ++mip) {
        const auto st = device->images().querySubresourceState(*rtImg, ImageAspect::Color, mip, 0u);
        REQUIRE(st.has_value());
        REQUIRE(st->layout == ImageLayout::ShaderReadOnly);
    }

    // Readback mip 0 (64x64) and mip 1 (32x32)
    OffscreenResult out{};
    {
        ImageReadbackDesc rd0{};
        rd0.mipLevel = 0u;
        rd0.currentLayout = ImageLayout::Undefined; // auto-queries ImageStore committed state!
        auto rb0 = device->readback().readbackImage(*rtImg, rd0);
        REQUIRE(rb0.has_value());
        auto bytes0 = device->readback().wait(*rb0);
        REQUIRE(bytes0.has_value());
        REQUIRE(bytes0->size() == 64u * 64u * 4u);
        out.mip0Pixels = std::move(*bytes0);
    }
    {
        ImageReadbackDesc rd1{};
        rd1.mipLevel = 1u;
        rd1.currentLayout = ImageLayout::Undefined;
        auto rb1 = device->readback().readbackImage(*rtImg, rd1);
        REQUIRE(rb1.has_value());
        auto bytes1 = device->readback().wait(*rb1);
        REQUIRE(bytes1.has_value());
        REQUIRE(bytes1->size() == 32u * 32u * 4u);
        out.mip1Pixels = std::move(*bytes1);
    }

    // Verify 4 horizontal stripes at y=32 on mip 0: x=8 (Red), x=24 (Green), x=40 (Blue), x=56
    // (White)
    const auto pixelAt = [](const std::vector<std::byte>& buf,
                            std::uint32_t width,
                            std::uint32_t x,
                            std::uint32_t y) -> std::array<std::uint8_t, 4> {
        const std::size_t off = (static_cast<std::size_t>(y) * width + x) * 4u;
        return {
            std::to_integer<std::uint8_t>(buf[off + 0u]),
            std::to_integer<std::uint8_t>(buf[off + 1u]),
            std::to_integer<std::uint8_t>(buf[off + 2u]),
            std::to_integer<std::uint8_t>(buf[off + 3u])};
    };
    REQUIRE(
        pixelAt(out.mip0Pixels, 64u, 8u, 32u) == std::array<std::uint8_t, 4>{255u, 0u, 0u, 255u});
    REQUIRE(
        pixelAt(out.mip0Pixels, 64u, 24u, 32u) == std::array<std::uint8_t, 4>{0u, 255u, 0u, 255u});
    REQUIRE(
        pixelAt(out.mip0Pixels, 64u, 40u, 32u) == std::array<std::uint8_t, 4>{0u, 0u, 255u, 255u});
    REQUIRE(
        pixelAt(out.mip0Pixels, 64u, 56u, 32u) ==
        std::array<std::uint8_t, 4>{255u, 255u, 255u, 255u});

    // Verify mip 1 preserves all 4 stripe centers at (4,16), (12,16), (20,16), (28,16)
    REQUIRE(
        pixelAt(out.mip1Pixels, 32u, 4u, 16u) == std::array<std::uint8_t, 4>{255u, 0u, 0u, 255u});
    REQUIRE(
        pixelAt(out.mip1Pixels, 32u, 12u, 16u) == std::array<std::uint8_t, 4>{0u, 255u, 0u, 255u});
    REQUIRE(
        pixelAt(out.mip1Pixels, 32u, 20u, 16u) == std::array<std::uint8_t, 4>{0u, 0u, 255u, 255u});
    REQUIRE(
        pixelAt(out.mip1Pixels, 32u, 28u, 16u) ==
        std::array<std::uint8_t, 4>{255u, 255u, 255u, 255u});

    cmd->reset();
    const CloseResult closed = device->close();
    REQUIRE(closed.closed);
    REQUIRE(closed.resourcesReleased);
    REQUIRE(closed.errors.empty());
    REQUIRE_FALSE(hasValidationError(*diag));
    finishDiagnostics(*diag, tag);
    return out;
}

} // namespace

TEST_CASE(
    "CommandContext runs offscreen compute and graphics parity with zero hazards",
    "[rhi-cmd-offscreen-compute-and-graphics]") {
    const OffscreenResult setOut = runOffscreenComputeAndGraphics(
        BindingBackendPreference::DescriptorSet13, "rhi-cmd-offscreen-13");
    const OffscreenResult heapOut = runOffscreenComputeAndGraphics(
        BindingBackendPreference::DescriptorHeap14, "rhi-cmd-offscreen-14");

    REQUIRE(setOut.mip0Pixels == heapOut.mip0Pixels);
    REQUIRE(setOut.mip1Pixels == heapOut.mip1Pixels);
}

TEST_CASE(
    "GpuTimings records and harvests arbitrary dynamic pass names cleanly",
    "[rhi-gpu-timings-dynamic-passes]") {
    const auto dir = scratchDirFor("rhi-gpu-timings-dynamic");
    auto diag = openDiagnostics(dir, "rhi-gpu-timings-dynamic");
    auto device = createDevice(BindingBackendPreference::Auto, *diag);
    REQUIRE(device->caps().graphicsSupportsTimestamps);

    auto cmd = device->createCommandContext(QueueType::Graphics);
    REQUIRE(cmd.has_value());

    auto bufA = device->buffers().create(
        BufferDesc{
            4096u,
            BufferUsage::TransferDst | BufferUsage::TransferSrc,
            MemoryDomain::DeviceLocal,
            "ts.a"});
    auto bufB = device->buffers().create(
        BufferDesc{
            4096u,
            BufferUsage::TransferDst | BufferUsage::TransferSrc,
            MemoryDomain::DeviceLocal,
            "ts.b"});
    REQUIRE(bufA.has_value());
    REQUIRE(bufB.has_value());

    // Frame 1: 3 dynamic passes
    auto f1 = device->beginFrame();
    REQUIRE(f1.has_value());
    REQUIRE((*cmd)->begin().has_value());
    {
        ScopedGpuPass p0(**cmd, core::NameId::fromLiteral("AlphaFillPass"), "AlphaFillPass");
        (*cmd)->fillBuffer(*bufA, 0u, 4096u, 0x11223344u);
    }
    {
        const BufferBarrier bar{
            *bufA,
            0u,
            kWholeSize,
            PipelineStage::Transfer,
            AccessFlags::TransferWrite,
            PipelineStage::Transfer,
            AccessFlags::TransferRead};
        (*cmd)->barrier(std::span{&bar, 1u}, {});
        ScopedGpuPass p1(**cmd, core::NameId::fromLiteral("BetaCopyPass"), "BetaCopyPass");
        const BufferCopyRegion reg{0u, 0u, 4096u};
        (*cmd)->copyBuffer(*bufA, *bufB, std::span{&reg, 1u});
    }
    {
        const BufferBarrier bar{
            *bufB,
            0u,
            kWholeSize,
            PipelineStage::Transfer,
            AccessFlags::TransferWrite,
            PipelineStage::Transfer,
            AccessFlags::TransferWrite};
        (*cmd)->barrier(std::span{&bar, 1u}, {});
        ScopedGpuPass p2(**cmd, core::NameId::fromLiteral("GammaClearPass"), "GammaClearPass");
        (*cmd)->fillBuffer(*bufB, 0u, 4096u, 0u);
    }
    auto sp1 = (*cmd)->submit();
    REQUIRE(sp1.has_value());
    device->endFrame(*sp1);
    REQUIRE(device->queues().wait(*sp1).has_value());

    const GpuTimingFrame& t1 = device->harvestGpuTimings();
    REQUIRE(t1.available);
    REQUIRE(t1.submittedFrame == *f1);
    REQUIRE(t1.passes.size() == 3u);
    REQUIRE(t1.passes[0].passName == core::NameId::fromLiteral("AlphaFillPass"));
    REQUIRE(t1.passes[1].passName == core::NameId::fromLiteral("BetaCopyPass"));
    REQUIRE(t1.passes[2].passName == core::NameId::fromLiteral("GammaClearPass"));
    REQUIRE(std::isfinite(t1.totalGpuMs));
    REQUIRE(t1.totalGpuMs >= 0.0);
    for (const auto& p : t1.passes) {
        REQUIRE(std::isfinite(p.durationMs));
        REQUIRE(p.durationMs >= 0.0);
    }

    // Frame 2: 5 differently named passes (verifies clean reset & dynamic pass count!)
    auto f2 = device->beginFrame();
    REQUIRE(f2.has_value());
    REQUIRE((*cmd)->begin().has_value());
    const std::array<const char*, 5> names{
        "DynamicOne", "DynamicTwo", "DynamicThree", "DynamicFour", "DynamicFive"};
    for (std::size_t i = 0u; i < names.size(); ++i) {
        ScopedGpuPass p(**cmd, core::NameId::fromString(names[i]), names[i]);
        (*cmd)->fillBuffer(*bufA, 0u, 1024u, static_cast<std::uint32_t>(i + 1u));
        const BufferBarrier bar{
            *bufA,
            0u,
            kWholeSize,
            PipelineStage::Transfer,
            AccessFlags::TransferWrite,
            PipelineStage::Transfer,
            AccessFlags::TransferWrite};
        (*cmd)->barrier(std::span{&bar, 1u}, {});
    }
    auto sp2 = (*cmd)->submit();
    REQUIRE(sp2.has_value());
    device->endFrame(*sp2);
    REQUIRE(device->queues().wait(*sp2).has_value());

    // Begin frame 3 to verify automatic beginFrame() harvesting as well.
    auto f3 = device->beginFrame();
    REQUIRE(f3.has_value());
    const GpuTimingFrame& t2 = device->lastGpuTimings();
    REQUIRE(t2.available);
    REQUIRE(t2.submittedFrame == *f2);
    REQUIRE(t2.passes.size() == 5u);
    for (std::size_t i = 0u; i < names.size(); ++i) {
        REQUIRE(t2.passes[i].passName == core::NameId::fromString(names[i]));
        REQUIRE(t2.passes[i].debugName == names[i]);
        REQUIRE(std::isfinite(t2.passes[i].durationMs));
        REQUIRE(t2.passes[i].durationMs >= 0.0);
    }

    cmd->reset();
    const CloseResult closed = device->close();
    REQUIRE(closed.closed);
    REQUIRE(closed.resourcesReleased);
    REQUIRE(closed.errors.empty());
    REQUIRE_FALSE(hasValidationError(*diag));
    finishDiagnostics(*diag, "rhi-gpu-timings-dynamic");
}

TEST_CASE(
    "Swapchain handles repeated resize and present cycles with zero leaks",
    "[rhi-swapchain-resize-no-leak]") {
    const auto dir = scratchDirFor("rhi-swapchain-resize");
    auto diag = openDiagnostics(dir, "rhi-swapchain-resize");

    platform::WindowConfig winCfg{};
    winCfg.width = 256;
    winCfg.height = 256;
    winCfg.title = "AR RHI Swapchain Resize Test";
    winCfg.visible = false;
    auto window = platform::Window::open(winCfg);
    REQUIRE(window.has_value());
    auto instExts = (*window)->requiredInstanceExtensions();
    REQUIRE(instExts.has_value());

    auto device = createDevice(BindingBackendPreference::Auto, *diag, true, *instExts);
    const std::size_t baselineImages = device->images().liveImageCount();
    const std::size_t baselineViews = device->images().liveViewCount();

    SwapchainDesc swDesc{};
    swDesc.window = NativeWindowHandle{(*window)->nativeWin32Handle(), nullptr};
    const auto fb0 = (*window)->framebufferSize();
    swDesc.extent = {
        static_cast<std::uint32_t>(fb0.width > 0 ? fb0.width : 256),
        static_cast<std::uint32_t>(fb0.height > 0 ? fb0.height : 256)};
    swDesc.preferredPresentMode = PresentMode::Fifo;
    swDesc.preferredFormat = Format::Bgra8Srgb;

    auto swapchain = device->createSwapchain(swDesc);
    REQUIRE(swapchain.has_value());
    REQUIRE((*swapchain)->imageCount() >= 2u);

    auto cmd = device->createCommandContext(QueueType::Graphics);
    REQUIRE(cmd.has_value());

    const auto presentOneFrame = [&](float r, float g, float b) {
        auto frame = device->beginFrame();
        REQUIRE(frame.has_value());

        auto acq = (*swapchain)->acquireNextImage();
        REQUIRE(acq.has_value());
        if (acq->status == SwapchainStatus::OutOfDate) {
            const auto fb = (*window)->framebufferSize();
            auto resized = (*swapchain)
                               ->resize(
                                   {static_cast<std::uint32_t>(fb.width),
                                    static_cast<std::uint32_t>(fb.height)});
            REQUIRE(resized.has_value());
            acq = (*swapchain)->acquireNextImage();
            REQUIRE(acq.has_value());
        }
        REQUIRE(acq->usable());

        REQUIRE((*cmd)->begin().has_value());
        const ImageBarrier toColor{
            acq->image,
            SubresourceRange{ImageAspect::Color, 0u, 1u, 0u, 1u},
            ImageLayout::Undefined,
            ImageLayout::ColorAttachment,
            PipelineStage::ColorAttachmentOutput,
            AccessFlags::None,
            PipelineStage::ColorAttachmentOutput,
            AccessFlags::ColorAttachmentWrite};
        (*cmd)->barrier({}, std::span{&toColor, 1u});
        {
            ColorAttachmentInfo att{};
            att.view = acq->view;
            att.layout = ImageLayout::ColorAttachment;
            att.loadOp = LoadOp::Clear;
            att.storeOp = StoreOp::Store;
            att.clearValue = {{r, g, b, 1.0F}};
            RenderingInfo ri{};
            ri.renderArea = {{0, 0}, acq->extent};
            ri.colorAttachments = std::span{&att, 1u};
            ScopedRendering render(**cmd, ri);
        }
        const ImageBarrier toPresent{
            acq->image,
            SubresourceRange{ImageAspect::Color, 0u, 1u, 0u, 1u},
            ImageLayout::ColorAttachment,
            ImageLayout::PresentSrc,
            PipelineStage::ColorAttachmentOutput,
            AccessFlags::ColorAttachmentWrite,
            PipelineStage::BottomOfPipe,
            AccessFlags::None};
        (*cmd)->barrier({}, std::span{&toPresent, 1u});

        auto sp = (*cmd)->submit({}, swapchain->get());
        REQUIRE(sp.has_value());
        device->endFrame(*sp);

        auto pres = (*swapchain)->present(acq->imageIndex);
        REQUIRE(pres.has_value());
    };

    const std::array<Extent2D, 10> sizes{{
        {256u, 256u},
        {320u, 180u},
        {400u, 300u},
        {160u, 120u},
        {512u, 256u},
        {240u, 240u},
        {640u, 360u},
        {192u, 144u},
        {384u, 216u},
        {300u, 200u},
    }};

    HWND hwnd = static_cast<HWND>((*window)->nativeWin32Handle());
    for (std::size_t i = 0u; i < sizes.size(); ++i) {
        RECT rect{0, 0, static_cast<LONG>(sizes[i].width), static_cast<LONG>(sizes[i].height)};
        const DWORD style = static_cast<DWORD>(::GetWindowLongPtrW(hwnd, GWL_STYLE));
        const DWORD exStyle = static_cast<DWORD>(::GetWindowLongPtrW(hwnd, GWL_EXSTYLE));
        ::AdjustWindowRectEx(&rect, style, FALSE, exStyle);
        ::SetWindowPos(
            hwnd,
            nullptr,
            0,
            0,
            rect.right - rect.left,
            rect.bottom - rect.top,
            SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        (*window)->pollEvents();

        const auto fb = (*window)->framebufferSize();
        const Extent2D target{
            static_cast<std::uint32_t>(fb.width > 0 ? fb.width : sizes[i].width),
            static_cast<std::uint32_t>(fb.height > 0 ? fb.height : sizes[i].height)};
        auto resized = (*swapchain)->resize(target);
        REQUIRE(resized.has_value());
        REQUIRE(*resized == SwapchainStatus::Ok);
        REQUIRE((*swapchain)->extent().width > 0u);
        REQUIRE((*swapchain)->extent().height > 0u);

        // Live images & views MUST NOT grow across resizes!
        REQUIRE(device->caps().supportsSwapchainMaintenance1);
        REQUIRE(device->images().liveImageCount() == baselineImages + (*swapchain)->imageCount());
        REQUIRE(device->images().liveViewCount() == baselineViews + (*swapchain)->imageCount());

        presentOneFrame(0.1F * static_cast<float>(i), 0.25F, 0.5F);
    }

    // Teardown order: CommandContext -> Swapchain -> Device -> Window
    cmd->reset();
    (*swapchain)->close();
    REQUIRE((*swapchain)->isClosed());
    REQUIRE(device->images().liveImageCount() == baselineImages);
    REQUIRE(device->images().liveViewCount() == baselineViews);
    swapchain->reset();

    const CloseResult closed = device->close();
    REQUIRE(closed.closed);
    REQUIRE(closed.resourcesReleased);
    REQUIRE(closed.errors.empty());
    REQUIRE_FALSE(hasValidationError(*diag));
    finishDiagnostics(*diag, "rhi-swapchain-resize");
}
