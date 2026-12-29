#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <span>
#include <string>
#include <type_traits>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "BindlessSlots.h"
#include "FrameGpu.h"
#include "InstanceGpu.h"
#include "LightGpu.h"
#include "MaterialGpu.h"
#include "PushConstants.h"
#include "core/Diagnostics.h"
#include "core/Hash.h"
#include "rhi/Binding.h"
#include "rhi/Buffer.h"
#include "rhi/CommandContext.h"
#include "rhi/Device.h"
#include "rhi/FrameData.h"
#include "rhi/Image.h"
#include "rhi/Pipeline.h"
#include "rhi/Readback.h"
#include "rhi/Sampler.h"
#include "rhi/Shader.h"
#include "rhi/Swapchain.h"
#include "rhi/Uploader.h"
#include "vulkan/pipeline/DriverPipelineCache.h"
#include "vulkan/pipeline/PipelineKey.h"

namespace {

namespace core = ar::core;
namespace rhi = ar::rhi;
namespace gpu = ar::gpu;
namespace fs = std::filesystem;

// Compile-time proof that impl() is sealed behind private detail::RhiAccess across all RHI classes.
template <typename T>
concept HasPublicImpl = requires(T& obj) { obj.impl(); };

static_assert(!HasPublicImpl<rhi::Device>);
static_assert(!HasPublicImpl<rhi::QueueScheduler>);
static_assert(!HasPublicImpl<rhi::BufferStore>);
static_assert(!HasPublicImpl<rhi::ImageStore>);
static_assert(!HasPublicImpl<rhi::SamplerLibrary>);
static_assert(!HasPublicImpl<rhi::TransientBufferPool>);
static_assert(!HasPublicImpl<rhi::TransientImagePool>);
static_assert(!HasPublicImpl<rhi::FrameStagingRing>);
static_assert(!HasPublicImpl<rhi::AsyncUploader>);
static_assert(!HasPublicImpl<rhi::ReadbackChannel>);
static_assert(!HasPublicImpl<rhi::BindingSystem>);
static_assert(!HasPublicImpl<rhi::ShaderLibrary>);
static_assert(!HasPublicImpl<rhi::PipelineCache>);
static_assert(!HasPublicImpl<rhi::CommandContext>);
static_assert(!HasPublicImpl<rhi::Swapchain>);

// Compile-time parity between shaders/shared/BindlessSlots.h and rhi/Binding.h constants.
static_assert(gpu::kBindlessSet == rhi::kBindlessSetIndex);
static_assert(gpu::kBindingSampledImages == rhi::kBindlessSampledImageBinding);
static_assert(gpu::kBindingStorageImages == rhi::kBindlessStorageImageBinding);
static_assert(gpu::kBindingStorageBuffers == rhi::kBindlessStorageBufferBinding);
static_assert(gpu::kBindingUniformBuffers == rhi::kBindlessUniformBufferBinding);
static_assert(gpu::kBindingSamplers == rhi::kBindlessSamplerBinding);
static_assert(gpu::kDefaultBindlessSlot == rhi::kBindlessDefaultSlot);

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

fs::path shaderDirPath() {
    return fs::path(AR_TEST_SHADER_DIR);
}

std::vector<std::uint32_t> readSpirvFile(const fs::path& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    REQUIRE(in.is_open());
    const auto sz = in.tellg();
    REQUIRE(sz > 0);
    REQUIRE((sz % 4) == 0);
    in.seekg(0, std::ios::beg);
    std::vector<std::uint32_t> words(static_cast<std::size_t>(sz) / 4u);
    REQUIRE(static_cast<bool>(in.read(reinterpret_cast<char*>(words.data()), sz)));
    return words;
}

std::vector<std::byte> readAllBytes(const fs::path& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    REQUIRE(in.is_open());
    const auto sz = in.tellg();
    REQUIRE(sz >= 0);
    in.seekg(0, std::ios::beg);
    std::vector<std::byte> bytes(static_cast<std::size_t>(sz));
    if (sz > 0) {
        REQUIRE(static_cast<bool>(in.read(reinterpret_cast<char*>(bytes.data()), sz)));
    }
    return bytes;
}

void writeAllBytes(const fs::path& path, std::span<const std::byte> data) {
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    REQUIRE(out.is_open());
    if (!data.empty()) {
        out.write(
            reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    }
    out.flush();
    REQUIRE(static_cast<bool>(out));
}

bool diagHasEvent(
    const core::DiagnosticSession& diag, core::LogLevel minLevel, std::string_view eventId) {
    const auto snapshot = diag.recentEntries(minLevel, 0u);
    for (const auto& entry : snapshot.entries) {
        if (entry.eventId == eventId) {
            return true;
        }
    }
    return false;
}

bool diagHasValidationError(const core::DiagnosticSession& diag) {
    return diagHasEvent(diag, core::LogLevel::Error, "rhi.validation.error");
}

std::uint16_t floatToHalf(float value) noexcept {
    // IEEE 754 binary32 -> binary16 exact encoder for finite test inputs (0.0, 0.5, 1.0, 2.0,
    // etc.).
    std::uint32_t bits = 0u;
    std::memcpy(&bits, &value, sizeof(bits));
    const std::uint32_t sign = (bits >> 16u) & 0x8000u;
    const std::int32_t exp = static_cast<std::int32_t>((bits >> 23u) & 0xFFu) - 127 + 15;
    const std::uint32_t mant = bits & 0x7FFFFFu;
    if (exp <= 0) {
        return static_cast<std::uint16_t>(sign);
    }
    if (exp >= 31) {
        return static_cast<std::uint16_t>(sign | 0x7C00u);
    }
    return static_cast<std::uint16_t>(
        sign | (static_cast<std::uint32_t>(exp) << 10u) | (mant >> 13u));
}

struct DeviceHarness {
    std::string runId;
    fs::path dir;
    std::unique_ptr<core::DiagnosticSession> diag;
    std::unique_ptr<rhi::Device> device;

    static DeviceHarness open(
        const std::string& runName,
        rhi::BindingBackendPreference pref = rhi::BindingBackendPreference::Auto,
        const fs::path& cacheDir = {},
        std::uint32_t maxFramesInFlight = 2u) {
        DeviceHarness h;
        h.runId = runName;
        h.dir = testOutputRoot() / "rhi-v3" / runName;
        std::error_code ec;
        fs::remove_all(h.dir, ec);
        fs::create_directories(h.dir);

        core::DiagnosticConfig dcfg{};
        dcfg.outputRoot = h.dir;
        dcfg.runId = runName;
        dcfg.minLevel = core::LogLevel::Info;

        core::RunSummaryIdentity id{};
        id.buildId = "rhi-v3";
        id.inputHash = "rhi-v3";
        id.configuration = "Test";
        id.source.revision = "test";
        id.source.dirty = false;

        auto opened = core::DiagnosticSession::create(std::move(dcfg), std::move(id));
        REQUIRE(opened.has_value());
        h.diag = std::move(*opened);

        rhi::DeviceDesc desc{};
        desc.requestedApi = pref == rhi::BindingBackendPreference::DescriptorSet13
                                ? rhi::kApiVersion1_3
                                : rhi::kApiVersion1_4;
        desc.bindingBackend = pref;
        desc.maxFramesInFlight = maxFramesInFlight;
        desc.enableValidation = true;
        desc.pipelineCacheDirectory = cacheDir;

        auto dev = rhi::Device::create(desc, *h.diag);
        REQUIRE(dev.has_value());
        h.device = std::move(*dev);
        return h;
    }

    void closeAndCheckClean() {
        if (device != nullptr) {
            const rhi::CloseResult cr = device->close();
            CHECK(cr.closed);
            CHECK(cr.resourcesReleased);
            CHECK(cr.residualResources.empty());
            CHECK(cr.errors.empty());
            device.reset();
        }
        if (diag != nullptr) {
            CHECK_FALSE(diagHasValidationError(*diag));
            core::RunSummaryInput input{};
            input.runId = runId;
            input.identity.buildId = "rhi-v3";
            input.identity.inputHash = "rhi-v3";
            input.identity.configuration = "Test";
            input.identity.source.revision = "test";
            input.identity.source.dirty = false;
            const auto finished = diag->finish(input);
            CHECK(finished.diagnosticsComplete);
            diag.reset();
        }
    }
};

struct ParityOutputs {
    std::array<std::uint8_t, 4> displayPixel{};
    std::array<std::uint8_t, 4> shadowLitInBounds{};
    std::array<std::uint8_t, 4> shadowLitOutOfBounds{};
    std::array<std::uint8_t, 4> shadowDarkInBounds{};
    std::array<std::uint8_t, 4> shadowDarkOutOfBounds{};
};

ParityOutputs runDisplayAndShadowCubeParity(rhi::BindingBackendPreference pref, const char* tag) {
    auto h = DeviceHarness::open(tag, pref);
    auto& dev = *h.device;

    if (pref == rhi::BindingBackendPreference::DescriptorSet13) {
        REQUIRE(dev.caps().bindingBackend == rhi::BindingBackend::DescriptorSet13);
    } else if (pref == rhi::BindingBackendPreference::DescriptorHeap14) {
        REQUIRE(dev.caps().bindingBackend == rhi::BindingBackend::DescriptorHeap14);
    }

    // Load manifest and resolve shaders by ShaderId.
    const auto loadedCount = dev.shaders().loadManifest(shaderDirPath());
    REQUIRE(loadedCount.has_value());
    REQUIRE(*loadedCount >= 33u);
    CHECK(dev.shaders().hasManifestEntry(rhi::ShaderId::fromString("rhi_display_parity.frag")));
    CHECK(dev.shaders().hasManifestEntry(
        rhi::ShaderId::fromString("rhi_shadow_and_cube_parity.frag")));

    const auto vs = dev.shaders().getOrLoad("rhi_offscreen_quad.vert");
    const auto displayFs = dev.shaders().getOrLoad("rhi_display_parity.frag");
    const auto displayFsCached = dev.shaders().getOrLoad("rhi_display_parity.frag");
    const auto shadowCubeFs = dev.shaders().getOrLoad("rhi_shadow_and_cube_parity.frag");
    REQUIRE(vs.has_value());
    REQUIRE(displayFs.has_value());
    REQUIRE(displayFsCached.has_value());
    REQUIRE(shadowCubeFs.has_value());
    CHECK(*displayFs == *displayFsCached);

    const rhi::ShaderMeta* scMeta = dev.shaders().findMeta(*shadowCubeFs);
    REQUIRE(scMeta != nullptr);
    CHECK(scMeta->pushConstantBytes == sizeof(gpu::ShadowCubePushParams));
    CHECK(scMeta->colorOutputCount == 1u);
    // Accessed bindings in rhi_shadow_and_cube_parity.frag are always 4 (Tex2D, TexCube, Samplers,
    // ShadowSamplers); unoptimized Debug SPIR-V also retains the unaccessed Tex2DArray alias (5).
    const std::size_t accessedBindingCount = static_cast<std::size_t>(std::count_if(
        scMeta->bindings.begin(), scMeta->bindings.end(), [](const rhi::ShaderBindingDesc& b) {
            return b.accessed;
        }));
    CHECK(accessedBindingCount == 4u);
    CHECK(scMeta->bindings.size() >= 4u);
    CHECK(scMeta->bindings.size() <= 5u);

    auto cmd = dev.createCommandContext(rhi::QueueType::Graphics);
    REQUIRE(cmd.has_value());

    ParityOutputs out{};

    // --- Caller #1: Display pass (HDR Rgba16Float -> Reinhard tone-mapped Rgba8Unorm) ---
    {
        rhi::ImageDesc hdrDesc{};
        hdrDesc.type = rhi::ImageType::Image2D;
        hdrDesc.format = rhi::Format::Rgba16Float;
        hdrDesc.width = 4u;
        hdrDesc.height = 4u;
        hdrDesc.usage = rhi::ImageUsage::Sampled | rhi::ImageUsage::TransferDst;
        auto hdrImg = dev.images().create(hdrDesc);
        REQUIRE(hdrImg.has_value());
        auto hdrView = dev.images().getDefaultView(*hdrImg);
        REQUIRE(hdrView.has_value());

        std::array<std::uint16_t, 4u * 4u * 4u> hdrPixels{};
        for (std::size_t i = 0u; i < 16u; ++i) {
            hdrPixels[i * 4u + 0u] = floatToHalf(2.0F);
            hdrPixels[i * 4u + 1u] = floatToHalf(0.5F);
            hdrPixels[i * 4u + 2u] = floatToHalf(0.0F);
            hdrPixels[i * 4u + 3u] = floatToHalf(1.0F);
        }
        rhi::ImageUploadRegion reg{};
        reg.imageExtent = {4u, 4u, 1u};
        reg.finalLayout = rhi::ImageLayout::ShaderReadOnly;
        reg.finalStage = rhi::PipelineStage::FragmentShader;
        reg.finalAccess = rhi::AccessFlags::ShaderSampledRead;
        REQUIRE(
            dev.uploader().enqueueImageUpload(*hdrImg, reg, std::as_bytes(std::span{hdrPixels})));
        auto batch = dev.uploader().flush();
        REQUIRE(batch.has_value());
        auto acq = dev.uploader().acquireOnGraphics(*batch);
        REQUIRE(acq.has_value());
        REQUIRE(dev.queues().wait(*acq).has_value());

        auto hdrBind = dev.binding().registerSampledImage(*hdrView);
        REQUIRE(hdrBind.has_value());
        auto sampBind =
            dev.binding().registerSampler(dev.samplers().preset(rhi::SamplerPreset::LinearClamp));
        REQUIRE(sampBind.has_value());

        rhi::ImageDesc rtDesc{};
        rtDesc.type = rhi::ImageType::Image2D;
        rtDesc.format = rhi::Format::Rgba8Unorm;
        rtDesc.width = 4u;
        rtDesc.height = 4u;
        rtDesc.usage = rhi::ImageUsage::ColorAttachment | rhi::ImageUsage::TransferSrc;
        auto rtImg = dev.images().create(rtDesc);
        REQUIRE(rtImg.has_value());
        auto rtView = dev.images().getDefaultView(*rtImg);
        REQUIRE(rtView.has_value());

        rhi::GraphicsPipelineDesc psoDesc{};
        psoDesc.vertexShader = *vs;
        psoDesc.fragmentShader = *displayFs;
        psoDesc.raster.cullMode = rhi::CullMode::None;
        psoDesc.colorFormatCount = 1u;
        psoDesc.colorFormats[0] = rhi::Format::Rgba8Unorm;
        psoDesc.debugName = "r3.display.parity";
        auto pipe = dev.pipelines().getOrCreateGraphicsPipeline(psoDesc);
        REQUIRE(pipe.has_value());

        REQUIRE(dev.beginFrame().has_value());
        REQUIRE((*cmd)->begin().has_value());
        const rhi::ImageBarrier toColor{
            *rtImg,
            rhi::SubresourceRange{rhi::ImageAspect::Color, 0u, 1u, 0u, 1u},
            rhi::ImageLayout::Undefined,
            rhi::ImageLayout::ColorAttachment,
            rhi::PipelineStage::None,
            rhi::AccessFlags::None,
            rhi::PipelineStage::ColorAttachmentOutput,
            rhi::AccessFlags::ColorAttachmentWrite};
        (*cmd)->barrier({}, std::span{&toColor, 1u});

        rhi::ColorAttachmentInfo ca{};
        ca.view = *rtView;
        ca.loadOp = rhi::LoadOp::Clear;
        ca.storeOp = rhi::StoreOp::Store;
        rhi::RenderingInfo ri{};
        ri.renderArea = {{0, 0}, {4u, 4u}};
        ri.colorAttachments = std::span{&ca, 1u};
        {
            rhi::ScopedRendering sr(**cmd, ri);
            (*cmd)->bindPipeline(*pipe);
            (*cmd)->setViewport(rhi::Viewport{0.0F, 0.0F, 4.0F, 4.0F, 0.0F, 1.0F});
            (*cmd)->setScissor(rhi::Rect2D{{0, 0}, {4u, 4u}});
            gpu::DisplayPushParams pc{};
            pc.hdrImageSlot = hdrBind->shaderIndex;
            pc.linearSamplerSlot = sampBind->shaderIndex;
            pc.exposureScale = 1.0F;
            pc.gamma = 1.0F;
            (*cmd)->pushConstants(pc);
            (*cmd)->draw(3u);
        }
        const rhi::ImageBarrier toSrc{
            *rtImg,
            rhi::SubresourceRange{rhi::ImageAspect::Color, 0u, 1u, 0u, 1u},
            rhi::ImageLayout::ColorAttachment,
            rhi::ImageLayout::TransferSrc,
            rhi::PipelineStage::ColorAttachmentOutput,
            rhi::AccessFlags::ColorAttachmentWrite,
            rhi::PipelineStage::Copy,
            rhi::AccessFlags::TransferRead};
        (*cmd)->barrier({}, std::span{&toSrc, 1u});
        auto sp = (*cmd)->submit();
        REQUIRE(sp.has_value());
        dev.endFrame(*sp);

        auto rb = dev.readback().readbackImage(*rtImg);
        REQUIRE(rb.has_value());
        auto bytes = dev.readback().wait(*rb);
        REQUIRE(bytes.has_value());
        REQUIRE(bytes->size() == 4u * 4u * 4u);
        const std::size_t px = (2u * 4u + 2u) * 4u;
        for (std::size_t c = 0u; c < 4u; ++c) {
            out.displayPixel[c] = std::to_integer<std::uint8_t>((*bytes)[px + c]);
        }

        // Analytical Reinhard checks: R=2/3 (~170), G=0.5/1.5 (~85), B=0, A=255.
        CHECK(std::abs(static_cast<int>(out.displayPixel[0]) - 170) <= 2);
        CHECK(std::abs(static_cast<int>(out.displayPixel[1]) - 85) <= 2);
        CHECK(out.displayPixel[2] <= 1u);
        CHECK(out.displayPixel[3] == 255u);

        dev.binding().unregister(hdrBind->handle);
        dev.binding().unregister(sampBind->handle);
        REQUIRE(dev.images().destroy(*hdrImg).has_value());
        REQUIRE(dev.images().destroy(*rtImg).has_value());
    }

    // --- Caller #2: Shadow depth compare (ClampToBorder + FloatOpaqueWhite + LessOrEqual)
    //                + 6-face Cubemap aliased on Set 0 bindings 0 & 4 ---
    {
        rhi::ImageDesc depthDesc{};
        depthDesc.type = rhi::ImageType::Image2D;
        depthDesc.format = rhi::Format::D32Sfloat;
        depthDesc.width = 4u;
        depthDesc.height = 4u;
        depthDesc.usage = rhi::ImageUsage::DepthStencilAttachment | rhi::ImageUsage::Sampled;
        auto depthImg = dev.images().create(depthDesc);
        REQUIRE(depthImg.has_value());
        auto depthView = dev.images().getDefaultView(*depthImg);
        REQUIRE(depthView.has_value());

        // Clear shadow map depth to 0.4f via depth-only dynamic rendering pass, then transition to
        // ShaderReadOnly for sampling.
        REQUIRE(dev.beginFrame().has_value());
        REQUIRE((*cmd)->begin().has_value());
        const rhi::ImageBarrier depthToAttach{
            *depthImg,
            rhi::SubresourceRange{rhi::ImageAspect::Depth, 0u, 1u, 0u, 1u},
            rhi::ImageLayout::Undefined,
            rhi::ImageLayout::DepthStencilAttachment,
            rhi::PipelineStage::None,
            rhi::AccessFlags::None,
            rhi::PipelineStage::EarlyFragmentTests | rhi::PipelineStage::LateFragmentTests,
            rhi::AccessFlags::DepthStencilAttachmentWrite};
        (*cmd)->barrier({}, std::span{&depthToAttach, 1u});
        rhi::DepthAttachmentInfo da{};
        da.view = *depthView;
        da.loadOp = rhi::LoadOp::Clear;
        da.storeOp = rhi::StoreOp::Store;
        da.clearValue = rhi::ClearDepthStencilValue{0.4F, 0u};
        rhi::RenderingInfo depthRi{};
        depthRi.renderArea = {{0, 0}, {4u, 4u}};
        depthRi.depthAttachment = da;
        { rhi::ScopedRendering sr(**cmd, depthRi); }
        const rhi::ImageBarrier depthToSample{
            *depthImg,
            rhi::SubresourceRange{rhi::ImageAspect::Depth, 0u, 1u, 0u, 1u},
            rhi::ImageLayout::DepthStencilAttachment,
            rhi::ImageLayout::ShaderReadOnly,
            rhi::PipelineStage::LateFragmentTests,
            rhi::AccessFlags::DepthStencilAttachmentWrite,
            rhi::PipelineStage::FragmentShader,
            rhi::AccessFlags::ShaderSampledRead};
        (*cmd)->barrier({}, std::span{&depthToSample, 1u});
        auto spDepth = (*cmd)->submit();
        REQUIRE(spDepth.has_value());
        dev.endFrame(*spDepth);
        REQUIRE(dev.queues().wait(*spDepth).has_value());

        // Create 2x2 6-face cubemap with distinct solid color on +X face (layer 0): (200, 40, 80,
        // 255).
        rhi::ImageDesc cubeDesc{};
        cubeDesc.type = rhi::ImageType::ImageCube;
        cubeDesc.format = rhi::Format::Rgba8Unorm;
        cubeDesc.width = 2u;
        cubeDesc.height = 2u;
        cubeDesc.arrayLayers = 6u;
        cubeDesc.usage = rhi::ImageUsage::Sampled | rhi::ImageUsage::TransferDst;
        auto cubeImg = dev.images().create(cubeDesc);
        REQUIRE(cubeImg.has_value());
        auto cubeView = dev.images().getDefaultView(*cubeImg);
        REQUIRE(cubeView.has_value());

        const std::array<std::array<std::uint8_t, 4>, 6> faceColors{{
            {200u, 40u, 80u, 255u},  // +X
            {20u, 220u, 40u, 255u},  // -X
            {40u, 60u, 240u, 255u},  // +Y
            {220u, 200u, 20u, 255u}, // -Y
            {180u, 20u, 200u, 255u}, // +Z
            {20u, 200u, 220u, 255u}, // -Z
        }};
        std::vector<std::byte> cubeBytes;
        cubeBytes.reserve(6u * 2u * 2u * 4u);
        for (std::size_t face = 0u; face < 6u; ++face) {
            for (std::size_t p = 0u; p < 4u; ++p) {
                for (std::uint8_t ch : faceColors[face]) {
                    cubeBytes.push_back(static_cast<std::byte>(ch));
                }
            }
        }
        rhi::ImageUploadRegion cubeReg{};
        cubeReg.baseArrayLayer = 0u;
        cubeReg.layerCount = 6u;
        cubeReg.imageExtent = {2u, 2u, 1u};
        cubeReg.finalLayout = rhi::ImageLayout::ShaderReadOnly;
        cubeReg.finalStage = rhi::PipelineStage::FragmentShader;
        cubeReg.finalAccess = rhi::AccessFlags::ShaderSampledRead;
        REQUIRE(dev.uploader().enqueueImageUpload(*cubeImg, cubeReg, cubeBytes));
        auto cubeBatch = dev.uploader().flush();
        REQUIRE(cubeBatch.has_value());
        auto cubeAcq = dev.uploader().acquireOnGraphics(*cubeBatch);
        REQUIRE(cubeAcq.has_value());
        REQUIRE(dev.queues().wait(*cubeAcq).has_value());

        // Explicit white-border shadow compare sampler (ClampToBorder + FloatOpaqueWhite +
        // LessOrEqual).
        rhi::SamplerDesc shadowSampDesc{};
        shadowSampDesc.magFilter = rhi::Filter::Linear;
        shadowSampDesc.minFilter = rhi::Filter::Linear;
        shadowSampDesc.mipmapMode = rhi::SamplerMipmapMode::Nearest;
        shadowSampDesc.addressU = rhi::SamplerAddressMode::ClampToBorder;
        shadowSampDesc.addressV = rhi::SamplerAddressMode::ClampToBorder;
        shadowSampDesc.addressW = rhi::SamplerAddressMode::ClampToBorder;
        shadowSampDesc.compareEnable = true;
        shadowSampDesc.compareOp = rhi::CompareOp::LessOrEqual;
        shadowSampDesc.borderColor = rhi::BorderColor::FloatOpaqueWhite;
        shadowSampDesc.maxLod = 0.0F;
        auto shadowSampler = dev.samplers().getOrCreate(shadowSampDesc);
        REQUIRE(shadowSampler.has_value());

        auto depthBind = dev.binding().registerSampledImage(*depthView);
        auto cubeBind = dev.binding().registerSampledImage(*cubeView);
        auto shadowSampBind = dev.binding().registerSampler(*shadowSampler);
        auto envSampBind =
            dev.binding().registerSampler(dev.samplers().preset(rhi::SamplerPreset::PointClamp));
        REQUIRE(depthBind.has_value());
        REQUIRE(cubeBind.has_value());
        REQUIRE(shadowSampBind.has_value());
        REQUIRE(envSampBind.has_value());

        rhi::ImageDesc rtDesc{};
        rtDesc.type = rhi::ImageType::Image2D;
        rtDesc.format = rhi::Format::Rgba8Unorm;
        rtDesc.width = 8u;
        rtDesc.height = 4u;
        rtDesc.usage = rhi::ImageUsage::ColorAttachment | rhi::ImageUsage::TransferSrc;
        auto rtImg = dev.images().create(rtDesc);
        REQUIRE(rtImg.has_value());
        auto rtView = dev.images().getDefaultView(*rtImg);
        REQUIRE(rtView.has_value());

        rhi::GraphicsPipelineDesc psoDesc{};
        psoDesc.vertexShader = *vs;
        psoDesc.fragmentShader = *shadowCubeFs;
        psoDesc.raster.cullMode = rhi::CullMode::None;
        psoDesc.colorFormatCount = 1u;
        psoDesc.colorFormats[0] = rhi::Format::Rgba8Unorm;
        psoDesc.debugName = "r3.shadow_cube.parity";
        auto pipe = dev.pipelines().getOrCreateGraphicsPipeline(psoDesc);
        REQUIRE(pipe.has_value());

        const auto runShadowDraw = [&](float refDepth,
                                       std::array<std::uint8_t, 4>& outLeft,
                                       std::array<std::uint8_t, 4>& outRight) {
            REQUIRE(dev.beginFrame().has_value());
            REQUIRE((*cmd)->begin().has_value());
            const rhi::ImageBarrier toColor{
                *rtImg,
                rhi::SubresourceRange{rhi::ImageAspect::Color, 0u, 1u, 0u, 1u},
                rhi::ImageLayout::Undefined,
                rhi::ImageLayout::ColorAttachment,
                rhi::PipelineStage::None,
                rhi::AccessFlags::None,
                rhi::PipelineStage::ColorAttachmentOutput,
                rhi::AccessFlags::ColorAttachmentWrite};
            (*cmd)->barrier({}, std::span{&toColor, 1u});

            rhi::ColorAttachmentInfo ca{};
            ca.view = *rtView;
            ca.loadOp = rhi::LoadOp::Clear;
            ca.storeOp = rhi::StoreOp::Store;
            rhi::RenderingInfo ri{};
            ri.renderArea = {{0, 0}, {8u, 4u}};
            ri.colorAttachments = std::span{&ca, 1u};
            {
                rhi::ScopedRendering sr(**cmd, ri);
                (*cmd)->bindPipeline(*pipe);
                (*cmd)->setViewport(rhi::Viewport{0.0F, 0.0F, 8.0F, 4.0F, 0.0F, 1.0F});
                (*cmd)->setScissor(rhi::Rect2D{{0, 0}, {8u, 4u}});
                gpu::ShadowCubePushParams pc{};
                pc.shadowDepthSlot = depthBind->shaderIndex;
                pc.shadowSamplerSlot = shadowSampBind->shaderIndex;
                pc.envCubeSlot = cubeBind->shaderIndex;
                pc.envSamplerSlot = envSampBind->shaderIndex;
                pc.refDepth = refDepth;
                pc.envMip = 0.0F;
                pc.shadowWeight = 1.0F;
                pc.sampleDirAndPad = glm::vec4(1.0F, 0.0F, 0.0F, 0.0F); // +X face
                (*cmd)->pushConstants(pc);
                (*cmd)->draw(3u);
            }
            const rhi::ImageBarrier toSrc{
                *rtImg,
                rhi::SubresourceRange{rhi::ImageAspect::Color, 0u, 1u, 0u, 1u},
                rhi::ImageLayout::ColorAttachment,
                rhi::ImageLayout::TransferSrc,
                rhi::PipelineStage::ColorAttachmentOutput,
                rhi::AccessFlags::ColorAttachmentWrite,
                rhi::PipelineStage::Copy,
                rhi::AccessFlags::TransferRead};
            (*cmd)->barrier({}, std::span{&toSrc, 1u});
            auto sp = (*cmd)->submit();
            REQUIRE(sp.has_value());
            dev.endFrame(*sp);

            auto rb = dev.readback().readbackImage(*rtImg);
            REQUIRE(rb.has_value());
            auto bytes = dev.readback().wait(*rb);
            REQUIRE(bytes.has_value());
            REQUIRE(bytes->size() == 8u * 4u * 4u);
            const std::size_t leftIdx = (2u * 8u + 1u) * 4u;
            const std::size_t rightIdx = (2u * 8u + 6u) * 4u;
            for (std::size_t c = 0u; c < 4u; ++c) {
                outLeft[c] = std::to_integer<std::uint8_t>((*bytes)[leftIdx + c]);
                outRight[c] = std::to_integer<std::uint8_t>((*bytes)[rightIdx + c]);
            }
        };

        // refDepth = 0.25 <= 0.4 -> lit both in-bounds and out-of-bounds.
        runShadowDraw(0.25F, out.shadowLitInBounds, out.shadowLitOutOfBounds);
        CHECK(std::abs(static_cast<int>(out.shadowLitInBounds[0]) - 200) <= 2);
        CHECK(std::abs(static_cast<int>(out.shadowLitInBounds[1]) - 40) <= 2);
        CHECK(std::abs(static_cast<int>(out.shadowLitInBounds[2]) - 80) <= 2);
        CHECK(out.shadowLitInBounds[3] == 255u);
        CHECK(out.shadowLitOutOfBounds == out.shadowLitInBounds);

        // refDepth = 0.75 > 0.4 -> shadowed (0) in-bounds, but LIT (white border = 1.0)
        // out-of-bounds!
        runShadowDraw(0.75F, out.shadowDarkInBounds, out.shadowDarkOutOfBounds);
        CHECK(out.shadowDarkInBounds[0] == 0u);
        CHECK(out.shadowDarkInBounds[1] == 0u);
        CHECK(out.shadowDarkInBounds[2] == 0u);
        CHECK(out.shadowDarkInBounds[3] == 0u);
        CHECK(std::abs(static_cast<int>(out.shadowDarkOutOfBounds[0]) - 200) <= 2);
        CHECK(std::abs(static_cast<int>(out.shadowDarkOutOfBounds[1]) - 40) <= 2);
        CHECK(std::abs(static_cast<int>(out.shadowDarkOutOfBounds[2]) - 80) <= 2);
        CHECK(out.shadowDarkOutOfBounds[3] == 255u);

        dev.binding().unregister(depthBind->handle);
        dev.binding().unregister(cubeBind->handle);
        dev.binding().unregister(shadowSampBind->handle);
        dev.binding().unregister(envSampBind->handle);
        REQUIRE(dev.images().destroy(*depthImg).has_value());
        REQUIRE(dev.images().destroy(*cubeImg).has_value());
        REQUIRE(dev.images().destroy(*rtImg).has_value());
    }

    cmd->reset();
    h.closeAndCheckClean();
    return out;
}

} // namespace

TEST_CASE(
    "Shared GPU DTO C++ layout matches SPIRV-Reflect .armeta parity",
    "[shader-shared-dto-layout-parity]") {
    // 1. Verify C++ single-source DTO sizes & alignments directly.
    CHECK(sizeof(gpu::FrameGpu) == 320u);
    CHECK(sizeof(gpu::InstanceGpu) == 160u);
    CHECK(sizeof(gpu::MaterialGpu) == 128u);
    CHECK(sizeof(gpu::LightGpu) == 128u);
    CHECK(sizeof(gpu::DisplayPushParams) == 32u);
    CHECK(sizeof(gpu::ShadowCubePushParams) == 48u);
    CHECK(sizeof(gpu::DisplayPushParams) <= gpu::kMaxPushConstantsBytes);
    CHECK(sizeof(gpu::ShadowCubePushParams) <= gpu::kMaxPushConstantsBytes);

    // 2. Verify ar_shader_reflect .armeta DTO check records on rhi_shared_dto_probe.comp.armeta.
    const fs::path probeMetaPath = shaderDirPath() / "rhi_shared_dto_probe.comp.armeta";
    REQUIRE(fs::is_regular_file(probeMetaPath));
    {
        std::ifstream in(probeMetaPath);
        nlohmann::json doc;
        in >> doc;
        REQUIRE(doc.value("schema_version", 0) == 1);
        REQUIRE(doc.contains("dto_checks"));
        const auto& checks = doc["dto_checks"];
        REQUIRE(checks.is_array());

        const auto assertDtoChecked = [&](std::string_view name, std::size_t expectedSize) {
            bool found = false;
            for (const auto& entry : checks) {
                if (entry.value("name", std::string{}) == name) {
                    found = true;
                    CHECK(entry.value("matched", false) == true);
                    CHECK(entry.value("expected_size", 0u) == expectedSize);
                    CHECK(entry.value("actual_stride", 0u) == expectedSize);
                }
            }
            CHECK(found);
        };
        assertDtoChecked("FrameGpu", sizeof(gpu::FrameGpu));
        assertDtoChecked("InstanceGpu", sizeof(gpu::InstanceGpu));
        assertDtoChecked("MaterialGpu", sizeof(gpu::MaterialGpu));
        assertDtoChecked("LightGpu", sizeof(gpu::LightGpu));
        assertDtoChecked("DisplayPushParams", sizeof(gpu::DisplayPushParams));
    }

    // 3. Verify ShadowCubePushParams in rhi_shadow_and_cube_parity.frag.armeta + parseMetaFile().
    const fs::path shadowMetaPath = shaderDirPath() / "rhi_shadow_and_cube_parity.frag.armeta";
    REQUIRE(fs::is_regular_file(shadowMetaPath));
    {
        std::ifstream in(shadowMetaPath);
        nlohmann::json doc;
        in >> doc;
        bool foundShadowDto = false;
        for (const auto& entry : doc["dto_checks"]) {
            if (entry.value("name", std::string{}) == "ShadowCubePushParams") {
                foundShadowDto = true;
                CHECK(entry.value("matched", false) == true);
                CHECK(entry.value("actual_stride", 0u) == sizeof(gpu::ShadowCubePushParams));
            }
        }
        CHECK(foundShadowDto);
    }

    const auto parsed = rhi::ShaderLibrary::parseMetaFile(probeMetaPath);
    REQUIRE(parsed.has_value());
    CHECK(parsed->stage == rhi::ShaderStage::Compute);
    CHECK(parsed->pushConstantBytes == sizeof(gpu::DisplayPushParams));
    CHECK(parsed->contentHash64 != 0u);
    CHECK(parsed->interfaceHash64 != 0u);
    CHECK(parsed->localSize == std::array<std::uint32_t, 3>{1u, 1u, 1u});
    CHECK(parsed->bindings.size() == 4u);
}

TEST_CASE(
    "RHI format features, image format support, FrameDataSlice, and safe child teardown",
    "[rhi-format-features-and-access]") {
    auto h = DeviceHarness::open("rhi-format-features-and-access");
    auto& dev = *h.device;

    // 1. O(1) cached optimal-tiling format features.
    const auto rgba8Feat = dev.formatFeatures(rhi::Format::Rgba8Unorm);
    CHECK(
        core::hasAll(
            rgba8Feat,
            rhi::FormatFeatures::Sampled | rhi::FormatFeatures::ColorAttachment |
                rhi::FormatFeatures::TransferSrc | rhi::FormatFeatures::TransferDst));

    const auto rgba16fFeat = dev.formatFeatures(rhi::Format::Rgba16Float);
    CHECK(
        core::hasAll(
            rgba16fFeat,
            rhi::FormatFeatures::Sampled | rhi::FormatFeatures::SampledLinearFilter |
                rhi::FormatFeatures::ColorAttachment));

    const auto d32Feat = dev.formatFeatures(rhi::Format::D32Sfloat);
    CHECK(
        core::hasAll(
            d32Feat, rhi::FormatFeatures::DepthStencilAttachment | rhi::FormatFeatures::Sampled));
    CHECK(dev.formatFeatures(rhi::Format::Undefined) == rhi::FormatFeatures::None);

    // 2a. Driver vkGetPhysicalDeviceImageFormatProperties queries (supported & hardware limits).
    const auto valid2d = dev.queryImageFormatSupport(
        rhi::ImageFormatQuery{
            rhi::ImageType::Image2D,
            rhi::Format::Rgba16Float,
            rhi::ImageUsage::Sampled | rhi::ImageUsage::ColorAttachment,
            rhi::SampleCount::Count1,
            false});
    REQUIRE(valid2d.has_value());
    CHECK(valid2d->supported);
    CHECK(valid2d->maxExtent.width >= 4096u);
    CHECK(valid2d->maxMipLevels >= 1u);
    CHECK((valid2d->supportedSampleCounts & 1u) != 0u);

    const auto validCube = dev.queryImageFormatSupport(
        rhi::ImageFormatQuery{
            rhi::ImageType::ImageCube,
            rhi::Format::Rgba8Unorm,
            rhi::ImageUsage::Sampled | rhi::ImageUsage::TransferDst,
            rhi::SampleCount::Count1,
            false});
    REQUIRE(validCube.has_value());
    CHECK(validCube->supported);
    CHECK(validCube->maxArrayLayers >= 6u);

    // Driver-rejected combination: linear-tiling cubemap depth attachment -> supported == false.
    const auto unsupportedLinearCubeDepth = dev.queryImageFormatSupport(
        rhi::ImageFormatQuery{
            rhi::ImageType::ImageCube,
            rhi::Format::D32Sfloat,
            rhi::ImageUsage::DepthStencilAttachment,
            rhi::SampleCount::Count1,
            true});
    REQUIRE(unsupportedLinearCubeDepth.has_value());
    CHECK_FALSE(unsupportedLinearCubeDepth->supported);

    // 2b. Deterministic Vulkan image-creation constraint rejections (never masked by permissive
    //     driver properties):
    const auto invalid3dDepth = dev.queryImageFormatSupport(
        rhi::ImageFormatQuery{
            rhi::ImageType::Image3D,
            rhi::Format::D32Sfloat,
            rhi::ImageUsage::DepthStencilAttachment,
            rhi::SampleCount::Count1,
            false});
    REQUIRE(invalid3dDepth.has_value());
    CHECK_FALSE(invalid3dDepth->supported);

    const auto invalid3dMsaa = dev.queryImageFormatSupport(
        rhi::ImageFormatQuery{
            rhi::ImageType::Image3D,
            rhi::Format::Rgba8Unorm,
            rhi::ImageUsage::Sampled,
            rhi::SampleCount::Count4,
            false});
    REQUIRE(invalid3dMsaa.has_value());
    CHECK_FALSE(invalid3dMsaa->supported);

    const auto invalidColorAsDepth = dev.queryImageFormatSupport(
        rhi::ImageFormatQuery{
            rhi::ImageType::Image2D,
            rhi::Format::Rgba8Unorm,
            rhi::ImageUsage::DepthStencilAttachment,
            rhi::SampleCount::Count1,
            false});
    REQUIRE(invalidColorAsDepth.has_value());
    CHECK_FALSE(invalidColorAsDepth->supported);

    const auto invalidDepthAsColor = dev.queryImageFormatSupport(
        rhi::ImageFormatQuery{
            rhi::ImageType::Image2D,
            rhi::Format::D32Sfloat,
            rhi::ImageUsage::ColorAttachment,
            rhi::SampleCount::Count1,
            false});
    REQUIRE(invalidDepthAsColor.has_value());
    CHECK_FALSE(invalidDepthAsColor->supported);

    const auto invalidUndefined = dev.queryImageFormatSupport(
        rhi::ImageFormatQuery{
            rhi::ImageType::Image2D,
            rhi::Format::Undefined,
            rhi::ImageUsage::Sampled,
            rhi::SampleCount::Count1,
            false});
    CHECK_FALSE(invalidUndefined.has_value());

    // 3a. Typed FrameDataSlice<FrameGpu> staged upload to DeviceLocal UBO + readback + binding.
    rhi::BufferDesc uboDesc{};
    uboDesc.size = sizeof(gpu::FrameGpu);
    uboDesc.usage = rhi::BufferUsage::UniformBuffer | rhi::BufferUsage::TransferDst |
                    rhi::BufferUsage::TransferSrc;
    uboDesc.memory = rhi::MemoryDomain::DeviceLocal;
    auto ubo = dev.buffers().create(uboDesc);
    REQUIRE(ubo.has_value());

    gpu::FrameGpu expectedFrame{};
    expectedFrame.cameraPosAndTime = glm::vec4(1.5F, 2.5F, -3.5F, 42.0F);
    expectedFrame.nearFarAndFlags = glm::vec4(0.1F, 500.0F, 1.0F, 1.25F);
    expectedFrame.frameMeta = glm::uvec4(7u, 2u, 0xABu, 0u);

    auto slice = rhi::stageFrameData(dev.buffers(), dev.staging(), *ubo, 0u, expectedFrame, 7u);
    REQUIRE(slice.has_value());
    CHECK(slice->valid());
    CHECK_FALSE(slice->hasBinding());
    CHECK(slice->size == sizeof(gpu::FrameGpu));
    CHECK(slice->frameIndex == 7u);
    CHECK(slice->deviceAddress == dev.buffers().deviceAddress(*ubo));

    const auto uboBind = rhi::bindFrameDataUniform(dev.binding(), *slice);
    REQUIRE(uboBind.has_value());
    CHECK(slice->hasBinding());
    CHECK(slice->binding->shaderIndex == uboBind->shaderIndex);

    auto copyPt = dev.staging().flushCopies();
    REQUIRE(copyPt.has_value());
    auto rb = dev.readback().readbackBuffer(
        slice->buffer,
        slice->offset,
        slice->size,
        std::array<rhi::QueueWait, 1>{rhi::QueueWait{*copyPt, rhi::PipelineStage::Transfer}});
    REQUIRE(rb.has_value());
    auto rbBytes = dev.readback().wait(*rb);
    REQUIRE(rbBytes.has_value());
    REQUIRE(rbBytes->size() == sizeof(gpu::FrameGpu));

    gpu::FrameGpu readbackFrame{};
    std::memcpy(&readbackFrame, rbBytes->data(), sizeof(readbackFrame));
    CHECK(readbackFrame.cameraPosAndTime == expectedFrame.cameraPosAndTime);
    CHECK(readbackFrame.nearFarAndFlags == expectedFrame.nearFarAndFlags);
    CHECK(readbackFrame.frameMeta == expectedFrame.frameMeta);

    dev.binding().unregister(uboBind->handle);
    REQUIRE(dev.buffers().destroy(*ubo).has_value());

    // 3b. Direct CpuToGpu writeFrameData (flushed + authoritative deviceAddress) and strict usage
    //     rejection of TransferSrc-only staging buffers & TransferDst-only non-UBO/SSBO buffers.
    rhi::BufferDesc mappedUboDesc{};
    mappedUboDesc.size = sizeof(gpu::FrameGpu);
    mappedUboDesc.usage = rhi::BufferUsage::UniformBuffer | rhi::BufferUsage::TransferSrc;
    mappedUboDesc.memory = rhi::MemoryDomain::CpuToGpu;
    auto mappedUbo = dev.buffers().create(mappedUboDesc);
    REQUIRE(mappedUbo.has_value());

    auto directSlice = rhi::writeFrameData(dev.buffers(), *mappedUbo, 0u, expectedFrame, 8u);
    REQUIRE(directSlice.has_value());
    CHECK(directSlice->valid());
    CHECK(directSlice->frameIndex == 8u);
    CHECK(directSlice->deviceAddress == dev.buffers().deviceAddress(*mappedUbo));

    auto mappedBind = rhi::bindFrameDataUniform(dev.binding(), *directSlice);
    REQUIRE(mappedBind.has_value());
    CHECK(directSlice->hasBinding());
    dev.binding().unregister(mappedBind->handle);

    auto rbDirect =
        dev.readback().readbackBuffer(directSlice->buffer, directSlice->offset, directSlice->size);
    REQUIRE(rbDirect.has_value());
    auto rbDirectBytes = dev.readback().wait(*rbDirect);
    REQUIRE(rbDirectBytes.has_value());
    gpu::FrameGpu directReadback{};
    std::memcpy(&directReadback, rbDirectBytes->data(), sizeof(directReadback));
    CHECK(directReadback.frameMeta == expectedFrame.frameMeta);
    REQUIRE(dev.buffers().destroy(*mappedUbo).has_value());

    // TransferSrc-only CpuToGpu buffer MUST be rejected by writeFrameData.
    rhi::BufferDesc stagingOnlyDesc{};
    stagingOnlyDesc.size = sizeof(gpu::FrameGpu);
    stagingOnlyDesc.usage = rhi::BufferUsage::TransferSrc;
    stagingOnlyDesc.memory = rhi::MemoryDomain::CpuToGpu;
    auto stagingOnlyBuf = dev.buffers().create(stagingOnlyDesc);
    REQUIRE(stagingOnlyBuf.has_value());
    CHECK_FALSE(
        rhi::writeFrameData(dev.buffers(), *stagingOnlyBuf, 0u, expectedFrame, 9u).has_value());
    REQUIRE(dev.buffers().destroy(*stagingOnlyBuf).has_value());

    // TransferDst-only buffer (lacking UniformBuffer/StorageBuffer) MUST be rejected by
    // stageFrameData.
    rhi::BufferDesc dstOnlyDesc{};
    dstOnlyDesc.size = sizeof(gpu::FrameGpu);
    dstOnlyDesc.usage = rhi::BufferUsage::TransferDst;
    dstOnlyDesc.memory = rhi::MemoryDomain::DeviceLocal;
    auto dstOnlyBuf = dev.buffers().create(dstOnlyDesc);
    REQUIRE(dstOnlyBuf.has_value());
    CHECK_FALSE(
        rhi::stageFrameData(dev.buffers(), dev.staging(), *dstOnlyBuf, 0u, expectedFrame, 9u)
            .has_value());
    REQUIRE(dev.buffers().destroy(*dstOnlyBuf).has_value());

    // 3c. Transfer-source-only StagedBufferSlice<T> allocates + flushes cleanly for copyBuffer.
    const auto stagedSrc =
        rhi::writeStagingSlice(dev.buffers(), dev.staging(), expectedFrame, 10u, 16u);
    REQUIRE(stagedSrc.has_value());
    CHECK(stagedSrc->valid());
    CHECK(stagedSrc->size == sizeof(gpu::FrameGpu));
    CHECK(stagedSrc->frameIndex == 10u);

    // 4. Child CommandContext surviving past Device::close() and Device::~Device() must be inert &
    // safe.
    auto survivingCmd = dev.createCommandContext(rhi::QueueType::Graphics);
    REQUIRE(survivingCmd.has_value());
    REQUIRE((*survivingCmd)->begin().has_value());
    // Intentionally leave survivingCmd recording AND alive when closing & destroying Device!
    h.closeAndCheckClean();

    CHECK_FALSE((*survivingCmd)->isRecording());
    const auto postCloseBegin = (*survivingCmd)->begin();
    CHECK_FALSE(postCloseBegin.has_value());
    CHECK(postCloseBegin.error().category == core::ErrorCategory::InvalidState);
    survivingCmd->reset(); // Must NOT crash or touch destroyed Device.
}

TEST_CASE(
    "Manifest-driven ShaderLibrary and Display + Shadow/Cube dual-backend parity",
    "[rhi-shader-library-load-and-route]") {
    const ParityOutputs setOut = runDisplayAndShadowCubeParity(
        rhi::BindingBackendPreference::DescriptorSet13, "rhi-shader-library-set13");
    const ParityOutputs heapOut = runDisplayAndShadowCubeParity(
        rhi::BindingBackendPreference::DescriptorHeap14, "rhi-shader-library-heap14");

    for (std::size_t c = 0u; c < 4u; ++c) {
        CHECK(
            std::abs(
                static_cast<int>(setOut.displayPixel[c]) -
                static_cast<int>(heapOut.displayPixel[c])) <= 1);
        CHECK(
            std::abs(
                static_cast<int>(setOut.shadowLitInBounds[c]) -
                static_cast<int>(heapOut.shadowLitInBounds[c])) <= 1);
        CHECK(
            std::abs(
                static_cast<int>(setOut.shadowLitOutOfBounds[c]) -
                static_cast<int>(heapOut.shadowLitOutOfBounds[c])) <= 1);
        CHECK(
            std::abs(
                static_cast<int>(setOut.shadowDarkInBounds[c]) -
                static_cast<int>(heapOut.shadowDarkInBounds[c])) <= 1);
        CHECK(
            std::abs(
                static_cast<int>(setOut.shadowDarkOutOfBounds[c]) -
                static_cast<int>(heapOut.shadowDarkOutOfBounds[c])) <= 1);
    }
}

TEST_CASE(
    "ShaderValidator rejects incompatible bindings, push budget, stage, and IO before driver calls",
    "[rhi-shader-validator-mismatch-reject]") {
    auto h = DeviceHarness::open("rhi-shader-validator-mismatch-reject");
    auto& dev = *h.device;

    const auto vsWords = readSpirvFile(shaderDirPath() / "rhi_offscreen_quad.vert.spv");
    const auto fsWords = readSpirvFile(shaderDirPath() / "rhi_display_parity.frag.spv");
    const auto csWords = readSpirvFile(shaderDirPath() / "rhi_bindless_parity.comp.spv");

    rhi::ShaderMeta validVsMeta{};
    validVsMeta.debugId = "valid.vert";
    validVsMeta.stage = rhi::ShaderStage::Vertex;
    auto validVs = dev.shaders().createFromSpirv(vsWords, validVsMeta);
    REQUIRE(validVs.has_value());

    // 1. Push constant budget overflow (> 128B)
    {
        rhi::ShaderMeta m{};
        m.debugId = "push_overflow.comp";
        m.stage = rhi::ShaderStage::Compute;
        m.pushConstantBytes = 144u;
        auto sh = dev.shaders().createFromSpirv(csWords, m);
        REQUIRE(sh.has_value());
        auto p =
            dev.pipelines().getOrCreateComputePipeline(rhi::ComputePipelineDesc{*sh, {}, "bad"});
        REQUIRE_FALSE(p.has_value());
        CHECK(p.error().category == core::ErrorCategory::InvalidArguments);
        CHECK(p.error().message.find("push_overflow.comp") != std::string::npos);
        CHECK(p.error().message.find("144") != std::string::npos);
        dev.shaders().destroy(*sh);
    }

    // 2. Fragment colorOutputCount > GraphicsPipelineDesc::colorFormatCount
    {
        rhi::ShaderMeta m{};
        m.debugId = "mrt_mismatch.frag";
        m.stage = rhi::ShaderStage::Fragment;
        m.colorOutputCount = 2u;
        auto sh = dev.shaders().createFromSpirv(fsWords, m);
        REQUIRE(sh.has_value());
        rhi::GraphicsPipelineDesc gd{};
        gd.vertexShader = *validVs;
        gd.fragmentShader = *sh;
        gd.colorFormatCount = 1u;
        gd.colorFormats[0] = rhi::Format::Rgba8Unorm;
        auto p = dev.pipelines().getOrCreateGraphicsPipeline(gd);
        REQUIRE_FALSE(p.has_value());
        CHECK(p.error().category == core::ErrorCategory::InvalidArguments);
        CHECK(p.error().message.find("mrt_mismatch.frag") != std::string::npos);
        dev.shaders().destroy(*sh);
    }

    // 3. Stage mismatch (Fragment shader passed as Compute)
    {
        rhi::ShaderMeta m{};
        m.debugId = "wrong_stage.frag";
        m.stage = rhi::ShaderStage::Fragment;
        auto sh = dev.shaders().createFromSpirv(fsWords, m);
        REQUIRE(sh.has_value());
        auto p =
            dev.pipelines().getOrCreateComputePipeline(rhi::ComputePipelineDesc{*sh, {}, "bad"});
        REQUIRE_FALSE(p.has_value());
        CHECK(p.error().category == core::ErrorCategory::InvalidArguments);
        CHECK(p.error().message.find("wrong_stage.frag") != std::string::npos);
        dev.shaders().destroy(*sh);
    }

    // 4. Non-zero descriptor set (set = 1)
    {
        rhi::ShaderMeta m{};
        m.debugId = "bad_set.comp";
        m.stage = rhi::ShaderStage::Compute;
        m.bindings.push_back(
            rhi::ShaderBindingDesc{
                1u, 0u, rhi::ShaderBindingType::SampledImage, 1u, false, true, "uBadSet"});
        auto sh = dev.shaders().createFromSpirv(csWords, m);
        REQUIRE(sh.has_value());
        auto p =
            dev.pipelines().getOrCreateComputePipeline(rhi::ComputePipelineDesc{*sh, {}, "bad"});
        REQUIRE_FALSE(p.has_value());
        CHECK(p.error().message.find("set=1") != std::string::npos);
        dev.shaders().destroy(*sh);
    }

    // 5. Out-of-range binding slot (set = 0, binding = 7)
    {
        rhi::ShaderMeta m{};
        m.debugId = "bad_binding.frag";
        m.stage = rhi::ShaderStage::Fragment;
        m.colorOutputCount = 1u;
        m.bindings.push_back(
            rhi::ShaderBindingDesc{
                0u,
                7u,
                rhi::ShaderBindingType::CombinedImageSampler,
                1u,
                false,
                true,
                "uLegacyShadow"});
        auto sh = dev.shaders().createFromSpirv(fsWords, m);
        REQUIRE(sh.has_value());
        rhi::GraphicsPipelineDesc gd{};
        gd.vertexShader = *validVs;
        gd.fragmentShader = *sh;
        gd.colorFormatCount = 1u;
        gd.colorFormats[0] = rhi::Format::Rgba8Unorm;
        auto p = dev.pipelines().getOrCreateGraphicsPipeline(gd);
        REQUIRE_FALSE(p.has_value());
        CHECK(p.error().message.find("binding=7") != std::string::npos);
        dev.shaders().destroy(*sh);
    }

    // 6. Descriptor type mismatch at Set 0 binding 0 (CombinedImageSampler instead of SampledImage)
    {
        rhi::ShaderMeta m{};
        m.debugId = "bad_type.frag";
        m.stage = rhi::ShaderStage::Fragment;
        m.colorOutputCount = 1u;
        m.bindings.push_back(
            rhi::ShaderBindingDesc{
                0u,
                0u,
                rhi::ShaderBindingType::CombinedImageSampler,
                1u,
                false,
                true,
                "uCombined"});
        auto sh = dev.shaders().createFromSpirv(fsWords, m);
        REQUIRE(sh.has_value());
        rhi::GraphicsPipelineDesc gd{};
        gd.vertexShader = *validVs;
        gd.fragmentShader = *sh;
        gd.colorFormatCount = 1u;
        gd.colorFormats[0] = rhi::Format::Rgba8Unorm;
        auto p = dev.pipelines().getOrCreateGraphicsPipeline(gd);
        REQUIRE_FALSE(p.has_value());
        CHECK(p.error().message.find("combined_image_sampler") != std::string::npos);
        CHECK(p.error().message.find("sampled_image") != std::string::npos);
        dev.shaders().destroy(*sh);
    }

    // 7. Missing vertex input location required by vertex shader reflection
    {
        rhi::ShaderMeta m{};
        m.debugId = "needs_pos.vert";
        m.stage = rhi::ShaderStage::Vertex;
        m.vertexInputs.push_back(rhi::ShaderVertexInputDesc{0u, 106u, "inPosition"});
        auto sh = dev.shaders().createFromSpirv(vsWords, m);
        REQUIRE(sh.has_value());
        rhi::GraphicsPipelineDesc gd{};
        gd.vertexShader = *sh;
        gd.colorFormatCount = 1u;
        gd.colorFormats[0] = rhi::Format::Rgba8Unorm;
        auto p = dev.pipelines().getOrCreateGraphicsPipeline(gd);
        REQUIRE_FALSE(p.has_value());
        CHECK(p.error().message.find("location=0") != std::string::npos);
        dev.shaders().destroy(*sh);
    }

    // 8. Fixed descriptor array count exceeding active Global Bindless capacity
    {
        const std::uint32_t overCap = dev.binding().limits().sampledImageCapacity + 1u;
        rhi::ShaderMeta m{};
        m.debugId = "over_capacity.frag";
        m.stage = rhi::ShaderStage::Fragment;
        m.colorOutputCount = 1u;
        m.bindings.push_back(
            rhi::ShaderBindingDesc{
                0u, 0u, rhi::ShaderBindingType::SampledImage, overCap, false, true, "uHugeArray"});
        auto sh = dev.shaders().createFromSpirv(fsWords, m);
        REQUIRE(sh.has_value());
        rhi::GraphicsPipelineDesc gd{};
        gd.vertexShader = *validVs;
        gd.fragmentShader = *sh;
        gd.colorFormatCount = 1u;
        gd.colorFormats[0] = rhi::Format::Rgba8Unorm;
        auto p = dev.pipelines().getOrCreateGraphicsPipeline(gd);
        REQUIRE_FALSE(p.has_value());
        CHECK(p.error().message.find("over_capacity.frag") != std::string::npos);
        CHECK(p.error().message.find("capacity=") != std::string::npos);
        dev.shaders().destroy(*sh);
    }

    // 9. Vertex input numeric type mismatch (shader expects R32_UINT=98, attribute supplies
    // Rgba32Float)
    {
        rhi::ShaderMeta m{};
        m.debugId = "uint_in.vert";
        m.stage = rhi::ShaderStage::Vertex;
        m.vertexInputs.push_back(rhi::ShaderVertexInputDesc{0u, 98u, "inJointIdx"});
        auto sh = dev.shaders().createFromSpirv(vsWords, m);
        REQUIRE(sh.has_value());
        rhi::GraphicsPipelineDesc gd{};
        gd.vertexShader = *sh;
        gd.vertexInput.bindings.push_back({0u, 16u, rhi::VertexInputRate::PerVertex});
        gd.vertexInput.attributes.push_back({0u, 0u, rhi::Format::Rgba32Float, 0u});
        gd.colorFormatCount = 1u;
        gd.colorFormats[0] = rhi::Format::Rgba8Unorm;
        auto p = dev.pipelines().getOrCreateGraphicsPipeline(gd);
        REQUIRE_FALSE(p.has_value());
        CHECK(p.error().message.find("uint_in.vert") != std::string::npos);
        CHECK(p.error().message.find("location=0") != std::string::npos);
        CHECK(p.error().message.find("numeric type mismatch") != std::string::npos);
        dev.shaders().destroy(*sh);
    }

    // 10. Vertex input component count mismatch (shader expects vec4=109, attribute supplies
    // Rg32Float)
    {
        rhi::ShaderMeta m{};
        m.debugId = "vec4_in.vert";
        m.stage = rhi::ShaderStage::Vertex;
        m.vertexInputs.push_back(rhi::ShaderVertexInputDesc{1u, 109u, "inColor"});
        auto sh = dev.shaders().createFromSpirv(vsWords, m);
        REQUIRE(sh.has_value());
        rhi::GraphicsPipelineDesc gd{};
        gd.vertexShader = *sh;
        gd.vertexInput.bindings.push_back({0u, 8u, rhi::VertexInputRate::PerVertex});
        gd.vertexInput.attributes.push_back({1u, 0u, rhi::Format::Rg32Float, 0u});
        gd.colorFormatCount = 1u;
        gd.colorFormats[0] = rhi::Format::Rgba8Unorm;
        auto p = dev.pipelines().getOrCreateGraphicsPipeline(gd);
        REQUIRE_FALSE(p.has_value());
        CHECK(p.error().message.find("vec4_in.vert") != std::string::npos);
        CHECK(p.error().message.find("location=1") != std::string::npos);
        CHECK(p.error().message.find("component count mismatch") != std::string::npos);
        dev.shaders().destroy(*sh);
    }

    // 11. Vertex input scalar bit-width mismatch (shader expects dvec2=115 64-bit, attribute is
    // 32-bit)
    {
        rhi::ShaderMeta m{};
        m.debugId = "dvec2_in.vert";
        m.stage = rhi::ShaderStage::Vertex;
        m.vertexInputs.push_back(rhi::ShaderVertexInputDesc{2u, 115u, "inDoubleUv"});
        auto sh = dev.shaders().createFromSpirv(vsWords, m);
        REQUIRE(sh.has_value());
        rhi::GraphicsPipelineDesc gd{};
        gd.vertexShader = *sh;
        gd.vertexInput.bindings.push_back({0u, 8u, rhi::VertexInputRate::PerVertex});
        gd.vertexInput.attributes.push_back({2u, 0u, rhi::Format::Rg32Float, 0u});
        gd.colorFormatCount = 1u;
        gd.colorFormats[0] = rhi::Format::Rgba8Unorm;
        auto p = dev.pipelines().getOrCreateGraphicsPipeline(gd);
        REQUIRE_FALSE(p.has_value());
        CHECK(p.error().message.find("dvec2_in.vert") != std::string::npos);
        CHECK(p.error().message.find("location=2") != std::string::npos);
        CHECK(p.error().message.find("bit-width mismatch") != std::string::npos);
        dev.shaders().destroy(*sh);
    }

    // 12. Rgb32Float (12B) matches reflected vec3 (VK_FORMAT_R32G32B32_SFLOAT=106) and rejects
    // uvec3 (104) numeric mismatch.
    {
        CHECK(rhi::formatBytesPerPixel(rhi::Format::Rgb32Float) == 12u);
        rhi::ShaderMeta m{};
        m.debugId = "uvec3_in.vert";
        m.stage = rhi::ShaderStage::Vertex;
        m.vertexInputs.push_back(rhi::ShaderVertexInputDesc{0u, 104u, "inUvec3"});
        auto sh = dev.shaders().createFromSpirv(vsWords, m);
        REQUIRE(sh.has_value());
        rhi::GraphicsPipelineDesc gd{};
        gd.vertexShader = *sh;
        gd.vertexInput.bindings.push_back({0u, 12u, rhi::VertexInputRate::PerVertex});
        gd.vertexInput.attributes.push_back({0u, 0u, rhi::Format::Rgb32Float, 0u});
        gd.colorFormatCount = 1u;
        gd.colorFormats[0] = rhi::Format::Rgba8Unorm;
        auto p = dev.pipelines().getOrCreateGraphicsPipeline(gd);
        REQUIRE_FALSE(p.has_value());
        CHECK(p.error().message.find("numeric type mismatch") != std::string::npos);
        dev.shaders().destroy(*sh);
    }

    CHECK(dev.pipelines().cachedPipelineCount() == 0u);
    dev.shaders().destroy(*validVs);
    h.closeAndCheckClean();
}

TEST_CASE(
    "PipelineKey canonical normalization, dedup, and per-field collision resistance",
    "[rhi-pipeline-key-dedup-and-collision]") {
    namespace d = rhi::detail;

    rhi::GraphicsPipelineDesc base{};
    base.vertexSpecs = {{2u, 200u}, {0u, 100u}, {1u, 150u}};
    base.fragmentSpecs = {{5u, 50u}, {3u, 30u}};
    base.vertexInput.bindings = {
        {1u, 16u, rhi::VertexInputRate::PerInstance}, {0u, 32u, rhi::VertexInputRate::PerVertex}};
    base.vertexInput.attributes = {
        {1u, 0u, rhi::Format::Rg32Float, 16u}, {0u, 0u, rhi::Format::Rgba32Float, 0u}};
    base.topology = rhi::PrimitiveTopology::TriangleList;
    base.raster.cullMode = rhi::CullMode::Back;
    base.raster.frontFace = rhi::FrontFace::CounterClockwise;
    base.raster.polygonMode = rhi::PolygonMode::Fill;
    base.raster.depthBiasEnable = true;
    base.raster.dynamicDepthBias = false;
    base.raster.depthBiasConstantFactor = 1.25F;
    base.raster.depthBiasSlopeFactor = 2.0F;
    base.depthStencil.depthTestEnable = true;
    base.depthStencil.depthWriteEnable = true;
    base.depthStencil.depthCompare = rhi::CompareOp::GreaterOrEqual;
    base.colorFormatCount = 1u;
    base.colorFormats[0] = rhi::Format::Rgba16Float;
    base.colorBlends[0].enable = true;
    base.colorBlends[0].srcColor = rhi::BlendFactor::SrcAlpha;
    base.colorBlends[0].dstColor = rhi::BlendFactor::OneMinusSrcAlpha;
    base.depthFormat = rhi::Format::D32Sfloat;
    base.samples = rhi::SampleCount::Count1;
    base.debugName = "base";

    const auto kBase =
        d::buildCanonicalGraphicsKey(0x1111u, 0xAAAAu, "main", 0xBBBBu, "main", base);
    const std::uint64_t hBase = d::hashGraphicsKey(kBase);

    // 1. Reordered specialization constants, vertex bindings/attributes, debugName, and trailing
    //    unused colorFormats must normalize to the exact same key & hash.
    {
        rhi::GraphicsPipelineDesc eq = base;
        eq.vertexSpecs = {{0u, 100u}, {1u, 150u}, {2u, 200u}};
        eq.fragmentSpecs = {{3u, 30u}, {5u, 50u}};
        eq.vertexInput.bindings = {
            {0u, 32u, rhi::VertexInputRate::PerVertex},
            {1u, 16u, rhi::VertexInputRate::PerInstance}};
        eq.vertexInput.attributes = {
            {0u, 0u, rhi::Format::Rgba32Float, 0u}, {1u, 0u, rhi::Format::Rg32Float, 16u}};
        eq.colorFormats[1] = rhi::Format::Rgba8Unorm; // Unused since colorFormatCount == 1
        eq.debugName = "renamed_debug_label";
        const auto kEq =
            d::buildCanonicalGraphicsKey(0x1111u, 0xAAAAu, "main", 0xBBBBu, "main", eq);
        CHECK(kEq == kBase);
        CHECK(d::hashGraphicsKey(kEq) == hBase);
    }

    // 2. When dynamicDepthBias == true, static depth bias floats are ignored; toggling
    // dynamicDepthBias
    //    itself MUST change the key & hash.
    {
        rhi::GraphicsPipelineDesc dynA = base;
        dynA.raster.dynamicDepthBias = true;
        dynA.raster.depthBiasConstantFactor = 1.0F;
        dynA.raster.depthBiasSlopeFactor = 1.0F;

        rhi::GraphicsPipelineDesc dynB = dynA;
        dynB.raster.depthBiasConstantFactor = 99.0F;
        dynB.raster.depthBiasSlopeFactor = -42.0F;

        const auto kDynA =
            d::buildCanonicalGraphicsKey(0x1111u, 0xAAAAu, "main", 0xBBBBu, "main", dynA);
        const auto kDynB =
            d::buildCanonicalGraphicsKey(0x1111u, 0xAAAAu, "main", 0xBBBBu, "main", dynB);
        CHECK(kDynA == kDynB);
        CHECK(d::hashGraphicsKey(kDynA) == d::hashGraphicsKey(kDynB));
        CHECK_FALSE(kDynA == kBase);
        CHECK(d::hashGraphicsKey(kDynA) != hBase);
    }

    // 3. Every individual static field mutation must yield a distinct key & hash.
    const auto assertMutDiff = [&](auto mutator) {
        rhi::GraphicsPipelineDesc m = base;
        mutator(m);
        const auto km = d::buildCanonicalGraphicsKey(0x1111u, 0xAAAAu, "main", 0xBBBBu, "main", m);
        CHECK_FALSE(km == kBase);
        CHECK(d::hashGraphicsKey(km) != hBase);
    };

    assertMutDiff([](auto& d) { d.topology = rhi::PrimitiveTopology::LineList; });
    assertMutDiff([](auto& d) { d.raster.cullMode = rhi::CullMode::None; });
    assertMutDiff([](auto& d) { d.raster.frontFace = rhi::FrontFace::Clockwise; });
    assertMutDiff([](auto& d) { d.raster.polygonMode = rhi::PolygonMode::Line; });
    assertMutDiff([](auto& d) { d.raster.depthClampEnable = true; });
    assertMutDiff([](auto& d) { d.raster.depthBiasEnable = false; });
    assertMutDiff([](auto& d) { d.raster.depthBiasConstantFactor = 2.5F; });
    assertMutDiff([](auto& d) { d.raster.depthBiasSlopeFactor = 3.5F; });
    assertMutDiff([](auto& d) { d.depthStencil.depthTestEnable = false; });
    assertMutDiff([](auto& d) { d.depthStencil.depthWriteEnable = false; });
    assertMutDiff([](auto& d) { d.depthStencil.depthCompare = rhi::CompareOp::Less; });
    assertMutDiff([](auto& d) { d.colorFormats[0] = rhi::Format::Rgba8Unorm; });
    assertMutDiff([](auto& d) { d.colorBlends[0].enable = false; });
    assertMutDiff([](auto& d) { d.colorBlends[0].colorWriteMask = 0x7u; });
    assertMutDiff([](auto& d) { d.depthFormat = rhi::Format::D16Unorm; });
    assertMutDiff([](auto& d) { d.samples = rhi::SampleCount::Count4; });
    assertMutDiff([](auto& d) { d.viewMask = 0x3u; });
    assertMutDiff([](auto& d) { d.vertexSpecs[0].valueBits = 999u; });
    assertMutDiff([](auto& d) { d.vertexInput.bindings[0].stride = 64u; });
    assertMutDiff([](auto& d) { d.vertexInput.attributes[0].offset = 4u; });

    // Layout hash / shader content hash / entry point mutations.
    CHECK(
        d::hashGraphicsKey(
            d::buildCanonicalGraphicsKey(0x2222u, 0xAAAAu, "main", 0xBBBBu, "main", base)) !=
        hBase);
    CHECK(
        d::hashGraphicsKey(
            d::buildCanonicalGraphicsKey(0x1111u, 0xCCCCu, "main", 0xBBBBu, "main", base)) !=
        hBase);
    CHECK(
        d::hashGraphicsKey(
            d::buildCanonicalGraphicsKey(0x1111u, 0xAAAAu, "vsMain", 0xBBBBu, "main", base)) !=
        hBase);

    // Compute key spec normalization & distinction.
    const auto ck1 = d::buildCanonicalComputeKey(
        0x1111u, 0xDEADu, "main", std::array<rhi::SpecializationEntry, 2>{{{2u, 8u}, {0u, 4u}}});
    const auto ck2 = d::buildCanonicalComputeKey(
        0x1111u, 0xDEADu, "main", std::array<rhi::SpecializationEntry, 2>{{{0u, 4u}, {2u, 8u}}});
    const auto ck3 = d::buildCanonicalComputeKey(
        0x1111u, 0xDEADu, "main", std::array<rhi::SpecializationEntry, 2>{{{0u, 5u}, {2u, 8u}}});
    CHECK(ck1 == ck2);
    CHECK(d::hashComputeKey(ck1) == d::hashComputeKey(ck2));
    CHECK_FALSE(ck1 == ck3);
    CHECK(d::hashComputeKey(ck1) != d::hashComputeKey(ck3));
}

TEST_CASE(
    "Dynamic viewport, scissor, and clear/loadOp changes never trigger PSO rebuilds",
    "[rhi-pipeline-dynamic-viewport-no-rebuild]") {
    auto h = DeviceHarness::open("rhi-pipeline-dynamic-viewport-no-rebuild");
    auto& dev = *h.device;

    REQUIRE(dev.shaders().loadManifest(shaderDirPath()).has_value());
    auto vs = dev.shaders().getOrLoad("rhi_offscreen_quad.vert");
    auto fs = dev.shaders().getOrLoad("rhi_offscreen_quad.frag");
    REQUIRE(vs.has_value());
    REQUIRE(fs.has_value());

    rhi::GraphicsPipelineDesc psoDesc{};
    psoDesc.vertexShader = *vs;
    psoDesc.fragmentShader = *fs;
    psoDesc.raster.cullMode = rhi::CullMode::None;
    psoDesc.colorFormatCount = 1u;
    psoDesc.colorFormats[0] = rhi::Format::Rgba8Unorm;
    psoDesc.debugName = "r3.dynamic_vp";

    // Prewarm once -> 1 new PSO; second prewarm -> 0 new PSOs (cache hit).
    const auto warm1 = dev.pipelines().prewarm(std::span{&psoDesc, 1u});
    REQUIRE(warm1.has_value());
    CHECK(*warm1 == 1u);
    const auto warm2 = dev.pipelines().prewarm(std::span{&psoDesc, 1u});
    REQUIRE(warm2.has_value());
    CHECK(*warm2 == 0u);
    CHECK(dev.pipelines().cachedPipelineCount() == 1u);
    CHECK(dev.pipelines().cacheMisses() == 1u);
    CHECK(dev.pipelines().cacheHits() >= 1u);

    auto pipe = dev.pipelines().getOrCreateGraphicsPipeline(psoDesc);
    REQUIRE(pipe.has_value());

    // Create two 2x2 solid textures: Red (255, 0, 0, 255) and Green (0, 255, 0, 255).
    const auto makeSolidTex = [&](std::array<std::uint8_t, 4> rgba) {
        rhi::ImageDesc id{};
        id.format = rhi::Format::Rgba8Unorm;
        id.width = 2u;
        id.height = 2u;
        id.usage = rhi::ImageUsage::Sampled | rhi::ImageUsage::TransferDst;
        auto img = dev.images().create(id);
        REQUIRE(img.has_value());
        std::array<std::uint8_t, 16> px{};
        for (std::size_t i = 0u; i < 4u; ++i) {
            std::memcpy(px.data() + i * 4u, rgba.data(), 4u);
        }
        rhi::ImageUploadRegion reg{};
        reg.imageExtent = {2u, 2u, 1u};
        REQUIRE(dev.uploader().enqueueImageUpload(*img, reg, std::as_bytes(std::span{px})));
        auto b = dev.uploader().flush();
        REQUIRE(b.has_value());
        auto a = dev.uploader().acquireOnGraphics(*b);
        REQUIRE(a.has_value());
        REQUIRE(dev.queues().wait(*a).has_value());
        return *img;
    };

    const rhi::ImageHandle redImg = makeSolidTex({255u, 0u, 0u, 255u});
    const rhi::ImageHandle greenImg = makeSolidTex({0u, 255u, 0u, 255u});
    auto redBind = dev.binding().registerSampledImage(*dev.images().getDefaultView(redImg));
    auto greenBind = dev.binding().registerSampledImage(*dev.images().getDefaultView(greenImg));
    auto sampBind =
        dev.binding().registerSampler(dev.samplers().preset(rhi::SamplerPreset::PointClamp));
    REQUIRE(redBind.has_value());
    REQUIRE(greenBind.has_value());
    REQUIRE(sampBind.has_value());

    rhi::ImageDesc rtDesc{};
    rtDesc.format = rhi::Format::Rgba8Unorm;
    rtDesc.width = 16u;
    rtDesc.height = 16u;
    rtDesc.usage = rhi::ImageUsage::ColorAttachment | rhi::ImageUsage::TransferSrc;
    auto rtImg = dev.images().create(rtDesc);
    REQUIRE(rtImg.has_value());
    auto rtView = dev.images().getDefaultView(*rtImg);
    REQUIRE(rtView.has_value());

    auto cmd = dev.createCommandContext(rhi::QueueType::Graphics);
    REQUIRE(cmd.has_value());

    struct QuadPush {
        std::uint32_t texSlot = 0u;
        std::uint32_t sampSlot = 0u;
        std::uint32_t p0 = 0u;
        std::uint32_t p1 = 0u;
    };

    // Pass 1: Clear to blue (0, 0, 50, 255), draw red in left half viewport (0..8, 0..16).
    // Pass 2: LoadOp::Load, draw green in right half viewport (8..16, 0..16).
    REQUIRE(dev.beginFrame().has_value());
    REQUIRE((*cmd)->begin().has_value());
    const rhi::ImageBarrier toColor{
        *rtImg,
        rhi::SubresourceRange{rhi::ImageAspect::Color, 0u, 1u, 0u, 1u},
        rhi::ImageLayout::Undefined,
        rhi::ImageLayout::ColorAttachment,
        rhi::PipelineStage::None,
        rhi::AccessFlags::None,
        rhi::PipelineStage::ColorAttachmentOutput,
        rhi::AccessFlags::ColorAttachmentWrite};
    (*cmd)->barrier({}, std::span{&toColor, 1u});

    {
        rhi::ColorAttachmentInfo ca{};
        ca.view = *rtView;
        ca.loadOp = rhi::LoadOp::Clear;
        ca.storeOp = rhi::StoreOp::Store;
        ca.clearValue.rgba = {0.0F, 0.0F, 50.0F / 255.0F, 1.0F};
        rhi::RenderingInfo ri{};
        ri.renderArea = {{0, 0}, {16u, 16u}};
        ri.colorAttachments = std::span{&ca, 1u};
        rhi::ScopedRendering sr(**cmd, ri);
        (*cmd)->bindPipeline(*pipe);
        (*cmd)->setViewport(rhi::Viewport{0.0F, 0.0F, 8.0F, 16.0F, 0.0F, 1.0F});
        (*cmd)->setScissor(rhi::Rect2D{{0, 0}, {8u, 16u}});
        (*cmd)->pushConstants(QuadPush{redBind->shaderIndex, sampBind->shaderIndex, 0u, 0u});
        (*cmd)->draw(3u);
    }

    const rhi::ImageBarrier midBarrier{
        *rtImg,
        rhi::SubresourceRange{rhi::ImageAspect::Color, 0u, 1u, 0u, 1u},
        rhi::ImageLayout::ColorAttachment,
        rhi::ImageLayout::ColorAttachment,
        rhi::PipelineStage::ColorAttachmentOutput,
        rhi::AccessFlags::ColorAttachmentWrite,
        rhi::PipelineStage::ColorAttachmentOutput,
        rhi::AccessFlags::ColorAttachmentRead | rhi::AccessFlags::ColorAttachmentWrite};
    (*cmd)->barrier({}, std::span{&midBarrier, 1u});

    {
        rhi::ColorAttachmentInfo ca{};
        ca.view = *rtView;
        ca.loadOp = rhi::LoadOp::Load;
        ca.storeOp = rhi::StoreOp::Store;
        rhi::RenderingInfo ri{};
        ri.renderArea = {{0, 0}, {16u, 16u}};
        ri.colorAttachments = std::span{&ca, 1u};
        rhi::ScopedRendering sr(**cmd, ri);
        (*cmd)->bindPipeline(*pipe);
        (*cmd)->setViewport(rhi::Viewport{8.0F, 0.0F, 8.0F, 16.0F, 0.0F, 1.0F});
        (*cmd)->setScissor(rhi::Rect2D{{8, 0}, {8u, 16u}});
        (*cmd)->pushConstants(QuadPush{greenBind->shaderIndex, sampBind->shaderIndex, 0u, 0u});
        (*cmd)->draw(3u);
    }

    const rhi::ImageBarrier toSrc{
        *rtImg,
        rhi::SubresourceRange{rhi::ImageAspect::Color, 0u, 1u, 0u, 1u},
        rhi::ImageLayout::ColorAttachment,
        rhi::ImageLayout::TransferSrc,
        rhi::PipelineStage::ColorAttachmentOutput,
        rhi::AccessFlags::ColorAttachmentWrite,
        rhi::PipelineStage::Copy,
        rhi::AccessFlags::TransferRead};
    (*cmd)->barrier({}, std::span{&toSrc, 1u});
    auto sp1 = (*cmd)->submit();
    REQUIRE(sp1.has_value());
    dev.endFrame(*sp1);

    auto rb1 = dev.readback().readbackImage(*rtImg);
    REQUIRE(rb1.has_value());
    auto px1 = dev.readback().wait(*rb1);
    REQUIRE(px1.has_value());
    const auto pixelAt = [&](const std::vector<std::byte>& buf, std::uint32_t x, std::uint32_t y) {
        const std::size_t idx = (static_cast<std::size_t>(y) * 16u + x) * 4u;
        return std::array<std::uint8_t, 4>{
            std::to_integer<std::uint8_t>(buf[idx + 0u]),
            std::to_integer<std::uint8_t>(buf[idx + 1u]),
            std::to_integer<std::uint8_t>(buf[idx + 2u]),
            std::to_integer<std::uint8_t>(buf[idx + 3u])};
    };
    CHECK(pixelAt(*px1, 3u, 8u) == std::array<std::uint8_t, 4>{255u, 0u, 0u, 255u});
    CHECK(pixelAt(*px1, 12u, 8u) == std::array<std::uint8_t, 4>{0u, 255u, 0u, 255u});

    // Pass 3: Clear to (10, 20, 30, 255), full viewport, center-only scissor (4..12, 4..12).
    REQUIRE(dev.beginFrame().has_value());
    REQUIRE((*cmd)->begin().has_value());
    const rhi::ImageBarrier backToColor{
        *rtImg,
        rhi::SubresourceRange{rhi::ImageAspect::Color, 0u, 1u, 0u, 1u},
        rhi::ImageLayout::TransferSrc,
        rhi::ImageLayout::ColorAttachment,
        rhi::PipelineStage::Copy,
        rhi::AccessFlags::TransferRead,
        rhi::PipelineStage::ColorAttachmentOutput,
        rhi::AccessFlags::ColorAttachmentWrite};
    (*cmd)->barrier({}, std::span{&backToColor, 1u});
    {
        rhi::ColorAttachmentInfo ca{};
        ca.view = *rtView;
        ca.loadOp = rhi::LoadOp::Clear;
        ca.storeOp = rhi::StoreOp::Store;
        ca.clearValue.rgba = {10.0F / 255.0F, 20.0F / 255.0F, 30.0F / 255.0F, 1.0F};
        rhi::RenderingInfo ri{};
        ri.renderArea = {{0, 0}, {16u, 16u}};
        ri.colorAttachments = std::span{&ca, 1u};
        rhi::ScopedRendering sr(**cmd, ri);
        (*cmd)->bindPipeline(*pipe);
        (*cmd)->setViewport(rhi::Viewport{0.0F, 0.0F, 16.0F, 16.0F, 0.0F, 1.0F});
        (*cmd)->setScissor(rhi::Rect2D{{4, 4}, {8u, 8u}});
        (*cmd)->pushConstants(QuadPush{redBind->shaderIndex, sampBind->shaderIndex, 0u, 0u});
        (*cmd)->draw(3u);
    }
    (*cmd)->barrier({}, std::span{&toSrc, 1u});
    auto sp2 = (*cmd)->submit();
    REQUIRE(sp2.has_value());
    dev.endFrame(*sp2);

    auto rb2 = dev.readback().readbackImage(*rtImg);
    REQUIRE(rb2.has_value());
    auto px2 = dev.readback().wait(*rb2);
    REQUIRE(px2.has_value());
    CHECK(pixelAt(*px2, 1u, 1u) == std::array<std::uint8_t, 4>{10u, 20u, 30u, 255u});
    CHECK(pixelAt(*px2, 8u, 8u) == std::array<std::uint8_t, 4>{255u, 0u, 0u, 255u});

    // Zero PSO rebuilds across all dynamic viewport/scissor/clear/loadOp mutations!
    CHECK(dev.pipelines().cachedPipelineCount() == 1u);
    CHECK(dev.pipelines().cacheMisses() == 1u);

    dev.binding().unregister(redBind->handle);
    dev.binding().unregister(greenBind->handle);
    dev.binding().unregister(sampBind->handle);
    REQUIRE(dev.images().destroy(redImg).has_value());
    REQUIRE(dev.images().destroy(greenImg).has_value());
    REQUIRE(dev.images().destroy(*rtImg).has_value());
    cmd->reset();
    h.closeAndCheckClean();
}

TEST_CASE(
    "DriverPipelineCache persists 56B validated header on close and reloads on next startup",
    "[rhi-driver-cache-roundtrip]") {
    const fs::path cacheDir = testOutputRoot() / "rhi-driver-cache-roundtrip-store";
    std::error_code ec;
    fs::remove_all(cacheDir, ec);
    const fs::path cacheFile = cacheDir / rhi::detail::kDriverPipelineCacheFilename;

    rhi::DeviceCaps savedCaps{};
    // Session 1: Cold start -> compile graphics & compute PSOs -> Device::close() writes cache.
    {
        auto h = DeviceHarness::open(
            "rhi-driver-cache-roundtrip-s1", rhi::BindingBackendPreference::Auto, cacheDir);
        auto& dev = *h.device;
        savedCaps = dev.caps();

        const auto st = dev.pipelines().driverCacheStatus();
        CHECK(st.persistenceEnabled);
        CHECK_FALSE(st.loadedFromDisk);
        CHECK_FALSE(st.fellBackToEmpty);

        REQUIRE(dev.shaders().loadManifest(shaderDirPath()).has_value());
        auto vs = dev.shaders().getOrLoad("rhi_offscreen_quad.vert");
        auto fs = dev.shaders().getOrLoad("rhi_display_parity.frag");
        auto cs = dev.shaders().getOrLoad("rhi_bindless_parity.comp");
        REQUIRE(vs.has_value());
        REQUIRE(fs.has_value());
        REQUIRE(cs.has_value());

        rhi::GraphicsPipelineDesc gd{};
        gd.vertexShader = *vs;
        gd.fragmentShader = *fs;
        gd.colorFormatCount = 1u;
        gd.colorFormats[0] = rhi::Format::Rgba8Unorm;
        REQUIRE(dev.pipelines().getOrCreateGraphicsPipeline(gd).has_value());
        REQUIRE(dev.pipelines()
                    .getOrCreateComputePipeline(rhi::ComputePipelineDesc{*cs, {}, "c"})
                    .has_value());

        h.closeAndCheckClean();
    }

    // Verify on-disk 56-byte header + checksum + zero leftover .tmp files.
    REQUIRE(fs::is_regular_file(cacheFile));
    const auto raw = readAllBytes(cacheFile);
    REQUIRE(raw.size() >= sizeof(rhi::detail::DriverCacheHeader));
    rhi::detail::DriverCacheHeader hdr{};
    std::memcpy(&hdr, raw.data(), sizeof(hdr));
    CHECK(hdr.magic == std::array<char, 4>{'A', 'R', 'P', 'C'});
    CHECK(hdr.schemaVersion == 1u);
    CHECK(hdr.bindingBackend == static_cast<std::uint32_t>(savedCaps.bindingBackend));
    CHECK(hdr.vendorId == savedCaps.vendorId);
    CHECK(hdr.deviceId == savedCaps.deviceId);
    CHECK(hdr.driverVersion == savedCaps.driverVersion);
    CHECK(hdr.pipelineCacheUuid == savedCaps.pipelineCacheUuid);
    const std::size_t payloadLen = raw.size() - sizeof(hdr);
    CHECK(hdr.payloadSize == payloadLen);
    CHECK(hdr.payloadHash64 == core::hashBytes(std::span{raw}.subspan(sizeof(hdr))));

    for (const auto& entry : fs::directory_iterator(cacheDir)) {
        CHECK(entry.path().extension() != ".tmp");
    }

    // Session 2: Warm start -> validates and loads cache from disk cleanly.
    {
        auto h = DeviceHarness::open(
            "rhi-driver-cache-roundtrip-s2", rhi::BindingBackendPreference::Auto, cacheDir);
        auto& dev = *h.device;

        const auto st = dev.pipelines().driverCacheStatus();
        CHECK(st.persistenceEnabled);
        CHECK(st.loadedFromDisk);
        CHECK_FALSE(st.fellBackToEmpty);
        CHECK(st.loadedPayloadBytes == payloadLen);

        REQUIRE(dev.shaders().loadManifest(shaderDirPath()).has_value());
        auto vs = dev.shaders().getOrLoad("rhi_offscreen_quad.vert");
        auto fs = dev.shaders().getOrLoad("rhi_display_parity.frag");
        REQUIRE(vs.has_value());
        REQUIRE(fs.has_value());
        rhi::GraphicsPipelineDesc gd{};
        gd.vertexShader = *vs;
        gd.fragmentShader = *fs;
        gd.colorFormatCount = 1u;
        gd.colorFormats[0] = rhi::Format::Rgba8Unorm;
        REQUIRE(dev.pipelines().getOrCreateGraphicsPipeline(gd).has_value());

        h.closeAndCheckClean();
    }
}

TEST_CASE(
    "DriverPipelineCache degrades safely to empty cache on corrupt or mismatched files",
    "[rhi-driver-cache-corrupt-and-mismatch-fallback]") {
    const fs::path rootDir = testOutputRoot() / "rhi-driver-cache-fallback-cases";
    std::error_code ec;
    fs::remove_all(rootDir, ec);

    // First produce a valid baseline cache blob.
    const fs::path seedDir = rootDir / "seed";
    {
        auto h = DeviceHarness::open(
            "rhi-driver-cache-seed", rhi::BindingBackendPreference::Auto, seedDir);
        REQUIRE(h.device->shaders().loadManifest(shaderDirPath()).has_value());
        auto cs = h.device->shaders().getOrLoad("rhi_bindless_parity.comp");
        REQUIRE(cs.has_value());
        REQUIRE(h.device->pipelines().getOrCreateComputePipeline({*cs, {}, "seed"}).has_value());
        h.closeAndCheckClean();
    }
    const auto validBlob = readAllBytes(seedDir / rhi::detail::kDriverPipelineCacheFilename);
    REQUIRE(validBlob.size() > sizeof(rhi::detail::DriverCacheHeader));

    const auto verifyFallback = [&](const std::string& caseName, std::vector<std::byte> mutated) {
        const fs::path caseDir = rootDir / caseName;
        writeAllBytes(caseDir / rhi::detail::kDriverPipelineCacheFilename, mutated);

        auto h = DeviceHarness::open(
            "rhi-driver-cache-fb-" + caseName, rhi::BindingBackendPreference::Auto, caseDir);
        const auto st = h.device->pipelines().driverCacheStatus();
        CHECK(st.persistenceEnabled);
        CHECK_FALSE(st.loadedFromDisk);
        CHECK(st.fellBackToEmpty);

        // Must still build PSOs normally on the fallback empty VkPipelineCache.
        REQUIRE(h.device->shaders().loadManifest(shaderDirPath()).has_value());
        auto cs = h.device->shaders().getOrLoad("rhi_bindless_parity.comp");
        REQUIRE(cs.has_value());
        REQUIRE(h.device->pipelines().getOrCreateComputePipeline({*cs, {}, "fb"}).has_value());

        CHECK(diagHasEvent(*h.diag, core::LogLevel::Warning, "rhi.pipeline_cache.fallback"));
        h.closeAndCheckClean();
    };

    // Case 1: Truncated file (< 56B header)
    verifyFallback("truncated", std::vector<std::byte>(12u, std::byte{0x41}));

    // Case 2: Bad magic bytes
    {
        auto b = validBlob;
        b[0] = std::byte{'B'};
        b[1] = std::byte{'A'};
        b[2] = std::byte{'D'};
        b[3] = std::byte{'!'};
        verifyFallback("bad-magic", std::move(b));
    }

    // Case 3: Flipped payload byte (checksum mismatch)
    {
        auto b = validBlob;
        b.back() = b.back() ^ std::byte{0xFF};
        verifyFallback("corrupt-payload", std::move(b));
    }

    // Case 4: Mutated pipelineCacheUuid & driverVersion with intact payload hash
    {
        auto b = validBlob;
        rhi::detail::DriverCacheHeader hdr{};
        std::memcpy(&hdr, b.data(), sizeof(hdr));
        hdr.pipelineCacheUuid[0] ^= 0x5Au;
        hdr.driverVersion += 1u;
        std::memcpy(b.data(), &hdr, sizeof(hdr));
        verifyFallback("uuid-mismatch", std::move(b));
    }
}

TEST_CASE(
    "Transactional shader/PSO hot reload rolls back on error and retires safely across in-flight "
    "frames",
    "[rhi-pipeline-hot-reload-retire-safety]") {
    auto h = DeviceHarness::open(
        "rhi-pipeline-hot-reload-retire-safety", rhi::BindingBackendPreference::Auto, {}, 2u);
    auto& dev = *h.device;

    REQUIRE(dev.shaders().loadManifest(shaderDirPath()).has_value());
    auto vs = dev.shaders().getOrLoad("rhi_offscreen_quad.vert");
    auto fsHandle = dev.shaders().getOrLoad("rhi_offscreen_quad.frag");
    REQUIRE(vs.has_value());
    REQUIRE(fsHandle.has_value());
    const std::uint64_t originalHash = dev.shaders().findMeta(*fsHandle)->contentHash64;

    // Candidate V2 fragment shader: rhi_display_parity.frag applies Reinhard c/(1+c),
    // turning solid red (1.0, 0, 0, 1) -> (0.5, 0, 0, 1) (~128, 0, 0, 255)!
    const auto v2SpvPath = shaderDirPath() / "rhi_display_parity.frag.spv";
    const auto v2MetaPath = shaderDirPath() / "rhi_display_parity.frag.armeta";
    const auto v2Words = readSpirvFile(v2SpvPath);
    const auto v2Meta = rhi::ShaderLibrary::parseMetaFile(v2MetaPath);
    REQUIRE(v2Meta.has_value());

    rhi::GraphicsPipelineDesc psoDesc{};
    psoDesc.vertexShader = *vs;
    psoDesc.fragmentShader = *fsHandle;
    psoDesc.raster.cullMode = rhi::CullMode::None;
    psoDesc.colorFormatCount = 1u;
    psoDesc.colorFormats[0] = rhi::Format::Rgba8Unorm;
    psoDesc.debugName = "r3.hot_reload.pipe";
    auto pipe = dev.pipelines().getOrCreateGraphicsPipeline(psoDesc);
    REQUIRE(pipe.has_value());

    // Create 2x2 solid red texture (255, 0, 0, 255).
    rhi::ImageDesc texDesc{};
    texDesc.format = rhi::Format::Rgba8Unorm;
    texDesc.width = 2u;
    texDesc.height = 2u;
    texDesc.usage = rhi::ImageUsage::Sampled | rhi::ImageUsage::TransferDst;
    auto redTex = dev.images().create(texDesc);
    REQUIRE(redTex.has_value());
    std::array<std::uint8_t, 16> redPixels{};
    for (std::size_t i = 0u; i < 4u; ++i) {
        redPixels[i * 4u + 0u] = 255u;
        redPixels[i * 4u + 3u] = 255u;
    }
    rhi::ImageUploadRegion upReg{};
    upReg.imageExtent = {2u, 2u, 1u};
    REQUIRE(dev.uploader().enqueueImageUpload(*redTex, upReg, std::as_bytes(std::span{redPixels})));
    auto upBatch = dev.uploader().flush();
    REQUIRE(upBatch.has_value());
    auto upAcq = dev.uploader().acquireOnGraphics(*upBatch);
    REQUIRE(upAcq.has_value());
    REQUIRE(dev.queues().wait(*upAcq).has_value());

    auto texBind = dev.binding().registerSampledImage(*dev.images().getDefaultView(*redTex));
    auto sampBind =
        dev.binding().registerSampler(dev.samplers().preset(rhi::SamplerPreset::PointClamp));
    REQUIRE(texBind.has_value());
    REQUIRE(sampBind.has_value());

    const auto makeRt = [&]() {
        rhi::ImageDesc rd{};
        rd.format = rhi::Format::Rgba8Unorm;
        rd.width = 4u;
        rd.height = 4u;
        rd.usage = rhi::ImageUsage::ColorAttachment | rhi::ImageUsage::TransferSrc;
        auto img = dev.images().create(rd);
        REQUIRE(img.has_value());
        return *img;
    };
    const rhi::ImageHandle rt0 = makeRt();
    const rhi::ImageHandle rt1 = makeRt();
    const rhi::ImageHandle rt2 = makeRt();

    auto cmd = dev.createCommandContext(rhi::QueueType::Graphics);
    REQUIRE(cmd.has_value());

    const auto submitDrawFrame = [&](rhi::ImageHandle targetRt) -> rhi::SyncPoint {
        REQUIRE(dev.beginFrame().has_value());
        REQUIRE((*cmd)->begin().has_value());
        const rhi::ImageBarrier toColor{
            targetRt,
            rhi::SubresourceRange{rhi::ImageAspect::Color, 0u, 1u, 0u, 1u},
            rhi::ImageLayout::Undefined,
            rhi::ImageLayout::ColorAttachment,
            rhi::PipelineStage::None,
            rhi::AccessFlags::None,
            rhi::PipelineStage::ColorAttachmentOutput,
            rhi::AccessFlags::ColorAttachmentWrite};
        (*cmd)->barrier({}, std::span{&toColor, 1u});
        rhi::ColorAttachmentInfo ca{};
        ca.view = *dev.images().getDefaultView(targetRt);
        ca.loadOp = rhi::LoadOp::Clear;
        ca.storeOp = rhi::StoreOp::Store;
        rhi::RenderingInfo ri{};
        ri.renderArea = {{0, 0}, {4u, 4u}};
        ri.colorAttachments = std::span{&ca, 1u};
        {
            rhi::ScopedRendering sr(**cmd, ri);
            (*cmd)->bindPipeline(*pipe);
            (*cmd)->setViewport(rhi::Viewport{0.0F, 0.0F, 4.0F, 4.0F, 0.0F, 1.0F});
            (*cmd)->setScissor(rhi::Rect2D{{0, 0}, {4u, 4u}});
            gpu::DisplayPushParams pc{};
            pc.hdrImageSlot = texBind->shaderIndex;
            pc.linearSamplerSlot = sampBind->shaderIndex;
            pc.exposureScale = 1.0F;
            pc.gamma = 1.0F;
            (*cmd)->pushConstants(pc);
            (*cmd)->draw(3u);
        }
        const rhi::ImageBarrier toSrc{
            targetRt,
            rhi::SubresourceRange{rhi::ImageAspect::Color, 0u, 1u, 0u, 1u},
            rhi::ImageLayout::ColorAttachment,
            rhi::ImageLayout::TransferSrc,
            rhi::PipelineStage::ColorAttachmentOutput,
            rhi::AccessFlags::ColorAttachmentWrite,
            rhi::PipelineStage::Copy,
            rhi::AccessFlags::TransferRead};
        (*cmd)->barrier({}, std::span{&toSrc, 1u});
        auto sp = (*cmd)->submit();
        REQUIRE(sp.has_value());
        dev.endFrame(*sp);
        return *sp;
    };

    const auto readCenterRed = [&](rhi::ImageHandle targetRt, rhi::SyncPoint waitPt) {
        auto rb = dev.readback().readbackImage(
            targetRt,
            rhi::ImageReadbackDesc{},
            std::array<rhi::QueueWait, 1>{rhi::QueueWait{waitPt, rhi::PipelineStage::Transfer}});
        REQUIRE(rb.has_value());
        auto bytes = dev.readback().wait(*rb);
        REQUIRE(bytes.has_value());
        const std::size_t idx = (2u * 4u + 2u) * 4u;
        return std::to_integer<std::uint8_t>((*bytes)[idx]);
    };

    // Phase 1: Submit 2 in-flight frames with V1 shader, then attempt 3 invalid hot reloads ->
    //          all MUST fail and keep live handle & rendered pixels untouched!
    const rhi::SyncPoint spA = submitDrawFrame(rt0);
    const rhi::SyncPoint spB = submitDrawFrame(rt1);

    // Invalid reload 1: bad SPIR-V magic word
    {
        std::vector<std::uint32_t> badWords = {0xDEADBEEFu, 1u, 2u, 3u, 4u};
        const auto res = dev.reloadShader(*fsHandle, badWords, *v2Meta);
        CHECK_FALSE(res.has_value());
    }
    // Invalid reload 2: push constants exceed 128B budget
    {
        rhi::ShaderMeta badMeta = *v2Meta;
        badMeta.pushConstantBytes = 256u;
        const auto res = dev.reloadShader(*fsHandle, v2Words, badMeta);
        CHECK_FALSE(res.has_value());
    }
    // Invalid reload 3: dependent graphics pipeline expects 1 color output, candidate declares 3
    {
        rhi::ShaderMeta badMeta = *v2Meta;
        badMeta.colorOutputCount = 3u;
        const auto res = dev.reloadShader(*fsHandle, v2Words, badMeta);
        CHECK_FALSE(res.has_value());
    }
    CHECK(dev.shaders().findMeta(*fsHandle)->contentHash64 == originalHash);
    CHECK(readCenterRed(rt0, spA) == 255u);
    CHECK(readCenterRed(rt1, spB) == 255u);

    // Phase 2: Submit 2 in-flight frames with V1, perform valid hot reload WITHOUT waiting idle,
    //          then submit a new frame using the SAME PipelineHandle -> must seamlessly switch to
    //          V2 while RetireQueue protects the 2 in-flight V1 frames until GPU completion!
    const rhi::SyncPoint spInFlight0 = submitDrawFrame(rt0);
    const rhi::SyncPoint spInFlight1 = submitDrawFrame(rt1);

    const auto reloaded = dev.reloadShaderFromFiles(*fsHandle, v2SpvPath, v2MetaPath);
    REQUIRE(reloaded.has_value());
    CHECK(reloaded->rebuiltPipelineCount == 1u);
    CHECK(reloaded->newContentHash64 != originalHash);
    CHECK(dev.shaders().findMeta(*fsHandle)->contentHash64 == reloaded->newContentHash64);
    // Old VkPipeline and old VkShaderModule must be deferred in RetireQueue (NOT destroyed
    // immediately).
    CHECK(dev.retireQueue().pendingRetireCount() >= 2u);

    const rhi::SyncPoint spV2 = submitDrawFrame(rt2);
    CHECK(readCenterRed(rt0, spInFlight0) == 255u);
    CHECK(readCenterRed(rt1, spInFlight1) == 255u);
    const std::uint8_t v2Red = readCenterRed(rt2, spV2);
    CHECK(std::abs(static_cast<int>(v2Red) - 128) <= 2);

    // Wait idle + beginFrame() -> RetireQueue reclaims old VkPipeline & VkShaderModule completely.
    REQUIRE(dev.waitIdle().has_value());
    REQUIRE(dev.beginFrame().has_value());
    CHECK(dev.retireQueue().pendingRetireCount() == 0u);
    CHECK(dev.pipelines().cachedPipelineCount() == 1u);

    dev.binding().unregister(texBind->handle);
    dev.binding().unregister(sampBind->handle);
    REQUIRE(dev.images().destroy(*redTex).has_value());
    REQUIRE(dev.images().destroy(rt0).has_value());
    REQUIRE(dev.images().destroy(rt1).has_value());
    REQUIRE(dev.images().destroy(rt2).has_value());
    cmd->reset();
    h.closeAndCheckClean();
}

TEST_CASE(
    "Shader manifest filesystem failures return errors without losing loaded entries",
    "[rhi-shader-library-load-and-route]") {
    auto h = DeviceHarness::open(
        "shader-manifest-filesystem-errors", rhi::BindingBackendPreference::Auto, {}, 2u);
    auto& shaders = h.device->shaders();
    REQUIRE(shaders.loadManifest(shaderDirPath()));
    const auto known = shaders.getOrLoad("rhi_offscreen_quad.vert");
    REQUIRE(known);
    std::expected<std::size_t, ar::core::Error> result;
    CHECK_NOTHROW(result = shaders.loadManifest(shaderDirPath() / std::wstring(40000, L'x')));
    CHECK_FALSE(result);
    CHECK(shaders.getOrLoad("rhi_offscreen_quad.vert") == known);
}
