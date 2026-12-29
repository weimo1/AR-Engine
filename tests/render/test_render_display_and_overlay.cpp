#include "passes/common/FrameBlackboard.h"
#include <algorithm>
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
#include "core/Memory.h"
#include "render/presentation/OverlayData.h"
#include "render/graph/PassContext.h"
#include "render/graph/RenderGraph.h"
#include "passes/output/DisplayPass.h"
#include "passes/output/OverlayPass.h"
#include "passes/postprocess/BloomPass.h"
#include "passes/postprocess/FxaaPass.h"
#include "passes/postprocess/ShaderLabPass.h"
#include "render/View.h"
#include "rhi/Binding.h"
#include "rhi/Buffer.h"
#include "rhi/CommandContext.h"
#include "rhi/Device.h"
#include "rhi/Image.h"
#include "rhi/Shader.h"

namespace {

namespace core = ar::core;
namespace rhi = ar::rhi;
namespace render = ar::render;
namespace fs = std::filesystem;

constexpr std::uint32_t kWidth = 8u;
constexpr std::uint32_t kHeight = 8u;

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

bool diagHasValidationError(const core::DiagnosticSession& diag) {
    const auto snapshot = diag.recentEntries(core::LogLevel::Error, 0u);
    for (const auto& entry : snapshot.entries) {
        if (entry.eventId == "rhi.validation.error") {
            return true;
        }
    }
    return false;
}

std::uint16_t floatToHalf(float value) noexcept {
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

struct P4bHarness {
    std::string runId;
    fs::path dir;
    std::unique_ptr<core::DiagnosticSession> diag;
    std::unique_ptr<rhi::Device> device;

    static P4bHarness open(const std::string& name, rhi::BindingBackendPreference pref) {
        P4bHarness h;
        h.runId = name;
        h.dir = testOutputRoot() / "render-p4b" / name;
        std::error_code ec;
        fs::remove_all(h.dir, ec);
        fs::create_directories(h.dir);

        core::DiagnosticConfig dcfg{};
        dcfg.outputRoot = h.dir;
        dcfg.runId = name;
        dcfg.minLevel = core::LogLevel::Info;

        core::RunSummaryIdentity id{};
        id.buildId = "render-p4b";
        id.inputHash = "render-p4b";
        id.configuration = "Test";
        id.source.revision = "test";
        id.source.dirty = false;

        auto opened = core::DiagnosticSession::create(std::move(dcfg), std::move(id));
        REQUIRE(opened.has_value());
        h.diag = std::move(*opened);

        rhi::DeviceDesc desc{};
        desc.requestedApi = (pref == rhi::BindingBackendPreference::DescriptorSet13)
                                ? rhi::kApiVersion1_3
                                : rhi::kApiVersion1_4;
        desc.bindingBackend = pref;
        desc.maxFramesInFlight = 2u;
        desc.enableValidation = true;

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
            input.identity.buildId = "render-p4b";
            input.identity.inputHash = "render-p4b";
            input.identity.configuration = "Test";
            input.identity.source.revision = "test";
            input.identity.source.dirty = false;
            const auto finished = diag->finish(input);
            CHECK(finished.diagnosticsComplete);
            diag.reset();
        }
    }
};

struct BackendPixels {
    std::vector<std::uint8_t> finalEv0;
    std::vector<std::uint8_t> finalEvPlus15;
    std::vector<std::uint8_t> debugAlbedo;
    std::vector<std::uint8_t> debugShadow;
    std::vector<std::uint8_t> debugNormal;
    std::vector<std::uint8_t> debugMaterial;
    std::vector<std::uint8_t> debugDepth;
    std::vector<std::uint8_t> debugEmissive;
    std::vector<std::uint8_t> debugAo;
    std::vector<std::uint8_t> composedOverlay;
};

BackendPixels
runDisplayAndOverlaySuite(const std::string& runName, rhi::BindingBackendPreference pref) {
    auto harness = P4bHarness::open(runName, pref);
    rhi::Device& dev = *harness.device;

    if (pref == rhi::BindingBackendPreference::Auto && dev.caps().descriptorHeap.has_value()) {
        CHECK(dev.binding().backend() == rhi::BindingBackend::DescriptorHeap14);
    } else if (pref == rhi::BindingBackendPreference::DescriptorSet13) {
        CHECK(dev.binding().backend() == rhi::BindingBackend::DescriptorSet13);
    }

    // Prepare both autonomous passes through narrow PassPrepareContext (zero Vk* in render).
    render::PassPrepareContext prep(dev);
    REQUIRE(prep.shaders().loadManifest(fs::path(AR_TEST_SHADER_DIR)).has_value());

    render::DisplayPass displayPass;
    render::OverlayPass overlayPass;
    REQUIRE(displayPass.prepare(prep, rhi::Format::Rgba8Srgb).has_value());
    REQUIRE(overlayPass.prepare(prep, rhi::Format::Rgba8Srgb).has_value());

    auto createImage = [&](rhi::Format fmt, rhi::ImageUsage usage) {
        rhi::ImageDesc d{};
        d.format = fmt;
        d.width = kWidth;
        d.height = kHeight;
        d.usage = usage;
        auto res = dev.images().create(d);
        REQUIRE(res.has_value());
        return *res;
    };
    auto createBuf = [&](std::uint64_t size, rhi::BufferUsage usage, rhi::MemoryDomain mem) {
        rhi::BufferDesc d{};
        d.size = size;
        d.usage = usage;
        d.memory = mem;
        auto res = dev.buffers().create(d);
        REQUIRE(res.has_value());
        return *res;
    };

    const rhi::ImageHandle hdrImg = createImage(
        rhi::Format::Rgba16Float,
        rhi::ImageUsage::TransferDst | rhi::ImageUsage::Sampled | rhi::ImageUsage::ColorAttachment);
    const rhi::ImageHandle albedoImg = createImage(
        rhi::Format::Rgba8Unorm,
        rhi::ImageUsage::TransferDst | rhi::ImageUsage::Sampled | rhi::ImageUsage::ColorAttachment);
    const rhi::ImageHandle depthImg = createImage(
        rhi::Format::D32Sfloat,
        rhi::ImageUsage::TransferDst | rhi::ImageUsage::Sampled |
            rhi::ImageUsage::DepthStencilAttachment);
    const rhi::ImageHandle shadowImg = createImage(
        rhi::Format::D32Sfloat,
        rhi::ImageUsage::TransferDst | rhi::ImageUsage::Sampled |
            rhi::ImageUsage::DepthStencilAttachment);
    const rhi::ImageHandle fontImg = createImage(
        rhi::Format::Rgba8Unorm, rhi::ImageUsage::TransferDst | rhi::ImageUsage::Sampled);
    const rhi::ImageHandle panelImg = createImage(
        rhi::Format::Rgba8Unorm, rhi::ImageUsage::TransferDst | rhi::ImageUsage::Sampled);
    const rhi::ImageHandle outSrgbImg = createImage(
        rhi::Format::Rgba8Srgb,
        rhi::ImageUsage::ColorAttachment | rhi::ImageUsage::TransferSrc | rhi::ImageUsage::Sampled);

    const std::size_t pixelCount = static_cast<std::size_t>(kWidth) * kHeight;
    const rhi::BufferHandle hdrStage =
        createBuf(pixelCount * 8u, rhi::BufferUsage::TransferSrc, rhi::MemoryDomain::CpuToGpu);
    const rhi::BufferHandle albedoStage =
        createBuf(pixelCount * 4u, rhi::BufferUsage::TransferSrc, rhi::MemoryDomain::CpuToGpu);
    const rhi::BufferHandle depthStage =
        createBuf(pixelCount * 4u, rhi::BufferUsage::TransferSrc, rhi::MemoryDomain::CpuToGpu);
    const rhi::BufferHandle shadowStage =
        createBuf(pixelCount * 4u, rhi::BufferUsage::TransferSrc, rhi::MemoryDomain::CpuToGpu);
    const rhi::BufferHandle fontStage =
        createBuf(pixelCount * 4u, rhi::BufferUsage::TransferSrc, rhi::MemoryDomain::CpuToGpu);
    const rhi::BufferHandle panelStage =
        createBuf(pixelCount * 4u, rhi::BufferUsage::TransferSrc, rhi::MemoryDomain::CpuToGpu);
    const rhi::BufferHandle readbackBuf =
        createBuf(pixelCount * 4u, rhi::BufferUsage::TransferDst, rhi::MemoryDomain::GpuToCpu);

    // Populate deterministic test patterns.
    {
        // HDR: row 0 = pure black (0,0,0), left half = mid-gray (0.18, 0.36, 0.72), right half =
        // bright (2.5, 1.0, 0.25)
        std::vector<std::uint16_t> hdrHalfs(pixelCount * 4u, 0u);
        std::vector<std::uint8_t> albedoBytes(pixelCount * 4u, 0u);
        std::vector<float> depthFloats(pixelCount, 0.0F);
        std::vector<float> shadowFloats(pixelCount, 1.0F);
        std::vector<std::uint8_t> fontBytes(pixelCount * 4u, 0u);
        std::vector<std::uint8_t> panelBytes(pixelCount * 4u, 0u);

        for (std::uint32_t y = 0u; y < kHeight; ++y) {
            for (std::uint32_t x = 0u; x < kWidth; ++x) {
                const std::size_t idx = static_cast<std::size_t>(y) * kWidth + x;
                float r = 0.0F, g = 0.0F, b = 0.0F;
                if (y > 0u) {
                    if (x < kWidth / 2u) {
                        r = 0.18F;
                        g = 0.36F;
                        b = 0.72F;
                    } else {
                        r = 2.5F;
                        g = 1.0F;
                        b = 0.25F;
                    }
                }
                hdrHalfs[idx * 4u + 0u] = floatToHalf(r);
                hdrHalfs[idx * 4u + 1u] = floatToHalf(g);
                hdrHalfs[idx * 4u + 2u] = floatToHalf(b);
                hdrHalfs[idx * 4u + 3u] = floatToHalf(1.0F);

                albedoBytes[idx * 4u + 0u] = 200u;
                albedoBytes[idx * 4u + 1u] = 80u;
                albedoBytes[idx * 4u + 2u] = 40u;
                albedoBytes[idx * 4u + 3u] = 96u;

                // Reverse-Z depth: row 0 is background (0.0), others foreground (0.5).
                depthFloats[idx] = (y == 0u) ? 0.0F : 0.5F;
                shadowFloats[idx] = (x < kWidth / 2u) ? 0.25F : 1.0F;

                // Font atlas: opaque white alpha=255
                fontBytes[idx * 4u + 0u] = 255u;
                fontBytes[idx * 4u + 1u] = 255u;
                fontBytes[idx * 4u + 2u] = 255u;
                fontBytes[idx * 4u + 3u] = 255u;

                // sRGB-encoded offscreen viewport panel texture (180, 120, 60, 255)
                panelBytes[idx * 4u + 0u] = 180u;
                panelBytes[idx * 4u + 1u] = 120u;
                panelBytes[idx * 4u + 2u] = 60u;
                panelBytes[idx * 4u + 3u] = 255u;
            }
        }
        REQUIRE(dev.buffers().write(hdrStage, 0u, std::as_bytes(std::span{hdrHalfs})).has_value());
        REQUIRE(dev.buffers()
                    .write(albedoStage, 0u, std::as_bytes(std::span{albedoBytes}))
                    .has_value());
        REQUIRE(
            dev.buffers().write(depthStage, 0u, std::as_bytes(std::span{depthFloats})).has_value());
        REQUIRE(dev.buffers()
                    .write(shadowStage, 0u, std::as_bytes(std::span{shadowFloats}))
                    .has_value());
        REQUIRE(
            dev.buffers().write(fontStage, 0u, std::as_bytes(std::span{fontBytes})).has_value());
        REQUIRE(
            dev.buffers().write(panelStage, 0u, std::as_bytes(std::span{panelBytes})).has_value());
    }

    // Overlay geometry: 2 quads -> quad 0 covers [0..4, 0..8] with 50% alpha red (font texture,
    // linear texel); quad 1 covers [4..8, 0..4] with opaque white (sRGB panel texture,
    // decodeTexelSrgb=true).
    const std::array<render::OverlayVertex, 8> overlayVerts{
        render::OverlayVertex{0.0F, 0.0F, 0.0F, 0.0F, 0x800000FFu},
        render::OverlayVertex{4.0F, 0.0F, 1.0F, 0.0F, 0x800000FFu},
        render::OverlayVertex{4.0F, 8.0F, 1.0F, 1.0F, 0x800000FFu},
        render::OverlayVertex{0.0F, 8.0F, 0.0F, 1.0F, 0x800000FFu},
        render::OverlayVertex{4.0F, 0.0F, 0.0F, 0.0F, 0xFFFFFFFFu},
        render::OverlayVertex{8.0F, 0.0F, 1.0F, 0.0F, 0xFFFFFFFFu},
        render::OverlayVertex{8.0F, 4.0F, 1.0F, 1.0F, 0xFFFFFFFFu},
        render::OverlayVertex{4.0F, 4.0F, 0.0F, 1.0F, 0xFFFFFFFFu},
    };
    const std::array<std::uint16_t, 12> overlayIndices{
        0u, 1u, 2u, 0u, 2u, 3u, 4u, 5u, 6u, 4u, 6u, 7u};
    const std::array<render::OverlayPassDrawCommand, 2> overlayCmds{
        render::OverlayPassDrawCommand{0u, 6u, 0, 0, 0, 4u, 8u, 0u},
        render::OverlayPassDrawCommand{6u, 6u, 0, 4, 0, 4u, 4u, 1u},
    };

    const rhi::BufferHandle overlayVb = createBuf(
        sizeof(overlayVerts), rhi::BufferUsage::VertexBuffer, rhi::MemoryDomain::CpuToGpu);
    const rhi::BufferHandle overlayIb = createBuf(
        sizeof(overlayIndices), rhi::BufferUsage::IndexBuffer, rhi::MemoryDomain::CpuToGpu);
    REQUIRE(dev.buffers().write(overlayVb, 0u, std::as_bytes(std::span{overlayVerts})).has_value());
    REQUIRE(
        dev.buffers().write(overlayIb, 0u, std::as_bytes(std::span{overlayIndices})).has_value());

    auto cmdRes = dev.createCommandContext(rhi::QueueType::Graphics);
    REQUIRE(cmdRes.has_value());
    rhi::CommandContext& cmd = **cmdRes;

    core::FrameLinearArena arena(256u * 1024u, core::MemoryTag::RenderWorld);
    render::RenderGraph graph;
    render::TransientBindingCache bindingCache;

    // Upload all 6 input textures via a TransferPass graph.
    {
        REQUIRE(dev.beginFrame().has_value());
        arena.reset();
        graph.reset(arena);
        auto upTex = [&](const char* name,
                         rhi::BufferHandle srcB,
                         rhi::ImageHandle dstI,
                         rhi::ImageAspect asp) {
            const auto rgB = graph.importBuffer(name, dev.buffers(), srcB);
            const auto rgI =
                graph.importTexture(name, dev.images(), dstI, rhi::ImageLayout::ShaderReadOnly);
            struct D {
                render::RgTransferBuffer s;
                render::RgTransferTexture d;
            };
            graph.addTransferPass<D>(
                name,
                [&](render::TransferPassBuilder& b, D& d) {
                    d.s = b.readBuffer(rgB);
                    d.d = b.writeTexture(rgI, render::RgSubresourceRange::all(asp)).token;
                },
                [asp](render::TransferContext& ctx, const D& d) {
                    const rhi::BufferImageCopyRegion reg{
                        0u, 0u, 0u, asp, 0u, 0u, 1u, {0, 0, 0}, {kWidth, kHeight, 1u}};
                    ctx.copyBufferToImage(d.s, d.d, std::span{&reg, 1u});
                });
        };
        upTex("UpHdr", hdrStage, hdrImg, rhi::ImageAspect::Color);
        upTex("UpAlbedo", albedoStage, albedoImg, rhi::ImageAspect::Color);
        upTex("UpDepth", depthStage, depthImg, rhi::ImageAspect::Depth);
        upTex("UpShadow", shadowStage, shadowImg, rhi::ImageAspect::Depth);
        upTex("UpFont", fontStage, fontImg, rhi::ImageAspect::Color);
        upTex("UpPanel", panelStage, panelImg, rhi::ImageAspect::Color);

        REQUIRE(graph.compile().has_value());
        const auto sp = graph.executeAndSubmit(dev, cmd, bindingCache);
        REQUIRE(sp.has_value());
        dev.endFrame(*sp);
        REQUIRE(dev.queues().wait(*sp).has_value());
    }

    auto captureOutput = [&](render::DebugViewMode mode,
                             float exposureEV,
                             bool withOverlay,
                             bool checkDeadPassCull,
                             bool emissiveReference = false) -> std::vector<std::uint8_t> {
        REQUIRE(dev.beginFrame().has_value());
        arena.reset();
        graph.reset(arena);

        const auto rgHdr = graph.importTexture("Hdr", dev.images(), hdrImg);
        const auto rgAlbedo = graph.importTexture("Albedo", dev.images(), albedoImg);
        // Reuse uploaded patterns as distinct semantic inputs: white normal, colored material,
        // with non-endpoint AO in albedo alpha.
        const auto rgNormal = graph.importTexture("Normal", dev.images(), fontImg);
        const auto rgMaterial = graph.importTexture("Material", dev.images(), panelImg);
        const auto rgDepth = graph.importTexture("Depth", dev.images(), depthImg);
        const auto rgShadow = graph.importTexture("Shadow", dev.images(), shadowImg);
        const auto rgOut = graph.importTexture(
            "OutSrgb", dev.images(), outSrgbImg, rhi::ImageLayout::ShaderReadOnly);
        const auto rgRb = graph.importBuffer(
            "Readback",
            dev.buffers(),
            readbackBuf,
            {},
            render::RgBufferSyncState{rhi::PipelineStage::Host, rhi::AccessFlags::HostRead});

        // Add synthetic upstream shadow & lighting passes that Load existing uploaded textures so
        // we verify dead-pass culling under DebugViewMode switches!
        struct Empty {};
        render::RgTexture shadowProduced{};
        const auto shadowPassId = graph.addRasterPass<Empty>(
            "UpstreamShadow",
            [&](render::RasterPassBuilder& b, Empty&) {
                shadowProduced = b.writeDepth(rgShadow, rhi::LoadOp::Load, rhi::StoreOp::Store);
            },
            [](render::RasterContext&, const Empty&) {});

        render::RgTexture hdrProduced{};
        const auto lightingPassId = graph.addRasterPass<Empty>(
            "UpstreamLighting",
            [&](render::RasterPassBuilder& b, Empty&) {
                static_cast<void>(b.readTexture(shadowProduced, rhi::ImageAspect::Depth));
                hdrProduced = b.writeColor(0u, rgHdr, rhi::LoadOp::Load, rhi::StoreOp::Store);
            },
            [](render::RasterContext&, const Empty&) {});

        render::ViewDesc view{};
        view.renderExtent = {kWidth, kHeight};
        view.output.format = rhi::Format::Rgba8Srgb;
        view.output.extent = {kWidth, kHeight};
        view.output.isSrgbFormat = true;
        view.config.debugView = mode;
        view.config.exposureEV = exposureEV;

        render::DisplayPassInputs dInputs{};
        dInputs.hdr = emissiveReference ? rgAlbedo : hdrProduced;
        dInputs.baseColor = rgAlbedo;
        dInputs.normal = rgNormal;
        dInputs.material = rgMaterial;
        dInputs.emissiveAo = rgAlbedo;
        dInputs.depth = rgDepth;
        dInputs.shadowDepth = shadowProduced;

        auto displayRes = displayPass.addToGraph(graph, view, dInputs, rgOut);
        REQUIRE(displayRes.has_value());
        render::RgTexture finalColor = *displayRes;

        if (withOverlay) {
            const auto rgFont = graph.importTexture("OverlayFont", dev.images(), fontImg);
            const auto rgPanel = graph.importTexture("OverlayPanel", dev.images(), panelImg);
            const auto rgVb = graph.importBuffer("OverlayVB", dev.buffers(), overlayVb);
            const auto rgIb = graph.importBuffer("OverlayIB", dev.buffers(), overlayIb);

            const std::array<render::OverlayTextureBinding, 2> texBindings{
                render::OverlayTextureBinding{rgFont, false},
                render::OverlayTextureBinding{rgPanel, true},
            };
            render::OverlayPassInputs oInputs{};
            oInputs.vertexBuffer = rgVb;
            oInputs.indexBuffer = rgIb;
            oInputs.textures = texBindings;
            oInputs.drawData.displayWidth = static_cast<float>(kWidth);
            oInputs.drawData.displayHeight = static_cast<float>(kHeight);
            oInputs.drawData.vertices = overlayVerts;
            oInputs.drawData.indices = overlayIndices;
            // Copy into a caller-owned vector and mutate it immediately after addToGraph() to
            // prove OverlayPass froze commands into the RenderGraph frame arena.
            std::vector<render::OverlayPassDrawCommand> mutableCmds(
                overlayCmds.begin(), overlayCmds.end());
            oInputs.drawData.commands = mutableCmds;

            auto overlayRes = overlayPass.addToGraph(graph, oInputs, finalColor, false, true);
            REQUIRE(overlayRes.has_value());
            mutableCmds.clear();
            finalColor = *overlayRes;
        }

        struct RbData {
            render::RgTransferTexture src;
            render::RgTransferBuffer dst;
        };
        graph.addTransferPass<RbData>(
            "ReadbackOut",
            [&](render::TransferPassBuilder& b, RbData& d) {
                d.src = b.readTexture(finalColor);
                d.dst = b.writeBuffer(rgRb).token;
            },
            [](render::TransferContext& ctx, const RbData& d) {
                const rhi::BufferImageCopyRegion reg{
                    0u,
                    0u,
                    0u,
                    rhi::ImageAspect::Color,
                    0u,
                    0u,
                    1u,
                    {0, 0, 0},
                    {kWidth, kHeight, 1u}};
                ctx.copyImageToBuffer(d.src, d.dst, std::span{&reg, 1u});
            });

        const auto compiled = graph.compile();
        REQUIRE(compiled.has_value());

        if (checkDeadPassCull) {
            if (mode == render::DebugViewMode::Final) {
                CHECK_FALSE(graph.isPassCulled(shadowPassId));
                CHECK_FALSE(graph.isPassCulled(lightingPassId));
            } else if (mode != render::DebugViewMode::ShadowDepth) {
                CHECK(graph.isPassCulled(shadowPassId));
                CHECK(graph.isPassCulled(lightingPassId));
            } else if (mode == render::DebugViewMode::ShadowDepth) {
                CHECK_FALSE(graph.isPassCulled(shadowPassId));
                CHECK(graph.isPassCulled(lightingPassId));
            }
        }

        const auto sp = graph.executeAndSubmit(dev, cmd, bindingCache);
        REQUIRE(sp.has_value());
        dev.endFrame(*sp);
        REQUIRE(dev.queues().wait(*sp).has_value());

        REQUIRE(dev.buffers().invalidate(readbackBuf).has_value());
        std::vector<std::uint8_t> pixels(pixelCount * 4u, 0u);
        REQUIRE(dev.buffers()
                    .read(readbackBuf, 0u, std::as_writable_bytes(std::span{pixels}))
                    .has_value());
        return pixels;
    };

    BackendPixels result{};
    result.finalEv0 = captureOutput(render::DebugViewMode::Final, 0.0F, false, true);
    result.finalEvPlus15 = captureOutput(render::DebugViewMode::Final, 1.5F, false, false);
    result.debugAlbedo = captureOutput(render::DebugViewMode::BaseColor, 0.0F, false, true);
    result.debugShadow = captureOutput(render::DebugViewMode::ShadowDepth, 0.0F, false, true);
    result.debugNormal = captureOutput(render::DebugViewMode::ViewNormal, 0.0F, false, true);
    result.debugMaterial =
        captureOutput(render::DebugViewMode::MetallicRoughness, 0.0F, false, true);
    result.debugDepth = captureOutput(render::DebugViewMode::MainDepth, 0.0F, false, true);
    result.debugEmissive = captureOutput(render::DebugViewMode::Emissive, 0.0F, false, true);
    result.debugAo = captureOutput(render::DebugViewMode::AmbientOcclusion, 0.0F, false, true);
    result.composedOverlay = captureOutput(render::DebugViewMode::Final, 0.0F, true, false);

    auto pxAt = [](const std::vector<std::uint8_t>& buf, std::uint32_t x, std::uint32_t y) {
        const std::size_t off = (static_cast<std::size_t>(y) * kWidth + x) * 4u;
        return std::array<std::uint8_t, 4>{buf[off], buf[off + 1u], buf[off + 2u], buf[off + 3u]};
    };

    // 1. Final HDR: row 0 stays black; EV +1.5 strictly brightens mid-gray pixels.
    CHECK(pxAt(result.finalEv0, 2u, 0u) == std::array<std::uint8_t, 4>{0u, 0u, 0u, 255u});
    const auto midEv0 = pxAt(result.finalEv0, 2u, 4u);
    const auto midEv15 = pxAt(result.finalEvPlus15, 2u, 4u);
    CHECK(midEv0[2] > midEv0[1]);
    CHECK(midEv0[1] > midEv0[0]);
    CHECK(midEv15[0] > midEv0[0]);
    CHECK(midEv15[1] > midEv0[1]);

    // 2. DebugView BaseColor: row 0 (depth==0) is black; row 4 encodes linear albedo (200/255,
    // 80/255, 40/255) to sRGB.
    CHECK(pxAt(result.debugAlbedo, 2u, 0u) == std::array<std::uint8_t, 4>{0u, 0u, 0u, 255u});
    const auto albPx = pxAt(result.debugAlbedo, 2u, 4u);
    CHECK(albPx[0] > 220u);
    CHECK(albPx[1] > 140u);
    CHECK(albPx[2] > 100u);

    // 3. DebugView ShadowDepth: left half (sd=0.25 -> vis=0.75) much brighter than right half
    // (sd=1.0 -> vis=0.04).
    CHECK(pxAt(result.debugShadow, 1u, 4u)[0] > 200u);
    CHECK(pxAt(result.debugShadow, 6u, 4u)[0] < 70u);

    // Independent CPU references for linear debug values displayed on an sRGB target.
    const auto srgbByte = [](float linear) {
        const float encoded = linear <= 0.0031308F
                                  ? 12.92F * linear
                                  : 1.055F * std::pow(linear, 1.0F / 2.4F) - 0.055F;
        return static_cast<int>(std::lround(encoded * 255.0F));
    };
    const auto checkRgb = [&](const std::vector<std::uint8_t>& pixels,
                              std::array<float, 3> expected) {
        const auto actual = pxAt(pixels, 2u, 4u);
        for (std::size_t channel = 0u; channel < expected.size(); ++channel) {
            CHECK(std::abs(static_cast<int>(actual[channel]) - srgbByte(expected[channel])) <= 2);
        }
        CHECK(actual[3] == 255u);
        CHECK(pxAt(pixels, 2u, 0u) == std::array<std::uint8_t, 4>{0u, 0u, 0u, 255u});
    };
    const float normalComponent = 0.5F + 0.5F / std::sqrt(3.0F);
    checkRgb(result.debugNormal, {normalComponent, normalComponent, normalComponent});
    checkRgb(result.debugMaterial, {180.0F / 255.0F, 120.0F / 255.0F, 0.0F});
    const float nearPlane = 0.1F;
    const float farPlane = 100.0F;
    const float linearDepth = nearPlane * farPlane / (nearPlane + 0.5F * (farPlane - nearPlane));
    const float depthVisual =
        1.0F - std::pow((linearDepth - nearPlane) / (farPlane - nearPlane), 0.35F);
    checkRgb(result.debugDepth, {depthVisual, depthVisual, depthVisual});
    checkRgb(result.debugAo, {96.0F / 255.0F, 96.0F / 255.0F, 96.0F / 255.0F});
    // Emissive applies the same display transform as Final to the independent albedo fixture.
    const auto emissiveReference =
        captureOutput(render::DebugViewMode::Final, 0.0F, false, false, true);
    CHECK(pxAt(result.debugEmissive, 2u, 4u) == pxAt(emissiveReference, 2u, 4u));
    CHECK(pxAt(result.debugEmissive, 2u, 0u) == std::array<std::uint8_t, 4>{0u, 0u, 0u, 255u});

    // 4. Composed Overlay on sRGB target:
    //    - Bottom-right (6,6) untouched by overlay -> identical to finalEv0!
    //    - Top-right (6,2) covered by opaque sRGB panel (180,120,60) with decodeTexelSrgb=true ->
    //    no double-gamma!
    //    - Bottom-left (2,6) blended with 50% red over scene -> red channel boosted over finalEv0!
    CHECK(pxAt(result.composedOverlay, 6u, 6u) == pxAt(result.finalEv0, 6u, 6u));
    const auto panelPx = pxAt(result.composedOverlay, 6u, 2u);
    CHECK(std::abs(static_cast<int>(panelPx[0]) - 180) <= 2);
    CHECK(std::abs(static_cast<int>(panelPx[1]) - 120) <= 2);
    CHECK(std::abs(static_cast<int>(panelPx[2]) - 60) <= 2);
    const auto blendedPx = pxAt(result.composedOverlay, 2u, 6u);
    CHECK(blendedPx[0] > pxAt(result.finalEv0, 2u, 6u)[0] + 50u);

    REQUIRE(dev.waitIdle().has_value());
    displayPass.release(dev.binding());
    overlayPass.release(dev.binding());
    bindingCache.clear(dev.binding());
    for (const auto img : {hdrImg, albedoImg, depthImg, shadowImg, fontImg, panelImg, outSrgbImg}) {
        REQUIRE(dev.images().destroy(img).has_value());
    }
    for (const auto buf :
         {hdrStage,
          albedoStage,
          depthStage,
          shadowStage,
          fontStage,
          panelStage,
          readbackBuf,
          overlayVb,
          overlayIb}) {
        REQUIRE(dev.buffers().destroy(buf).has_value());
    }
    harness.closeAndCheckClean();
    return result;
}

} // namespace

TEST_CASE(
    "Autonomous DisplayPass and OverlayPass produce byte-identical outputs across Heap 1.4 and "
    "Set 1.3 with dead-pass culling",
    "[render-display-and-overlay-set-heap-parity]") {
    const BackendPixels heapPx =
        runDisplayAndOverlaySuite("p4b-auto-heap", rhi::BindingBackendPreference::Auto);
    const BackendPixels setPx =
        runDisplayAndOverlaySuite("p4b-set13", rhi::BindingBackendPreference::DescriptorSet13);

    CHECK(heapPx.finalEv0 == setPx.finalEv0);
    CHECK(heapPx.finalEvPlus15 == setPx.finalEvPlus15);
    CHECK(heapPx.debugAlbedo == setPx.debugAlbedo);
    CHECK(heapPx.debugShadow == setPx.debugShadow);
    CHECK(heapPx.debugNormal == setPx.debugNormal);
    CHECK(heapPx.debugMaterial == setPx.debugMaterial);
    CHECK(heapPx.debugDepth == setPx.debugDepth);
    CHECK(heapPx.debugEmissive == setPx.debugEmissive);
    CHECK(heapPx.debugAo == setPx.debugAo);
    CHECK(heapPx.composedOverlay == setPx.composedOverlay);
}

TEST_CASE(
    "FxaaPass isolates per-invocation PassData across multiple calls in one RenderGraph and "
    "propagates registration failures cleanly",
    "[render-display-and-overlay-set-heap-parity]") {
    auto harness = P4bHarness::open("p01-p02-fxaa-multi-call", rhi::BindingBackendPreference::Auto);
    rhi::Device& dev = *harness.device;

    render::PassPrepareContext prep(dev);
    REQUIRE(prep.shaders().loadManifest(fs::path(AR_TEST_SHADER_DIR)).has_value());

    render::SharedSamplers sharedSamplers;
    REQUIRE(sharedSamplers.prepare(prep).has_value());
    render::PassPrepareContext sharedPrep = prep.withSharedSamplers(sharedSamplers.slots());

    // P0.2: Unprepared FxaaPass rejects addToGraph and leaves FrameBlackboard untouched.
    render::FxaaPass fxaa;
    {
        core::FrameLinearArena arena(64u * 1024u);
        render::RenderGraph graph;
        graph.reset(arena);
        render::RgTextureDesc desc{};
        desc.format = rhi::Format::Rgba8Unorm;
        desc.width = kWidth;
        desc.height = kHeight;
        const render::RgTexture src = graph.createTexture("UnpreparedSrc", desc);
        const render::RgTexture dst = graph.createTexture("UnpreparedDst", desc);

        render::FrameBlackboard bb{};
        bb.samplers = sharedSamplers.slots();
        bb.post.ldrTonemapped = src;
        const auto res = fxaa.addToGraph(graph, bb.post.ldrTonemapped, dst, {}, bb.samplers);
        REQUIRE_FALSE(res.has_value());
        CHECK(res.error().category == core::ErrorCategory::InvalidState);
        CHECK(bb.post.ldrTonemapped == src);
    }

    REQUIRE(fxaa.prepare(sharedPrep, rhi::Format::Rgba8Unorm).has_value());

    // P0.2: Registration before reset(), invalid source handle, and recovery after reset().
    {
        render::RenderGraph unresetGraph;
        const auto preResetRes = fxaa.addToGraph(
            unresetGraph, render::RgTexture{}, render::RgTexture{}, {}, sharedSamplers.slots());
        REQUIRE_FALSE(preResetRes.has_value());
        CHECK(preResetRes.error().category == core::ErrorCategory::InvalidState);
        CHECK(unresetGraph.hasSetupError());

        core::FrameLinearArena arena(64u * 1024u);
        unresetGraph.reset(arena);
        CHECK_FALSE(unresetGraph.hasSetupError());

        render::RgTextureDesc desc{};
        desc.format = rhi::Format::Rgba8Unorm;
        desc.width = kWidth;
        desc.height = kHeight;
        const render::RgTexture validDst = unresetGraph.createTexture("ValidDst", desc);
        render::FrameBlackboard bb{};
        bb.samplers = sharedSamplers.slots();
        bb.post.ldrTonemapped = render::RgTexture{}; // invalid source
        const auto badSrcRes =
            fxaa.addToGraph(unresetGraph, bb.post.ldrTonemapped, validDst, {}, bb.samplers);
        REQUIRE_FALSE(badSrcRes.has_value());
        CHECK(badSrcRes.error().category == core::ErrorCategory::InvalidArguments);
        CHECK(unresetGraph.hasSetupError());
        CHECK_FALSE(bb.post.ldrTonemapped.valid());

        // Recovery after reset() builds cleanly.
        arena.reset();
        unresetGraph.reset(arena);
        const render::RgTexture goodSrc = unresetGraph.createTexture("GoodSrc", desc);
        const render::RgTexture goodDst = unresetGraph.createTexture("GoodDst", desc);
        struct Empty {};
        render::RgTexture initializedSrc{};
        static_cast<void>(unresetGraph.addRasterPass<Empty>(
            "InitSrc",
            [&](render::RasterPassBuilder& b, Empty&) {
                initializedSrc = b.writeColor(0u, goodSrc, rhi::LoadOp::Clear, rhi::StoreOp::Store);
            },
            [](render::RasterContext&, const Empty&) {}));
        bb.post.ldrTonemapped = initializedSrc;
        const auto okRes =
            fxaa.addToGraph(unresetGraph, bb.post.ldrTonemapped, goodDst, {}, bb.samplers);
        REQUIRE(okRes.has_value());
        CHECK(bb.post.ldrTonemapped == initializedSrc);
        CHECK(okRes->valid());
        CHECK(unresetGraph.compile().has_value());
    }

    // P0.1: Same FxaaPass instance registered twice in one RenderGraph with distinct high-contrast
    // inputs and independent outputs, plus reversed order and an unconsumed dead invocation.
    const std::size_t pixelCount = std::size_t{kWidth} * kHeight;
    const std::size_t byteSize = pixelCount * 4u;

    auto createImage = [&](rhi::ImageUsage usage) {
        rhi::ImageDesc d{};
        d.format = rhi::Format::Rgba8Unorm;
        d.width = kWidth;
        d.height = kHeight;
        d.usage = usage;
        auto res = dev.images().create(d);
        REQUIRE(res.has_value());
        return *res;
    };
    auto createBuf = [&](rhi::BufferUsage usage, rhi::MemoryDomain mem) {
        rhi::BufferDesc d{};
        d.size = byteSize;
        d.usage = usage;
        d.memory = mem;
        auto res = dev.buffers().create(d);
        REQUIRE(res.has_value());
        return *res;
    };

    const rhi::ImageHandle srcAImg =
        createImage(rhi::ImageUsage::TransferDst | rhi::ImageUsage::Sampled);
    const rhi::ImageHandle srcBImg =
        createImage(rhi::ImageUsage::TransferDst | rhi::ImageUsage::Sampled);
    const rhi::ImageHandle outAImg =
        createImage(rhi::ImageUsage::ColorAttachment | rhi::ImageUsage::TransferSrc);
    const rhi::ImageHandle outBImg =
        createImage(rhi::ImageUsage::ColorAttachment | rhi::ImageUsage::TransferSrc);
    const rhi::ImageHandle deadImg =
        createImage(rhi::ImageUsage::ColorAttachment | rhi::ImageUsage::TransferSrc);

    const rhi::BufferHandle stageA =
        createBuf(rhi::BufferUsage::TransferSrc, rhi::MemoryDomain::CpuToGpu);
    const rhi::BufferHandle stageB =
        createBuf(rhi::BufferUsage::TransferSrc, rhi::MemoryDomain::CpuToGpu);
    const rhi::BufferHandle rbA =
        createBuf(rhi::BufferUsage::TransferDst, rhi::MemoryDomain::GpuToCpu);
    const rhi::BufferHandle rbB =
        createBuf(rhi::BufferUsage::TransferDst, rhi::MemoryDomain::GpuToCpu);

    std::vector<std::uint8_t> dataA(byteSize, 0u);
    std::vector<std::uint8_t> dataB(byteSize, 0u);
    for (std::uint32_t y = 0u; y < kHeight; ++y) {
        for (std::uint32_t x = 0u; x < kWidth; ++x) {
            const std::size_t idx = (std::size_t{y} * kWidth + x) * 4u;
            // Pattern A: sharp diagonal red/white contrast edge.
            const bool aHigh = (x > y);
            dataA[idx + 0u] = aHigh ? 250u : 20u;
            dataA[idx + 1u] = aHigh ? 240u : 10u;
            dataA[idx + 2u] = aHigh ? 240u : 40u;
            dataA[idx + 3u] = 255u;

            // Pattern B: sharp horizontal blue/yellow contrast bands.
            const bool bHigh = (y < kHeight / 2u) ^ ((x % 2u) == 0u);
            dataB[idx + 0u] = bHigh ? 15u : 245u;
            dataB[idx + 1u] = bHigh ? 60u : 220u;
            dataB[idx + 2u] = bHigh ? 250u : 15u;
            dataB[idx + 3u] = 255u;
        }
    }
    REQUIRE(dev.buffers().write(stageA, 0u, std::as_bytes(std::span{dataA})).has_value());
    REQUIRE(dev.buffers().write(stageB, 0u, std::as_bytes(std::span{dataB})).has_value());

    auto cmdRes = dev.createCommandContext(rhi::QueueType::Graphics);
    REQUIRE(cmdRes.has_value());
    rhi::CommandContext& cmd = **cmdRes;

    core::FrameLinearArena arena(256u * 1024u);
    render::TransientBindingCache bindingCache;

    // Upload both input patterns once.
    {
        auto slot = dev.beginFrame();
        REQUIRE(slot.has_value());
        render::RenderGraph graph;
        graph.reset(arena);
        const auto rgStageA = graph.importBuffer("StageA", dev.buffers(), stageA);
        const auto rgStageB = graph.importBuffer("StageB", dev.buffers(), stageB);
        const auto rgSrcA =
            graph.importTexture("SrcA", dev.images(), srcAImg, rhi::ImageLayout::ShaderReadOnly);
        const auto rgSrcB =
            graph.importTexture("SrcB", dev.images(), srcBImg, rhi::ImageLayout::ShaderReadOnly);
        struct UploadData {
            render::RgTransferBuffer sA, sB;
            render::RgTransferTexture dA, dB;
        };
        graph.addTransferPass<UploadData>(
            "UploadFxaaInputs",
            [&](render::TransferPassBuilder& b, UploadData& d) {
                d.sA = b.readBuffer(rgStageA);
                d.sB = b.readBuffer(rgStageB);
                d.dA = b.writeTexture(rgSrcA).token;
                d.dB = b.writeTexture(rgSrcB).token;
            },
            [](render::TransferContext& ctx, const UploadData& d) {
                const rhi::BufferImageCopyRegion reg{
                    0u,
                    0u,
                    0u,
                    rhi::ImageAspect::Color,
                    0u,
                    0u,
                    1u,
                    {0, 0, 0},
                    {kWidth, kHeight, 1u}};
                ctx.copyBufferToImage(d.sA, d.dA, std::span{&reg, 1u});
                ctx.copyBufferToImage(d.sB, d.dB, std::span{&reg, 1u});
            });
        REQUIRE(graph.compile().has_value());
        const auto sp = graph.executeAndSubmit(dev, cmd, bindingCache);
        REQUIRE(sp.has_value());
        dev.endFrame(*sp);
        REQUIRE(dev.queues().wait(*sp).has_value());
    }

    auto readbackBuffer = [&](rhi::BufferHandle buf) {
        REQUIRE(dev.buffers().invalidate(buf).has_value());
        std::vector<std::uint8_t> pixels(byteSize, 0u);
        REQUIRE(dev.buffers().read(buf, 0u, std::as_writable_bytes(std::span{pixels})).has_value());
        return pixels;
    };

    auto addReadbackPass = [&](render::RenderGraph& graph,
                               const char* passName,
                               render::RgTexture tex,
                               render::RgBuffer dstBuf) {
        struct RbData {
            render::RgTransferTexture src;
            render::RgTransferBuffer dst;
        };
        graph.addTransferPass<RbData>(
            passName,
            [&](render::TransferPassBuilder& b, RbData& d) {
                d.src = b.readTexture(tex);
                d.dst = b.writeBuffer(dstBuf).token;
            },
            [](render::TransferContext& ctx, const RbData& d) {
                const rhi::BufferImageCopyRegion reg{
                    0u,
                    0u,
                    0u,
                    rhi::ImageAspect::Color,
                    0u,
                    0u,
                    1u,
                    {0, 0, 0},
                    {kWidth, kHeight, 1u}};
                ctx.copyImageToBuffer(d.src, d.dst, std::span{&reg, 1u});
            });
    };

    auto runSingle = [&](rhi::ImageHandle srcImg, rhi::ImageHandle dstImg, rhi::BufferHandle rb) {
        arena.reset();
        auto slot = dev.beginFrame();
        REQUIRE(slot.has_value());
        render::RenderGraph graph;
        graph.reset(arena);
        const auto rgSrc = graph.importTexture("SingleSrc", dev.images(), srcImg);
        const auto rgDst = graph.importTexture("SingleDst", dev.images(), dstImg);
        const auto rgRb = graph.importBuffer(
            "SingleRb",
            dev.buffers(),
            rb,
            {},
            render::RgBufferSyncState{rhi::PipelineStage::Host, rhi::AccessFlags::HostRead});
        const auto out = fxaa.addToGraph(graph, rgSrc, rgDst, {}, sharedSamplers.slots());
        REQUIRE(out.has_value());
        addReadbackPass(graph, "SingleReadback", *out, rgRb);
        REQUIRE(graph.compile().has_value());
        const auto sp = graph.executeAndSubmit(dev, cmd, bindingCache);
        REQUIRE(sp.has_value());
        dev.endFrame(*sp);
        REQUIRE(dev.queues().wait(*sp).has_value());
        return readbackBuffer(rb);
    };

    const std::vector<std::uint8_t> refA = runSingle(srcAImg, outAImg, rbA);
    const std::vector<std::uint8_t> refB = runSingle(srcBImg, outBImg, rbB);
    REQUIRE(refA != refB);

    auto runDual = [&](bool reverseOrder, bool withDeadCall) {
        arena.reset();
        auto slot = dev.beginFrame();
        REQUIRE(slot.has_value());
        render::RenderGraph graph;
        graph.reset(arena);
        const auto rgSrcA = graph.importTexture("DualSrcA", dev.images(), srcAImg);
        const auto rgSrcB = graph.importTexture("DualSrcB", dev.images(), srcBImg);
        const auto rgOutA = graph.importTexture("DualOutA", dev.images(), outAImg);
        const auto rgOutB = graph.importTexture("DualOutB", dev.images(), outBImg);
        const auto rgRbA = graph.importBuffer(
            "DualRbA",
            dev.buffers(),
            rbA,
            {},
            render::RgBufferSyncState{rhi::PipelineStage::Host, rhi::AccessFlags::HostRead});
        const auto rgRbB = graph.importBuffer(
            "DualRbB",
            dev.buffers(),
            rbB,
            {},
            render::RgBufferSyncState{rhi::PipelineStage::Host, rhi::AccessFlags::HostRead});

        render::RgTexture resA{};
        render::RgTexture resB{};
        if (!reverseOrder) {
            auto a = fxaa.addToGraph(graph, rgSrcA, rgOutA, {}, sharedSamplers.slots());
            REQUIRE(a.has_value());
            resA = *a;
            auto b = fxaa.addToGraph(graph, rgSrcB, rgOutB, {}, sharedSamplers.slots());
            REQUIRE(b.has_value());
            resB = *b;
        } else {
            auto b = fxaa.addToGraph(graph, rgSrcB, rgOutB, {}, sharedSamplers.slots());
            REQUIRE(b.has_value());
            resB = *b;
            auto a = fxaa.addToGraph(graph, rgSrcA, rgOutA, {}, sharedSamplers.slots());
            REQUIRE(a.has_value());
            resA = *a;
        }

        if (withDeadCall) {
            render::RgTextureDesc deadDesc{};
            deadDesc.format = rhi::Format::Rgba8Unorm;
            deadDesc.width = kWidth;
            deadDesc.height = kHeight;
            const auto rgDead = graph.createTexture("DualDeadOut", deadDesc);
            auto dead = fxaa.addToGraph(graph, rgSrcA, rgDead, {}, sharedSamplers.slots());
            REQUIRE(dead.has_value());
        }

        addReadbackPass(graph, "DualReadbackA", resA, rgRbA);
        addReadbackPass(graph, "DualReadbackB", resB, rgRbB);

        const auto stats = graph.compile();
        REQUIRE(stats.has_value());
        if (withDeadCall) {
            CHECK(stats->culledPasses >= 1u);
        }
        const auto sp = graph.executeAndSubmit(dev, cmd, bindingCache);
        REQUIRE(sp.has_value());
        dev.endFrame(*sp);
        REQUIRE(dev.queues().wait(*sp).has_value());
        return std::pair{readbackBuffer(rbA), readbackBuffer(rbB)};
    };

    const auto [dualA, dualB] = runDual(false, true);
    CHECK(dualA == refA);
    CHECK(dualB == refB);

    const auto [swapA, swapB] = runDual(true, false);
    CHECK(swapA == refA);
    CHECK(swapB == refB);

    REQUIRE(dev.waitIdle().has_value());
    fxaa.release(dev.binding());
    sharedSamplers.release(dev.binding());
    bindingCache.clear(dev.binding());
    for (const auto img : {srcAImg, srcBImg, outAImg, outBImg, deadImg}) {
        REQUIRE(dev.images().destroy(img).has_value());
    }
    for (const auto buf : {stageA, stageB, rbA, rbB}) {
        REQUIRE(dev.buffers().destroy(buf).has_value());
    }
    harness.closeAndCheckClean();
}

TEST_CASE(
    "FxaaPass sampler ownership transitions cleanly across explicit, shared, release, and "
    "standalone modes and ComputeContext rejects zero workgroup dimensions",
    "[render-display-and-overlay-set-heap-parity]") {
    auto harness =
        P4bHarness::open("p03-p11-sampler-and-dispatch", rhi::BindingBackendPreference::Auto);
    rhi::Device& dev = *harness.device;

    render::PassPrepareContext prep(dev);
    REQUIRE(prep.shaders().loadManifest(fs::path(AR_TEST_SHADER_DIR)).has_value());

    render::SharedSamplers sharedSamplers;
    REQUIRE(sharedSamplers.prepare(prep).has_value());
    render::PassPrepareContext sharedPrep = prep.withSharedSamplers(sharedSamplers.slots());

    // Register an explicit standalone sampler A to test explicit -> shared -> release ->
    // standalone.
    auto explicitReg =
        dev.binding().registerSampler(dev.samplers().preset(rhi::SamplerPreset::LinearClamp));
    REQUIRE(explicitReg.has_value());
    const std::uint32_t slotA = explicitReg->shaderIndex;
    const std::uint32_t slotB = sharedSamplers.slots().linearClamp;
    REQUIRE(slotA != 0u);
    REQUIRE(slotB != 0u);
    REQUIRE(slotA != slotB);

    render::FxaaPass fxaa;
    // 1. Explicit slot A.
    REQUIRE(fxaa.prepare(prep, rhi::Format::Rgba8Unorm, slotA).has_value());
    CHECK(fxaa.linearSamplerSlot() == slotA);

    // 2. Switch to context-shared slot B: stale explicit override A must be cleared.
    REQUIRE(fxaa.prepare(sharedPrep, rhi::Format::Rgba8Unorm).has_value());
    CHECK(fxaa.linearSamplerSlot() == slotB);

    // 3. Invalid prepare attempt (slot 0 or Undefined format) must preserve valid state B.
    CHECK_FALSE(fxaa.prepare(sharedPrep, rhi::Format::Rgba8Unorm, 0u).has_value());
    CHECK_FALSE(fxaa.prepare(sharedPrep, rhi::Format::Undefined).has_value());
    CHECK(fxaa.isPrepared());
    CHECK(fxaa.linearSamplerSlot() == slotB);

    // 4. Release clears cached slots cleanly (and does not unregister borrowed A or B).
    fxaa.release(dev.binding());
    CHECK_FALSE(fxaa.isPrepared());
    CHECK(fxaa.linearSamplerSlot() == 0u);
    CHECK(dev.binding().resolve(explicitReg->handle).has_value());

    // 5. Standalone mode C registers its own sampler, then switching back to shared B retires C.
    REQUIRE(fxaa.prepare(prep, rhi::Format::Rgba8Unorm).has_value());
    const std::uint32_t slotC = fxaa.linearSamplerSlot();
    CHECK(slotC != 0u);
    CHECK(slotC != slotA);
    CHECK(slotC != slotB);

    REQUIRE(fxaa.prepare(sharedPrep, rhi::Format::Rgba8Unorm).has_value());
    CHECK(fxaa.linearSamplerSlot() == slotB);

    // Double release is a safe no-op.
    fxaa.release(dev.binding());
    fxaa.release(dev.binding());

    // P1.1: ComputeContext::dispatchThreads reports an error on zero workgroup size instead of
    // dividing by zero.
    {
        auto cmdRes = dev.createCommandContext(rhi::QueueType::Graphics);
        REQUIRE(cmdRes.has_value());
        core::FrameLinearArena arena(64u * 1024u);
        render::TransientBindingCache cache;
        auto slot = dev.beginFrame();
        REQUIRE(slot.has_value());
        render::RenderGraph graph;
        graph.reset(arena);
        struct Empty {};
        graph.addComputePass<Empty>(
            "InvalidZeroGroupDispatch",
            [](render::ComputePassBuilder& b, Empty&) { b.markSideEffect(); },
            [](render::ComputeContext& ctx, const Empty&) {
                ctx.dispatchThreads(17u, 9u, 1u, 0u, 8u, 1u);
            });
        REQUIRE(graph.compile().has_value());
        const auto execRes = graph.executeAndSubmit(dev, **cmdRes, cache);
        REQUIRE_FALSE(execRes.has_value());
        CHECK(execRes.error().category == core::ErrorCategory::InvalidArguments);
        dev.endFrame(rhi::SyncPoint{});
        cache.clear(dev.binding());
    }

    dev.binding().unregister(explicitReg->handle);
    sharedSamplers.release(dev.binding());
    harness.closeAndCheckClean();
}

namespace {

float halfToFloat(std::uint16_t h) noexcept {
    const std::uint32_t sign = static_cast<std::uint32_t>(h & 0x8000u) << 16u;
    const std::uint32_t exp = (h >> 10u) & 0x1Fu;
    const std::uint32_t mant = h & 0x03FFu;
    std::uint32_t bits = 0u;
    if (exp == 0u) {
        bits = sign;
    } else if (exp == 31u) {
        bits = sign | 0x7F800000u | (mant << 13u);
    } else {
        bits = sign | ((exp + 112u) << 23u) | (mant << 13u);
    }
    float out = 0.0F;
    std::memcpy(&out, &bits, sizeof(out));
    return out;
}

struct ShaderLabRunResult {
    std::vector<std::uint16_t> thresh05;
    std::vector<std::uint16_t> thresh10;
    std::vector<std::uint16_t> disabled;
};

ShaderLabRunResult
runShaderLabSuite(const std::string& runName, rhi::BindingBackendPreference pref) {
    auto harness = P4bHarness::open(runName, pref);
    rhi::Device& dev = *harness.device;

    render::PassPrepareContext prep(dev);
    REQUIRE(prep.shaders().loadManifest(fs::path(AR_TEST_SHADER_DIR)).has_value());

    render::SharedSamplers sharedSamplers;
    REQUIRE(sharedSamplers.prepare(prep).has_value());
    render::PassPrepareContext sharedPrep = prep.withSharedSamplers(sharedSamplers.slots());

    render::ShaderLabPass labPass;
    REQUIRE(labPass.prepare(sharedPrep).has_value());

    const std::size_t pixelCount = std::size_t{kWidth} * kHeight;
    const std::size_t byteSize = pixelCount * 8u; // Rgba16Float = 8 bytes/pixel

    rhi::ImageDesc imgDesc{};
    imgDesc.format = rhi::Format::Rgba16Float;
    imgDesc.width = kWidth;
    imgDesc.height = kHeight;
    imgDesc.usage =
        rhi::ImageUsage::TransferDst | rhi::ImageUsage::Sampled | rhi::ImageUsage::TransferSrc;
    auto srcRes = dev.images().create(imgDesc);
    REQUIRE(srcRes.has_value());
    const rhi::ImageHandle hdrSrcImg = *srcRes;

    rhi::BufferDesc stageDesc{};
    stageDesc.size = byteSize;
    stageDesc.usage = rhi::BufferUsage::TransferSrc;
    stageDesc.memory = rhi::MemoryDomain::CpuToGpu;
    auto stageRes = dev.buffers().create(stageDesc);
    REQUIRE(stageRes.has_value());
    const rhi::BufferHandle stageBuf = *stageRes;

    rhi::BufferDesc rbDesc{};
    rbDesc.size = byteSize;
    rbDesc.usage = rhi::BufferUsage::TransferDst;
    rbDesc.memory = rhi::MemoryDomain::GpuToCpu;
    auto rbRes = dev.buffers().create(rbDesc);
    REQUIRE(rbRes.has_value());
    const rhi::BufferHandle rbBuf = *rbRes;

    // 3 deterministic neutral-gray blocks with exact linear luminance:
    //   x in [0..1] -> 0.25 (below 0.5 threshold)
    //   x in [2..4] -> 0.50 (equal to 0.5 threshold -> bright side by contract)
    //   x in [5..7] -> 1.50 (above both 0.5 and 1.0 thresholds)
    std::vector<std::uint16_t> hdrData(pixelCount * 4u, 0u);
    for (std::uint32_t y = 0u; y < kHeight; ++y) {
        for (std::uint32_t x = 0u; x < kWidth; ++x) {
            const float val = (x < 2u) ? 0.25F : ((x < 5u) ? 0.50F : 1.50F);
            const std::uint16_t h = floatToHalf(val);
            const std::size_t idx = (std::size_t{y} * kWidth + x) * 4u;
            hdrData[idx + 0u] = h;
            hdrData[idx + 1u] = h;
            hdrData[idx + 2u] = h;
            hdrData[idx + 3u] = floatToHalf(1.0F);
        }
    }
    REQUIRE(dev.buffers().write(stageBuf, 0u, std::as_bytes(std::span{hdrData})).has_value());

    auto cmdRes = dev.createCommandContext(rhi::QueueType::Graphics);
    REQUIRE(cmdRes.has_value());
    rhi::CommandContext& cmd = **cmdRes;
    core::FrameLinearArena arena(256u * 1024u);
    render::TransientBindingCache bindingCache;

    // Upload HDR source texture.
    {
        REQUIRE(dev.beginFrame().has_value());
        render::RenderGraph graph;
        graph.reset(arena);
        const auto rgStage = graph.importBuffer("LabStage", dev.buffers(), stageBuf);
        const auto rgSrc = graph.importTexture(
            "LabSrc", dev.images(), hdrSrcImg, rhi::ImageLayout::ShaderReadOnly);
        struct Up {
            render::RgTransferBuffer s;
            render::RgTransferTexture d;
        };
        graph.addTransferPass<Up>(
            "UploadLabHdr",
            [&](render::TransferPassBuilder& b, Up& u) {
                u.s = b.readBuffer(rgStage);
                u.d = b.writeTexture(rgSrc).token;
            },
            [](render::TransferContext& ctx, const Up& u) {
                const rhi::BufferImageCopyRegion reg{
                    0u,
                    0u,
                    0u,
                    rhi::ImageAspect::Color,
                    0u,
                    0u,
                    1u,
                    {0, 0, 0},
                    {kWidth, kHeight, 1u}};
                ctx.copyBufferToImage(u.s, u.d, std::span{&reg, 1u});
            });
        REQUIRE(graph.compile().has_value());
        const auto sp = graph.executeAndSubmit(dev, cmd, bindingCache);
        REQUIRE(sp.has_value());
        dev.endFrame(*sp);
        REQUIRE(dev.queues().wait(*sp).has_value());
    }

    auto runWithParams = [&](const render::ShaderLabParams& params) {
        arena.reset();
        REQUIRE(dev.beginFrame().has_value());
        render::RenderGraph graph;
        graph.reset(arena);
        render::FrameBlackboard bb{};
        bb.samplers = sharedSamplers.slots();
        bb.post.hdrSceneColor = graph.importTexture("LabHdrIn", dev.images(), hdrSrcImg);
        const auto rgRb = graph.importBuffer(
            "LabRb",
            dev.buffers(),
            rbBuf,
            {},
            render::RgBufferSyncState{rhi::PipelineStage::Host, rhi::AccessFlags::HostRead});

        const auto out = labPass.addToGraph(graph, bb.post.hdrSceneColor, params, bb.samplers);
        REQUIRE(out.has_value());
        CHECK((bb.post.hdrSceneColor == *out) == !params.enabled);
        bb.post.hdrSceneColor = *out;

        struct Rb {
            render::RgTransferTexture src;
            render::RgTransferBuffer dst;
        };
        graph.addTransferPass<Rb>(
            "ReadbackLab",
            [&](render::TransferPassBuilder& b, Rb& d) {
                d.src = b.readTexture(bb.post.hdrSceneColor);
                d.dst = b.writeBuffer(rgRb).token;
            },
            [](render::TransferContext& ctx, const Rb& d) {
                const rhi::BufferImageCopyRegion reg{
                    0u,
                    0u,
                    0u,
                    rhi::ImageAspect::Color,
                    0u,
                    0u,
                    1u,
                    {0, 0, 0},
                    {kWidth, kHeight, 1u}};
                ctx.copyImageToBuffer(d.src, d.dst, std::span{&reg, 1u});
            });
        const auto stats = graph.compile();
        REQUIRE(stats.has_value());
        if (!params.enabled) {
            // Disabled ShaderLab creates zero raster passes (only ReadbackLab exists).
            CHECK(stats->alivePasses == 1u);
        }
        const auto sp = graph.executeAndSubmit(dev, cmd, bindingCache);
        REQUIRE(sp.has_value());
        dev.endFrame(*sp);
        REQUIRE(dev.queues().wait(*sp).has_value());

        REQUIRE(dev.buffers().invalidate(rbBuf).has_value());
        std::vector<std::uint16_t> outHalfs(pixelCount * 4u, 0u);
        REQUIRE(
            dev.buffers().read(rbBuf, 0u, std::as_writable_bytes(std::span{outHalfs})).has_value());
        return outHalfs;
    };

    render::ShaderLabParams p05{};
    p05.enabled = true;
    p05.values = {0.5F, 2.0F, 0.1F, 0.0F, 0.0F, 0.0F, 0.0F, 0.0F};

    render::ShaderLabParams p10 = p05;
    p10.values[0] = 1.0F;

    render::ShaderLabParams pDisabled = p05;
    pDisabled.enabled = false;

    ShaderLabRunResult result{};
    result.thresh05 = runWithParams(p05);
    result.thresh10 = runWithParams(p10);
    result.disabled = runWithParams(pDisabled);

    auto rAt = [](const std::vector<std::uint16_t>& buf, std::uint32_t x, std::uint32_t y) {
        return halfToFloat(buf[(std::size_t{y} * kWidth + x) * 4u]);
    };

    // Threshold 0.5: x=0 (0.25) dimmed -> ~0.025; x=3 (0.50 == threshold) boosted -> ~1.0;
    // x=6 (1.50 > threshold) boosted -> ~3.0.
    CHECK(rAt(result.thresh05, 0u, 4u) < 0.05F);
    CHECK(std::abs(rAt(result.thresh05, 3u, 4u) - 1.0F) < 0.02F);
    CHECK(std::abs(rAt(result.thresh05, 6u, 4u) - 3.0F) < 0.05F);

    // Threshold 1.0: x=3 (0.50) flips from bright side to dimmed (~0.05); x=6 (1.50) stays bright.
    CHECK(rAt(result.thresh10, 3u, 4u) < 0.08F);
    CHECK(std::abs(rAt(result.thresh10, 6u, 4u) - 3.0F) < 0.05F);

    // Disabled passes original HDR through byte-identically.
    CHECK(result.disabled == hdrData);

    REQUIRE(dev.waitIdle().has_value());
    labPass.release();
    sharedSamplers.release(dev.binding());
    bindingCache.clear(dev.binding());
    REQUIRE(dev.images().destroy(hdrSrcImg).has_value());
    REQUIRE(dev.buffers().destroy(stageBuf).has_value());
    REQUIRE(dev.buffers().destroy(rbBuf).has_value());
    harness.closeAndCheckClean();
    return result;
}

} // namespace

TEST_CASE(
    "ShaderLabPass threshold visualizer matches exact linear HDR boundaries and Set/Heap parity",
    "[render-display-and-overlay-set-heap-parity]") {
    const ShaderLabRunResult heapRes =
        runShaderLabSuite("p13-shaderlab-heap", rhi::BindingBackendPreference::Auto);
    const ShaderLabRunResult setRes =
        runShaderLabSuite("p13-shaderlab-set13", rhi::BindingBackendPreference::DescriptorSet13);
    CHECK(heapRes.thresh05 == setRes.thresh05);
    CHECK(heapRes.thresh10 == setRes.thresh10);
    CHECK(heapRes.disabled == setRes.disabled);
}

namespace {

constexpr std::uint16_t kHalfPosInf = 0x7C00u;
constexpr std::uint16_t kHalfNegInf = 0xFC00u;
constexpr std::uint16_t kHalfQNaN = 0x7E00u;

std::vector<std::uint8_t> runSingleHdrPostPipeline(
    rhi::Device& dev,
    rhi::CommandContext& cmd,
    render::TransientBindingCache& bindingCache,
    render::SharedSamplers& sharedSamplers,
    render::BloomPass& bloomPass,
    render::DisplayPass& displayPass,
    render::FxaaPass* fxaaPass,
    render::OverlayPass* overlayPass,
    rhi::Format outputFormat,
    bool outputIsSrgb,
    std::uint32_t width,
    std::uint32_t height,
    const std::vector<std::uint16_t>& hdrHalfs,
    const render::ViewDesc& baseView,
    const render::OverlayDrawData* overlayDraw = nullptr,
    rhi::ImageHandle overlayFontImg = {},
    rhi::ImageHandle emissiveAoImg = {},
    rhi::ImageHandle depthImg = {}) {
    const std::size_t pixelCount = std::size_t{width} * height;
    REQUIRE(hdrHalfs.size() == pixelCount * 4u);

    auto createImg = [&](rhi::Format fmt, rhi::ImageUsage usage) {
        rhi::ImageDesc d{};
        d.format = fmt;
        d.width = width;
        d.height = height;
        d.usage = usage;
        auto res = dev.images().create(d);
        REQUIRE(res.has_value());
        return *res;
    };
    auto createBuf = [&](std::uint64_t bytes, rhi::BufferUsage usage, rhi::MemoryDomain mem) {
        rhi::BufferDesc d{};
        d.size = bytes;
        d.usage = usage;
        d.memory = mem;
        auto res = dev.buffers().create(d);
        REQUIRE(res.has_value());
        return *res;
    };

    const rhi::ImageHandle hdrImg = createImg(
        rhi::Format::Rgba16Float,
        rhi::ImageUsage::TransferDst | rhi::ImageUsage::Sampled | rhi::ImageUsage::ColorAttachment);
    const rhi::ImageHandle outImg = createImg(
        outputFormat,
        rhi::ImageUsage::ColorAttachment | rhi::ImageUsage::TransferSrc | rhi::ImageUsage::Sampled);
    const rhi::BufferHandle hdrStage =
        createBuf(pixelCount * 8u, rhi::BufferUsage::TransferSrc, rhi::MemoryDomain::CpuToGpu);
    const rhi::BufferHandle readback =
        createBuf(pixelCount * 4u, rhi::BufferUsage::TransferDst, rhi::MemoryDomain::GpuToCpu);
    REQUIRE(dev.buffers().write(hdrStage, 0u, std::as_bytes(std::span{hdrHalfs})).has_value());

    rhi::BufferHandle ovVb{};
    rhi::BufferHandle ovIb{};
    if (overlayPass != nullptr && overlayDraw != nullptr && !overlayDraw->commands.empty()) {
        ovVb = createBuf(
            overlayDraw->vertices.size() * sizeof(render::OverlayVertex),
            rhi::BufferUsage::VertexBuffer,
            rhi::MemoryDomain::CpuToGpu);
        ovIb = createBuf(
            overlayDraw->indices.size() * sizeof(std::uint16_t),
            rhi::BufferUsage::IndexBuffer,
            rhi::MemoryDomain::CpuToGpu);
        REQUIRE(dev.buffers()
                    .write(ovVb, 0u, std::as_bytes(std::span{overlayDraw->vertices}))
                    .has_value());
        REQUIRE(dev.buffers()
                    .write(ovIb, 0u, std::as_bytes(std::span{overlayDraw->indices}))
                    .has_value());
    }

    core::FrameLinearArena arena(512u * 1024u);
    {
        auto slot = dev.beginFrame();
        REQUIRE(slot.has_value());
        render::RenderGraph graph;
        graph.reset(arena);
        const auto rgStage = graph.importBuffer("T132Stage", dev.buffers(), hdrStage);
        const auto rgHdr =
            graph.importTexture("T132Hdr", dev.images(), hdrImg, rhi::ImageLayout::ShaderReadOnly);
        const auto rgOut = graph.importTexture("T132Out", dev.images(), outImg);
        const auto rgRb = graph.importBuffer(
            "T132Rb",
            dev.buffers(),
            readback,
            {},
            render::RgBufferSyncState{rhi::PipelineStage::Host, rhi::AccessFlags::HostRead});

        struct Upload {
            render::RgTransferBuffer src;
            render::RgTransferTexture dst;
        };
        render::RgTexture uploadedHdr{};
        graph.addTransferPass<Upload>(
            "T132UploadHdr",
            [&](render::TransferPassBuilder& b, Upload& d) {
                d.src = b.readBuffer(rgStage);
                const auto wr = b.writeTexture(rgHdr);
                d.dst = wr.token;
                uploadedHdr = wr.texture;
            },
            [width, height](render::TransferContext& ctx, const Upload& d) {
                const rhi::BufferImageCopyRegion reg{
                    0u,
                    0u,
                    0u,
                    rhi::ImageAspect::Color,
                    0u,
                    0u,
                    1u,
                    {0, 0, 0},
                    {width, height, 1u}};
                ctx.copyBufferToImage(d.src, d.dst, std::span{&reg, 1u});
            });

        render::ViewDesc view = baseView;
        view.output.format = outputFormat;
        view.output.extent = {width, height};
        view.output.isSrgbFormat = outputIsSrgb;

        render::DisplayPassInputs dispIn{};
        dispIn.hdr = uploadedHdr;
        if (emissiveAoImg.valid()) {
            dispIn.emissiveAo = graph.importTexture(
                "T132EmissiveAo", dev.images(), emissiveAoImg, rhi::ImageLayout::ShaderReadOnly);
        }
        if (depthImg.valid()) {
            dispIn.depth = graph.importTexture(
                "T132Depth", dev.images(), depthImg, rhi::ImageLayout::ShaderReadOnly);
        }
        if (view.config.debugView == render::DebugViewMode::Final &&
            view.config.postProcess.bloom.active()) {
            auto bOut = bloomPass.addToGraph(
                graph,
                render::BloomInputs{uploadedHdr, sharedSamplers.slots().bindingEpoch},
                view.config.postProcess.bloom);
            REQUIRE(bOut.has_value());
            dispIn.bloom = bOut->bloom;
        }

        const bool useFxaa = fxaaPass != nullptr &&
                             view.config.debugView == render::DebugViewMode::Final &&
                             view.config.postProcess.fxaa.enabled;
        render::RgTexture finalTex{};
        if (useFxaa) {
            render::RgTextureDesc ldrDesc{};
            ldrDesc.format = outputFormat;
            ldrDesc.width = width;
            ldrDesc.height = height;
            const auto rgLdr = graph.createTexture("T132DisplayLdr", ldrDesc);
            auto dOut = displayPass.addToGraph(graph, view, dispIn, rgLdr);
            REQUIRE(dOut.has_value());
            auto fOut = fxaaPass->addToGraph(
                graph, *dOut, rgOut, view.config.postProcess.fxaa, sharedSamplers.slots());
            REQUIRE(fOut.has_value());
            finalTex = *fOut;
        } else {
            auto dOut = displayPass.addToGraph(graph, view, dispIn, rgOut);
            REQUIRE(dOut.has_value());
            finalTex = *dOut;
        }

        if (overlayPass != nullptr && overlayDraw != nullptr && !overlayDraw->commands.empty()) {
            render::OverlayPassInputs ovIn{};
            ovIn.vertexBuffer = graph.importBuffer("T132OvVb", dev.buffers(), ovVb);
            ovIn.indexBuffer = graph.importBuffer("T132OvIb", dev.buffers(), ovIb);
            const auto rgFont = graph.importTexture(
                "T132OvFont", dev.images(), overlayFontImg, rhi::ImageLayout::ShaderReadOnly);
            std::array<render::OverlayTextureBinding, 1> ovTex{{{rgFont, false}}};
            ovIn.textures = ovTex;
            ovIn.drawData = *overlayDraw;
            auto oOut = overlayPass->addToGraph(graph, ovIn, finalTex, false, outputIsSrgb);
            REQUIRE(oOut.has_value());
            finalTex = *oOut;
        }

        struct Rb {
            render::RgTransferTexture src;
            render::RgTransferBuffer dst;
        };
        graph.addTransferPass<Rb>(
            "T132Readback",
            [&](render::TransferPassBuilder& b, Rb& d) {
                d.src = b.readTexture(finalTex);
                d.dst = b.writeBuffer(rgRb).token;
            },
            [width, height](render::TransferContext& ctx, const Rb& d) {
                const rhi::BufferImageCopyRegion reg{
                    0u,
                    0u,
                    0u,
                    rhi::ImageAspect::Color,
                    0u,
                    0u,
                    1u,
                    {0, 0, 0},
                    {width, height, 1u}};
                ctx.copyImageToBuffer(d.src, d.dst, std::span{&reg, 1u});
            });

        REQUIRE(graph.compile().has_value());
        const auto sp = graph.executeAndSubmit(dev, cmd, bindingCache);
        REQUIRE(sp.has_value());
        dev.endFrame(*sp);
        REQUIRE(dev.queues().wait(*sp).has_value());
    }

    REQUIRE(dev.buffers().invalidate(readback).has_value());
    std::vector<std::uint8_t> out(pixelCount * 4u, 0u);
    REQUIRE(dev.buffers().read(readback, 0u, std::as_writable_bytes(std::span{out})).has_value());

    REQUIRE(dev.waitIdle().has_value());
    bindingCache.clear(dev.binding());
    REQUIRE(dev.images().destroy(hdrImg).has_value());
    REQUIRE(dev.images().destroy(outImg).has_value());
    REQUIRE(dev.buffers().destroy(hdrStage).has_value());
    REQUIRE(dev.buffers().destroy(readback).has_value());
    if (ovVb.valid()) {
        REQUIRE(dev.buffers().destroy(ovVb).has_value());
    }
    if (ovIb.valid()) {
        REQUIRE(dev.buffers().destroy(ovIb).has_value());
    }
    return out;
}

std::vector<std::uint16_t> runBloomMip0Readback(
    rhi::Device& dev,
    rhi::CommandContext& cmd,
    render::TransientBindingCache& bindingCache,
    render::SharedSamplers& sharedSamplers,
    render::BloomPass& bloomPass,
    std::uint32_t width,
    std::uint32_t height,
    const std::vector<std::uint16_t>& hdrHalfs,
    const render::BloomSettings& settings,
    std::uint32_t& outMip0Width,
    std::uint32_t& outMip0Height) {
    const std::size_t srcPixels = std::size_t{width} * height;
    outMip0Width = (std::max)(width >> 1u, 1u);
    outMip0Height = (std::max)(height >> 1u, 1u);
    const std::size_t dstPixels = std::size_t{outMip0Width} * outMip0Height;

    rhi::ImageDesc hdrDesc{};
    hdrDesc.format = rhi::Format::Rgba16Float;
    hdrDesc.width = width;
    hdrDesc.height = height;
    hdrDesc.usage =
        rhi::ImageUsage::TransferDst | rhi::ImageUsage::Sampled | rhi::ImageUsage::ColorAttachment;
    auto hdrRes = dev.images().create(hdrDesc);
    REQUIRE(hdrRes.has_value());
    const rhi::ImageHandle hdrImg = *hdrRes;

    auto stageRes = dev.buffers().create(
        {srcPixels * 8u, rhi::BufferUsage::TransferSrc, rhi::MemoryDomain::CpuToGpu, "BloomStage"});
    REQUIRE(stageRes.has_value());
    const rhi::BufferHandle stageBuf = *stageRes;
    REQUIRE(dev.buffers().write(stageBuf, 0u, std::as_bytes(std::span{hdrHalfs})).has_value());

    auto rbRes = dev.buffers().create(
        {dstPixels * 8u, rhi::BufferUsage::TransferDst, rhi::MemoryDomain::GpuToCpu, "BloomRb"});
    REQUIRE(rbRes.has_value());
    const rhi::BufferHandle rbBuf = *rbRes;

    core::FrameLinearArena arena(512u * 1024u);
    {
        auto slot = dev.beginFrame();
        REQUIRE(slot.has_value());
        render::RenderGraph graph;
        graph.reset(arena);
        const auto rgStage = graph.importBuffer("BloomStage", dev.buffers(), stageBuf);
        const auto rgHdr =
            graph.importTexture("BloomHdr", dev.images(), hdrImg, rhi::ImageLayout::ShaderReadOnly);
        const auto rgRb = graph.importBuffer(
            "BloomRb",
            dev.buffers(),
            rbBuf,
            {},
            render::RgBufferSyncState{rhi::PipelineStage::Host, rhi::AccessFlags::HostRead});

        struct Upload {
            render::RgTransferBuffer src;
            render::RgTransferTexture dst;
        };
        render::RgTexture uploadedHdr{};
        graph.addTransferPass<Upload>(
            "UploadBloomHdr",
            [&](render::TransferPassBuilder& b, Upload& d) {
                d.src = b.readBuffer(rgStage);
                const auto wr = b.writeTexture(rgHdr);
                d.dst = wr.token;
                uploadedHdr = wr.texture;
            },
            [width, height](render::TransferContext& ctx, const Upload& d) {
                const rhi::BufferImageCopyRegion reg{
                    0u,
                    0u,
                    0u,
                    rhi::ImageAspect::Color,
                    0u,
                    0u,
                    1u,
                    {0, 0, 0},
                    {width, height, 1u}};
                ctx.copyBufferToImage(d.src, d.dst, std::span{&reg, 1u});
            });

        auto bOut = bloomPass.addToGraph(
            graph, render::BloomInputs{uploadedHdr, sharedSamplers.slots().bindingEpoch}, settings);
        REQUIRE(bOut.has_value());
        REQUIRE(bOut->bloom.valid());

        struct Rb {
            render::RgTransferTexture src;
            render::RgTransferBuffer dst;
        };
        graph.addTransferPass<Rb>(
            "ReadbackBloomMip0",
            [&](render::TransferPassBuilder& b, Rb& d) {
                d.src = b.readTexture(bOut->bloom);
                d.dst = b.writeBuffer(rgRb).token;
            },
            [outMip0Width, outMip0Height](render::TransferContext& ctx, const Rb& d) {
                const rhi::BufferImageCopyRegion reg{
                    0u,
                    0u,
                    0u,
                    rhi::ImageAspect::Color,
                    0u,
                    0u,
                    1u,
                    {0, 0, 0},
                    {outMip0Width, outMip0Height, 1u}};
                ctx.copyImageToBuffer(d.src, d.dst, std::span{&reg, 1u});
            });

        REQUIRE(graph.compile().has_value());
        const auto sp = graph.executeAndSubmit(dev, cmd, bindingCache);
        REQUIRE(sp.has_value());
        dev.endFrame(*sp);
        REQUIRE(dev.queues().wait(*sp).has_value());
    }

    REQUIRE(dev.buffers().invalidate(rbBuf).has_value());
    std::vector<std::uint16_t> out(dstPixels * 4u, 0u);
    REQUIRE(dev.buffers().read(rbBuf, 0u, std::as_writable_bytes(std::span{out})).has_value());

    REQUIRE(dev.waitIdle().has_value());
    bindingCache.clear(dev.binding());
    REQUIRE(dev.images().destroy(hdrImg).has_value());
    REQUIRE(dev.buffers().destroy(stageBuf).has_value());
    REQUIRE(dev.buffers().destroy(rbBuf).has_value());
    return out;
}

} // namespace

TEST_CASE(
    "T132.1 HDR color space: sRGB vs UNORM parity (including FXAA) and Overlay UI isolation",
    "[render-display-and-overlay-set-heap-parity]") {
    auto harness = P4bHarness::open("t132-1-colorspace", rhi::BindingBackendPreference::Auto);
    rhi::Device& dev = *harness.device;
    render::PassPrepareContext prep(dev);
    REQUIRE(prep.shaders().loadManifest(fs::path(AR_TEST_SHADER_DIR)).has_value());

    render::SharedSamplers sharedSamplers;
    REQUIRE(sharedSamplers.prepare(prep).has_value());
    render::PassPrepareContext sharedPrep = prep.withSharedSamplers(sharedSamplers.slots());

    render::BloomPass bloomPass;
    render::DisplayPass dispSrgb;
    render::DisplayPass dispUnorm;
    render::FxaaPass fxaaSrgb;
    render::FxaaPass fxaaUnorm;
    render::OverlayPass overlaySrgb;
    REQUIRE(bloomPass.prepare(sharedPrep).has_value());
    REQUIRE(dispSrgb.prepare(sharedPrep, rhi::Format::Rgba8Srgb).has_value());
    REQUIRE(dispUnorm.prepare(sharedPrep, rhi::Format::Rgba8Unorm).has_value());
    REQUIRE(fxaaSrgb.prepare(sharedPrep, rhi::Format::Rgba8Srgb).has_value());
    REQUIRE(fxaaUnorm.prepare(sharedPrep, rhi::Format::Rgba8Unorm).has_value());
    REQUIRE(overlaySrgb.prepare(sharedPrep, rhi::Format::Rgba8Srgb).has_value());

    auto cmdRes = dev.createCommandContext(rhi::QueueType::Graphics);
    REQUIRE(cmdRes.has_value());
    rhi::CommandContext& cmd = **cmdRes;
    render::TransientBindingCache bindingCache;

    // 32x32 highlight diagonal edge (linear 0.50 vs 0.78 under Neutral tone mapping):
    // sRGB encoded values are ~0.735 vs ~0.896. Under correct perceptual luma (one gamma curve),
    // lumaRange (~0.161) exceeds relativeThreshold (0.896 * 0.125 = 0.112) so FXAA MUST smooth
    // the stair-step on BOTH sRGB and UNORM targets. Applying sqrt() twice on UNORM crushes
    // lumaRange below the threshold and silently disables FXAA on bright edges.
    constexpr std::uint32_t kW = 32u;
    constexpr std::uint32_t kH = 32u;
    std::vector<std::uint16_t> hdr(std::size_t{kW} * kH * 4u, 0u);
    for (std::uint32_t y = 0u; y < kH; ++y) {
        for (std::uint32_t x = 0u; x < kW; ++x) {
            const bool upper = (y * 3u < x);
            const float v = upper ? 0.78F : 0.50F;
            const std::size_t idx = (std::size_t{y} * kW + x) * 4u;
            hdr[idx + 0u] = floatToHalf(v);
            hdr[idx + 1u] = floatToHalf(v);
            hdr[idx + 2u] = floatToHalf(v);
            hdr[idx + 3u] = floatToHalf(1.0F);
        }
    }

    render::ViewDesc view{};
    view.config.debugView = render::DebugViewMode::Final;
    view.config.exposureEV = 0.0F;
    view.config.postProcess.toneMapping.mode = render::ToneMapMode::Neutral;
    view.config.postProcess.fxaa.enabled = false;

    // 1. Display-only parity between hardware sRGB ROP and software UNORM sRGB encoding.
    const auto dispOnlySrgb = runSingleHdrPostPipeline(
        dev,
        cmd,
        bindingCache,
        sharedSamplers,
        bloomPass,
        dispSrgb,
        nullptr,
        nullptr,
        rhi::Format::Rgba8Srgb,
        true,
        kW,
        kH,
        hdr,
        view);
    const auto dispOnlyUnorm = runSingleHdrPostPipeline(
        dev,
        cmd,
        bindingCache,
        sharedSamplers,
        bloomPass,
        dispUnorm,
        nullptr,
        nullptr,
        rhi::Format::Rgba8Unorm,
        false,
        kW,
        kH,
        hdr,
        view);
    int maxDispDiff = 0;
    for (std::size_t i = 0u; i < dispOnlySrgb.size(); ++i) {
        maxDispDiff =
            (std::max)(maxDispDiff, std::abs(int{dispOnlySrgb[i]} - int{dispOnlyUnorm[i]}));
    }
    CHECK(maxDispDiff <= 1);

    // 2. Display + FXAA parity on sRGB vs UNORM: both must trigger AA along the bright stair-step.
    view.config.postProcess.fxaa.enabled = true;
    const auto fxaaOutSrgb = runSingleHdrPostPipeline(
        dev,
        cmd,
        bindingCache,
        sharedSamplers,
        bloomPass,
        dispSrgb,
        &fxaaSrgb,
        nullptr,
        rhi::Format::Rgba8Srgb,
        true,
        kW,
        kH,
        hdr,
        view);
    const auto fxaaOutUnorm = runSingleHdrPostPipeline(
        dev,
        cmd,
        bindingCache,
        sharedSamplers,
        bloomPass,
        dispUnorm,
        &fxaaUnorm,
        nullptr,
        rhi::Format::Rgba8Unorm,
        false,
        kW,
        kH,
        hdr,
        view);

    std::size_t changedSrgb = 0u;
    std::size_t changedUnorm = 0u;
    int maxFxaaDiff = 0;
    for (std::size_t i = 0u; i < fxaaOutSrgb.size(); i += 4u) {
        if (std::abs(int{fxaaOutSrgb[i]} - int{dispOnlySrgb[i]}) >= 2) {
            ++changedSrgb;
        }
        if (std::abs(int{fxaaOutUnorm[i]} - int{dispOnlyUnorm[i]}) >= 2) {
            ++changedUnorm;
        }
        maxFxaaDiff = (std::max)(maxFxaaDiff, std::abs(int{fxaaOutSrgb[i]} - int{fxaaOutUnorm[i]}));
    }
    CHECK(changedSrgb >= 8u);
    CHECK(changedUnorm >= 8u);
    CHECK(maxFxaaDiff <= 6);

    // 3. Overlay UI isolation: crisp UI quad after Bloom + Exposure + FXAA is unaffected by
    // EV/Bloom.
    rhi::ImageDesc fontDesc{};
    fontDesc.format = rhi::Format::Rgba8Unorm;
    fontDesc.width = 4u;
    fontDesc.height = 4u;
    fontDesc.usage = rhi::ImageUsage::TransferDst | rhi::ImageUsage::Sampled;
    auto fontRes = dev.images().create(fontDesc);
    REQUIRE(fontRes.has_value());
    const rhi::ImageHandle whiteFont = *fontRes;
    const std::vector<std::uint8_t> whiteBytes(4u * 4u * 4u, 255u);
    auto fontStage = dev.buffers().create(
        {whiteBytes.size(), rhi::BufferUsage::TransferSrc, rhi::MemoryDomain::CpuToGpu, "FontStg"});
    REQUIRE(fontStage.has_value());
    REQUIRE(dev.buffers().write(*fontStage, 0u, std::as_bytes(std::span{whiteBytes})).has_value());
    {
        core::FrameLinearArena arena(64u * 1024u);
        auto slot = dev.beginFrame();
        REQUIRE(slot.has_value());
        render::RenderGraph g;
        g.reset(arena);
        const auto s = g.importBuffer("FStg", dev.buffers(), *fontStage);
        const auto d =
            g.importTexture("FFont", dev.images(), whiteFont, rhi::ImageLayout::ShaderReadOnly);
        struct Up {
            render::RgTransferBuffer src;
            render::RgTransferTexture dst;
        };
        g.addTransferPass<Up>(
            "UploadWhiteFont",
            [&](render::TransferPassBuilder& b, Up& u) {
                u.src = b.readBuffer(s);
                u.dst = b.writeTexture(d).token;
            },
            [](render::TransferContext& ctx, const Up& u) {
                const rhi::BufferImageCopyRegion r{
                    0u, 0u, 0u, rhi::ImageAspect::Color, 0u, 0u, 1u, {0, 0, 0}, {4u, 4u, 1u}};
                ctx.copyBufferToImage(u.src, u.dst, std::span{&r, 1u});
            });
        REQUIRE(g.compile().has_value());
        const auto sp = g.executeAndSubmit(dev, cmd, bindingCache);
        REQUIRE(sp.has_value());
        dev.endFrame(*sp);
        REQUIRE(dev.queues().wait(*sp).has_value());
    }

    render::OverlayDrawData ui{};
    ui.displayWidth = static_cast<float>(kW);
    ui.displayHeight = static_cast<float>(kH);
    const std::uint32_t uiColor = 0xFF2080E0u; // R=0xE0=224, G=0x80=128, B=0x20=32, A=255
    const std::array<render::OverlayVertex, 4> uiVerts{{
        {8.0F, 8.0F, 0.5F, 0.5F, uiColor},
        {16.0F, 8.0F, 0.5F, 0.5F, uiColor},
        {16.0F, 16.0F, 0.5F, 0.5F, uiColor},
        {8.0F, 16.0F, 0.5F, 0.5F, uiColor},
    }};
    const std::array<std::uint16_t, 6> uiIdx{0u, 1u, 2u, 0u, 2u, 3u};
    const std::array<render::OverlayPassDrawCommand, 1> uiCmd{{
        {0u, 6u, 0, 0, 0, kW, kH, 0u},
    }};
    ui.vertices = uiVerts;
    ui.indices = uiIdx;
    ui.commands = uiCmd;

    render::ViewDesc lowEvView = view;
    lowEvView.config.exposureEV = -2.0F;
    lowEvView.config.postProcess.bloom.enabled = false;
    const auto withUiLowEv = runSingleHdrPostPipeline(
        dev,
        cmd,
        bindingCache,
        sharedSamplers,
        bloomPass,
        dispSrgb,
        &fxaaSrgb,
        &overlaySrgb,
        rhi::Format::Rgba8Srgb,
        true,
        kW,
        kH,
        hdr,
        lowEvView,
        &ui,
        whiteFont);

    render::ViewDesc highEvBloomView = view;
    highEvBloomView.config.exposureEV = +3.0F;
    highEvBloomView.config.postProcess.bloom.enabled = true;
    highEvBloomView.config.postProcess.bloom.threshold = 0.2F;
    highEvBloomView.config.postProcess.bloom.intensity = 1.0F;
    const auto withUiHighEv = runSingleHdrPostPipeline(
        dev,
        cmd,
        bindingCache,
        sharedSamplers,
        bloomPass,
        dispSrgb,
        &fxaaSrgb,
        &overlaySrgb,
        rhi::Format::Rgba8Srgb,
        true,
        kW,
        kH,
        hdr,
        highEvBloomView,
        &ui,
        whiteFont);

    for (std::uint32_t y = 8u; y < 16u; ++y) {
        for (std::uint32_t x = 8u; x < 16u; ++x) {
            const std::size_t idx = (std::size_t{y} * kW + x) * 4u;
            CHECK(std::abs(int{withUiLowEv[idx + 0u]} - 224) <= 1);
            CHECK(std::abs(int{withUiLowEv[idx + 1u]} - 128) <= 1);
            CHECK(std::abs(int{withUiLowEv[idx + 2u]} - 32) <= 1);
            CHECK(withUiLowEv[idx + 0u] == withUiHighEv[idx + 0u]);
            CHECK(withUiLowEv[idx + 1u] == withUiHighEv[idx + 1u]);
            CHECK(withUiLowEv[idx + 2u] == withUiHighEv[idx + 2u]);
        }
    }
    // Outside UI rect, scene content preserved (clearOutput=false) and responds to EV/Bloom.
    CHECK(withUiHighEv[(24u * kW + 24u) * 4u] > withUiLowEv[(24u * kW + 24u) * 4u]);

    REQUIRE(dev.waitIdle().has_value());
    REQUIRE(dev.images().destroy(whiteFont).has_value());
    REQUIRE(dev.buffers().destroy(*fontStage).has_value());
    bloomPass.release();
    dispSrgb.release(dev.binding());
    dispUnorm.release(dev.binding());
    fxaaSrgb.release(dev.binding());
    fxaaUnorm.release(dev.binding());
    overlaySrgb.release(dev.binding());
    sharedSamplers.release(dev.binding());
    bindingCache.clear(dev.binding());
    harness.closeAndCheckClean();
}

TEST_CASE(
    "T132.2 Bloom numerical boundaries: black, Karis impulse, soft knee, NaN/Inf, odd extents, "
    "mipCount, Set/Heap parity",
    "[render-display-and-overlay-set-heap-parity]") {
    auto runBloomSuite = [](const std::string& runName, rhi::BindingBackendPreference pref) {
        auto harness = P4bHarness::open(runName, pref);
        rhi::Device& dev = *harness.device;
        render::PassPrepareContext prep(dev);
        REQUIRE(prep.shaders().loadManifest(fs::path(AR_TEST_SHADER_DIR)).has_value());

        render::SharedSamplers sharedSamplers;
        REQUIRE(sharedSamplers.prepare(prep).has_value());
        render::PassPrepareContext sharedPrep = prep.withSharedSamplers(sharedSamplers.slots());

        render::BloomPass bloomPass;
        REQUIRE(bloomPass.prepare(sharedPrep).has_value());

        auto cmdRes = dev.createCommandContext(rhi::QueueType::Graphics);
        REQUIRE(cmdRes.has_value());
        rhi::CommandContext& cmd = **cmdRes;
        render::TransientBindingCache bindingCache;

        std::uint32_t mw = 0u, mh = 0u;
        render::BloomSettings bs{};
        bs.enabled = true;
        bs.threshold = 1.0F;
        bs.knee = 0.5F;
        bs.intensity = 1.0F;
        bs.mipCount = 3u;

        // 1. Pure black image -> exact zero bloom everywhere.
        {
            const std::vector<std::uint16_t> black(16u * 16u * 4u, 0u);
            const auto out = runBloomMip0Readback(
                dev, cmd, bindingCache, sharedSamplers, bloomPass, 16u, 16u, black, bs, mw, mh);
            for (std::size_t i = 0u; i < out.size(); i += 4u) {
                CHECK(halfToFloat(out[i + 0u]) == 0.0F);
                CHECK(halfToFloat(out[i + 1u]) == 0.0F);
                CHECK(halfToFloat(out[i + 2u]) == 0.0F);
            }
        }

        // 2. Threshold & soft knee monotonicity + RGB hue preservation.
        auto evalUniform = [&](float r, float g, float b, float knee, std::uint32_t mips) {
            std::vector<std::uint16_t> buf(16u * 16u * 4u, 0u);
            for (std::size_t p = 0u; p < 16u * 16u; ++p) {
                buf[p * 4u + 0u] = floatToHalf(r);
                buf[p * 4u + 1u] = floatToHalf(g);
                buf[p * 4u + 2u] = floatToHalf(b);
                buf[p * 4u + 3u] = floatToHalf(1.0F);
            }
            render::BloomSettings s = bs;
            s.knee = knee;
            s.mipCount = mips;
            const auto out = runBloomMip0Readback(
                dev, cmd, bindingCache, sharedSamplers, bloomPass, 16u, 16u, buf, s, mw, mh);
            const std::size_t center = (std::size_t{mh / 2u} * mw + mw / 2u) * 4u;
            return std::array<float, 3>{
                halfToFloat(out[center + 0u]),
                halfToFloat(out[center + 1u]),
                halfToFloat(out[center + 2u])};
        };

        const auto belowSoft = evalUniform(0.45F, 0.45F, 0.45F, 0.5F, 1u);
        const auto inSoftKnee = evalUniform(0.75F, 0.75F, 0.75F, 0.5F, 1u);
        const auto aboveThresh = evalUniform(1.50F, 1.50F, 1.50F, 0.5F, 1u);
        const auto brighter = evalUniform(3.00F, 3.00F, 3.00F, 0.5F, 1u);
        CHECK(belowSoft[0] == 0.0F);
        CHECK(inSoftKnee[0] > 0.01F);
        CHECK(inSoftKnee[0] < 0.25F);
        CHECK(aboveThresh[0] > inSoftKnee[0]);
        CHECK(brighter[0] > aboveThresh[0]);

        const auto hardBelow = evalUniform(0.95F, 0.95F, 0.95F, 0.0F, 1u);
        const auto hardAbove = evalUniform(1.50F, 1.50F, 1.50F, 0.0F, 1u);
        CHECK(hardBelow[0] == 0.0F);
        CHECK(hardAbove[0] > 0.40F);

        const auto redPatch = evalUniform(4.0F, 0.2F, 0.1F, 0.5F, 2u);
        CHECK(redPatch[0] > redPatch[1] * 10.0F);
        CHECK(redPatch[0] > redPatch[2] * 10.0F);

        // 3. Mip count scaling: wider mip chains accumulate monotonically on broad bright fields.
        const auto m1 = evalUniform(3.0F, 3.0F, 3.0F, 0.5F, 1u);
        const auto m3 = evalUniform(3.0F, 3.0F, 3.0F, 0.5F, 3u);
        const auto m5 = evalUniform(3.0F, 3.0F, 3.0F, 0.5F, 5u);
        CHECK(m1[0] > 0.0F);
        CHECK(m3[0] > m1[0]);
        CHECK(m5[0] >= m3[0]);

        // 4. NaN / +Inf / -Inf / negative sanitization: must NEVER poison pyramid with NaN/Inf.
        std::vector<std::uint16_t> toxicOut;
        {
            std::vector<std::uint16_t> toxic(16u * 16u * 4u, 0u);
            for (std::size_t p = 0u; p < 16u * 16u; ++p) {
                toxic[p * 4u + 0u] = floatToHalf(3.0F);
                toxic[p * 4u + 1u] = floatToHalf(3.0F);
                toxic[p * 4u + 2u] = floatToHalf(3.0F);
                toxic[p * 4u + 3u] = floatToHalf(1.0F);
            }
            const auto setRaw = [&](std::uint32_t x, std::uint32_t y, std::uint16_t h) {
                const std::size_t idx = (std::size_t{y} * 16u + x) * 4u;
                toxic[idx + 0u] = h;
                toxic[idx + 1u] = h;
                toxic[idx + 2u] = h;
            };
            setRaw(3u, 3u, kHalfQNaN);
            setRaw(11u, 4u, kHalfPosInf);
            setRaw(5u, 12u, kHalfNegInf);
            setRaw(12u, 12u, floatToHalf(-10.0F));

            toxicOut = runBloomMip0Readback(
                dev, cmd, bindingCache, sharedSamplers, bloomPass, 16u, 16u, toxic, bs, mw, mh);
            for (std::size_t i = 0u; i < toxicOut.size(); i += 4u) {
                const float r = halfToFloat(toxicOut[i + 0u]);
                const float g = halfToFloat(toxicOut[i + 1u]);
                const float b = halfToFloat(toxicOut[i + 2u]);
                REQUIRE(std::isfinite(r));
                REQUIRE(std::isfinite(g));
                REQUIRE(std::isfinite(b));
                CHECK(r >= 0.0F);
                CHECK(g >= 0.0F);
                CHECK(b >= 0.0F);
            }
            // Healthy center pixels still preserve strong bloom energy.
            const std::size_t mid = (std::size_t{mh / 2u} * mw + mw / 2u) * 4u;
            CHECK(halfToFloat(toxicOut[mid]) > 1.0F);
        }

        // 5. Odd & tiny extents (1x1, 17x9, 65x37) + single-pixel impulse symmetry.
        for (const auto [w, h] : std::array<std::pair<std::uint32_t, std::uint32_t>, 3>{
                 {{1u, 1u}, {17u, 9u}, {65u, 37u}}}) {
            std::vector<std::uint16_t> imp(std::size_t{w} * h * 4u, 0u);
            const std::size_t c = (std::size_t{h / 2u} * w + w / 2u) * 4u;
            imp[c + 0u] = floatToHalf(40.0F);
            imp[c + 1u] = floatToHalf(40.0F);
            imp[c + 2u] = floatToHalf(40.0F);
            imp[c + 3u] = floatToHalf(1.0F);
            render::BloomSettings oddBs = bs;
            oddBs.mipCount = 5u;
            const auto out = runBloomMip0Readback(
                dev, cmd, bindingCache, sharedSamplers, bloomPass, w, h, imp, oddBs, mw, mh);
            float maxVal = 0.0F;
            for (std::size_t i = 0u; i < out.size(); i += 4u) {
                const float v = halfToFloat(out[i]);
                REQUIRE(std::isfinite(v));
                CHECK(v >= 0.0F);
                maxVal = (std::max)(maxVal, v);
            }
            CHECK(maxVal > 0.0F);
            // Karis average prevents single-pixel impulse (40.0) from exploding near raw 40.
            if (w >= 17u) {
                CHECK(maxVal < 30.0F);
            }
        }

        REQUIRE(dev.waitIdle().has_value());
        bloomPass.release();
        sharedSamplers.release(dev.binding());
        bindingCache.clear(dev.binding());
        harness.closeAndCheckClean();
        return toxicOut;
    };

    const auto heapToxic = runBloomSuite("t132-2-bloom-heap", rhi::BindingBackendPreference::Auto);
    const auto setToxic =
        runBloomSuite("t132-2-bloom-set13", rhi::BindingBackendPreference::DescriptorSet13);
    CHECK(heapToxic == setToxic);
}

TEST_CASE(
    "T132.3 Tone Mapping (ACES/AgX/Reinhard/Neutral) and Exposure EV numerical contract",
    "[render-display-and-overlay-set-heap-parity]") {
    auto runToneSuite = [](const std::string& runName, rhi::BindingBackendPreference pref) {
        auto harness = P4bHarness::open(runName, pref);
        rhi::Device& dev = *harness.device;
        render::PassPrepareContext prep(dev);
        REQUIRE(prep.shaders().loadManifest(fs::path(AR_TEST_SHADER_DIR)).has_value());

        render::SharedSamplers sharedSamplers;
        REQUIRE(sharedSamplers.prepare(prep).has_value());
        render::PassPrepareContext sharedPrep = prep.withSharedSamplers(sharedSamplers.slots());

        render::BloomPass bloomPass;
        render::DisplayPass dispPass;
        REQUIRE(bloomPass.prepare(sharedPrep).has_value());
        REQUIRE(dispPass.prepare(sharedPrep, rhi::Format::Rgba8Srgb).has_value());

        auto cmdRes = dev.createCommandContext(rhi::QueueType::Graphics);
        REQUIRE(cmdRes.has_value());
        rhi::CommandContext& cmd = **cmdRes;
        render::TransientBindingCache bindingCache;

        // 16x4 test chart:
        // Row 0: 10 grayscale ramp steps [0, 0.02, 0.08, 0.18, 0.5, 1, 2, 5, 20, 100], then special
        //        columns: 10=NaN, 11=+Inf, 12=-Inf, 13=(-2,-2,-2), 14=pure white(1), 15=black(0).
        // Row 1: saturated colors (10,0,0), (0,10,0), (0,0,10), (20,0.5,0.5), (0.4,0.2,0.1).
        constexpr std::uint32_t kW = 16u;
        constexpr std::uint32_t kH = 4u;
        constexpr std::array<float, 10> kRamp{
            0.0F, 0.02F, 0.08F, 0.18F, 0.5F, 1.0F, 2.0F, 5.0F, 20.0F, 100.0F};
        std::vector<std::uint16_t> chart(std::size_t{kW} * kH * 4u, 0u);
        auto setRgb = [&](std::uint32_t x, std::uint32_t y, float r, float g, float b) {
            const std::size_t idx = (std::size_t{y} * kW + x) * 4u;
            chart[idx + 0u] = floatToHalf(r);
            chart[idx + 1u] = floatToHalf(g);
            chart[idx + 2u] = floatToHalf(b);
            chart[idx + 3u] = floatToHalf(1.0F);
        };
        auto setRaw = [&](std::uint32_t x, std::uint32_t y, std::uint16_t h) {
            const std::size_t idx = (std::size_t{y} * kW + x) * 4u;
            chart[idx + 0u] = h;
            chart[idx + 1u] = h;
            chart[idx + 2u] = h;
            chart[idx + 3u] = floatToHalf(1.0F);
        };
        for (std::uint32_t x = 0u; x < kRamp.size(); ++x) {
            setRgb(x, 0u, kRamp[x], kRamp[x], kRamp[x]);
        }
        setRaw(10u, 0u, kHalfQNaN);
        setRaw(11u, 0u, kHalfPosInf);
        setRaw(12u, 0u, kHalfNegInf);
        setRgb(13u, 0u, -2.0F, -2.0F, -2.0F);
        setRgb(14u, 0u, 1.0F, 1.0F, 1.0F);

        setRgb(0u, 1u, 10.0F, 0.0F, 0.0F);
        setRgb(1u, 1u, 0.0F, 10.0F, 0.0F);
        setRgb(2u, 1u, 0.0F, 0.0F, 10.0F);
        setRgb(3u, 1u, 20.0F, 0.5F, 0.5F);
        setRgb(4u, 1u, 0.4F, 0.2F, 0.1F);

        std::array<std::vector<std::uint8_t>, render::kToneMapModeCount> modeOutputs{};
        for (std::uint32_t m = 0u; m < render::kToneMapModeCount; ++m) {
            render::ViewDesc view{};
            view.config.debugView = render::DebugViewMode::Final;
            view.config.exposureEV = 0.0F;
            view.config.postProcess.toneMapping.mode = static_cast<render::ToneMapMode>(m);
            modeOutputs[m] = runSingleHdrPostPipeline(
                dev,
                cmd,
                bindingCache,
                sharedSamplers,
                bloomPass,
                dispPass,
                nullptr,
                nullptr,
                rhi::Format::Rgba8Srgb,
                true,
                kW,
                kH,
                chart,
                view);
            const auto& px = modeOutputs[m];
            auto at = [&](std::uint32_t x, std::uint32_t y, std::uint32_t c) {
                return px[(std::size_t{y} * kW + x) * 4u + c];
            };

            // Zero -> exact black.
            CHECK(at(0u, 0u, 0u) == 0u);
            CHECK(at(0u, 0u, 1u) == 0u);
            CHECK(at(0u, 0u, 2u) == 0u);

            // Strict non-decreasing grayscale ramp + highlight compression.
            for (std::uint32_t x = 1u; x < kRamp.size(); ++x) {
                CHECK(at(x, 0u, 0u) >= at(x - 1u, 0u, 0u));
                CHECK(std::abs(int{at(x, 0u, 0u)} - int{at(x, 0u, 1u)}) <= 1);
                CHECK(std::abs(int{at(x, 0u, 0u)} - int{at(x, 0u, 2u)}) <= 1);
            }
            CHECK(at(9u, 0u, 0u) > at(3u, 0u, 0u));

            // NaN, -Inf, negative -> clean 0; +Inf -> bright finite highlight (NOT black/NaN!).
            CHECK(at(10u, 0u, 0u) == 0u);
            CHECK(at(11u, 0u, 0u) >= 230u);
            CHECK(at(12u, 0u, 0u) == 0u);
            CHECK(at(13u, 0u, 0u) == 0u);

            // Primary RGB dominance preserved.
            CHECK(at(0u, 1u, 0u) > at(0u, 1u, 1u));
            CHECK(at(1u, 1u, 1u) > at(1u, 1u, 0u));
            CHECK(at(2u, 1u, 2u) > at(2u, 1u, 0u));

            // Exposure EV power-of-2 equivalence: EV +2 on 0.18 == EV 0 on 0.72 (and EV -1 on 1.0
            // == EV 0 on 0.5).
            render::ViewDesc evPlus2 = view;
            evPlus2.config.exposureEV = +2.0F;
            const auto outPlus2 = runSingleHdrPostPipeline(
                dev,
                cmd,
                bindingCache,
                sharedSamplers,
                bloomPass,
                dispPass,
                nullptr,
                nullptr,
                rhi::Format::Rgba8Srgb,
                true,
                kW,
                kH,
                chart,
                evPlus2);
            render::ViewDesc evMinus1 = view;
            evMinus1.config.exposureEV = -1.0F;
            const auto outMinus1 = runSingleHdrPostPipeline(
                dev,
                cmd,
                bindingCache,
                sharedSamplers,
                bloomPass,
                dispPass,
                nullptr,
                nullptr,
                rhi::Format::Rgba8Srgb,
                true,
                kW,
                kH,
                chart,
                evMinus1);

            // Column 4 (0.5) at EV +2 -> 2.0 == Column 6 (2.0) at EV 0.
            CHECK(std::abs(int{outPlus2[4u * 4u]} - int{at(6u, 0u, 0u)}) <= 1);
            // Column 5 (1.0) at EV -1 -> 0.5 == Column 4 (0.5) at EV 0.
            CHECK(std::abs(int{outMinus1[5u * 4u]} - int{at(4u, 0u, 0u)}) <= 1);
        }

        // ACES and AgX desaturate extreme red (20, 0.5, 0.5) toward white (G/B lifted).
        CHECK(modeOutputs[0][(1u * kW + 3u) * 4u + 1u] > 100u);
        CHECK(modeOutputs[1][(1u * kW + 3u) * 4u + 1u] > 100u);

        // Emissive + Bloom compositing lifts dark neighbor next to bright pixel.
        {
            std::vector<std::uint16_t> emHdr(16u * 16u * 4u, 0u);
            for (std::uint32_t y = 6u; y < 10u; ++y) {
                for (std::uint32_t x = 6u; x < 10u; ++x) {
                    const std::size_t idx = (std::size_t{y} * 16u + x) * 4u;
                    emHdr[idx + 0u] = floatToHalf(8.0F);
                    emHdr[idx + 1u] = floatToHalf(8.0F);
                    emHdr[idx + 2u] = floatToHalf(8.0F);
                    emHdr[idx + 3u] = floatToHalf(1.0F);
                }
            }
            render::ViewDesc noBloom{};
            noBloom.config.postProcess.bloom.enabled = false;
            const auto offPx = runSingleHdrPostPipeline(
                dev,
                cmd,
                bindingCache,
                sharedSamplers,
                bloomPass,
                dispPass,
                nullptr,
                nullptr,
                rhi::Format::Rgba8Srgb,
                true,
                16u,
                16u,
                emHdr,
                noBloom);

            render::ViewDesc withBloom = noBloom;
            withBloom.config.postProcess.bloom.enabled = true;
            withBloom.config.postProcess.bloom.threshold = 1.0F;
            withBloom.config.postProcess.bloom.intensity = 0.5F;
            withBloom.config.postProcess.bloom.mipCount = 3u;
            const auto onPx = runSingleHdrPostPipeline(
                dev,
                cmd,
                bindingCache,
                sharedSamplers,
                bloomPass,
                dispPass,
                nullptr,
                nullptr,
                rhi::Format::Rgba8Srgb,
                true,
                16u,
                16u,
                emHdr,
                withBloom);

            const std::size_t haloIdx = (4u * 16u + 8u) * 4u;
            CHECK(offPx[haloIdx] == 0u);
            CHECK(onPx[haloIdx] > 10u);
        }

        REQUIRE(dev.waitIdle().has_value());
        bloomPass.release();
        dispPass.release(dev.binding());
        sharedSamplers.release(dev.binding());
        bindingCache.clear(dev.binding());
        harness.closeAndCheckClean();
        return modeOutputs;
    };

    const auto heapModes = runToneSuite("t132-3-tonemap-heap", rhi::BindingBackendPreference::Auto);
    const auto setModes =
        runToneSuite("t132-3-tonemap-set13", rhi::BindingBackendPreference::DescriptorSet13);
    CHECK(heapModes == setModes);
}

TEST_CASE(
    "T132.4 FXAA 3.11 deterministic patterns: H/V/diagonal, checkerboard, tiny/odd extents, "
    "borders, Set/Heap parity",
    "[render-display-and-overlay-set-heap-parity]") {
    auto runFxaaSuite = [](const std::string& runName, rhi::BindingBackendPreference pref) {
        auto harness = P4bHarness::open(runName, pref);
        rhi::Device& dev = *harness.device;
        render::PassPrepareContext prep(dev);
        REQUIRE(prep.shaders().loadManifest(fs::path(AR_TEST_SHADER_DIR)).has_value());

        render::SharedSamplers sharedSamplers;
        REQUIRE(sharedSamplers.prepare(prep).has_value());
        render::PassPrepareContext sharedPrep = prep.withSharedSamplers(sharedSamplers.slots());

        render::BloomPass bloomPass;
        render::DisplayPass dispPass;
        render::FxaaPass fxaaPass;
        REQUIRE(bloomPass.prepare(sharedPrep).has_value());
        REQUIRE(dispPass.prepare(sharedPrep, rhi::Format::Rgba8Srgb).has_value());
        REQUIRE(fxaaPass.prepare(sharedPrep, rhi::Format::Rgba8Srgb).has_value());

        auto cmdRes = dev.createCommandContext(rhi::QueueType::Graphics);
        REQUIRE(cmdRes.has_value());
        rhi::CommandContext& cmd = **cmdRes;
        render::TransientBindingCache bindingCache;

        auto makeHdr = [](std::uint32_t w, std::uint32_t h, auto&& fn) {
            std::vector<std::uint16_t> buf(std::size_t{w} * h * 4u, 0u);
            for (std::uint32_t y = 0u; y < h; ++y) {
                for (std::uint32_t x = 0u; x < w; ++x) {
                    const float v = fn(x, y);
                    const std::size_t idx = (std::size_t{y} * w + x) * 4u;
                    buf[idx + 0u] = floatToHalf(v);
                    buf[idx + 1u] = floatToHalf(v);
                    buf[idx + 2u] = floatToHalf(v);
                    buf[idx + 3u] = floatToHalf(1.0F);
                }
            }
            return buf;
        };

        render::ViewDesc vOff{};
        vOff.config.postProcess.toneMapping.mode = render::ToneMapMode::Neutral;
        vOff.config.postProcess.fxaa.enabled = false;
        render::ViewDesc vOn = vOff;
        vOn.config.postProcess.fxaa.enabled = true;

        // 1. Shallow diagonal stair-step (y*3 < x): FXAA smooths stair pixels while keeping flat
        // corners untouched.
        const auto diagHdr = makeHdr(32u, 32u, [](std::uint32_t x, std::uint32_t y) {
            return (y * 3u < x) ? 0.85F : 0.05F;
        });
        const auto diagOff = runSingleHdrPostPipeline(
            dev,
            cmd,
            bindingCache,
            sharedSamplers,
            bloomPass,
            dispPass,
            nullptr,
            nullptr,
            rhi::Format::Rgba8Srgb,
            true,
            32u,
            32u,
            diagHdr,
            vOff);
        const auto diagOn = runSingleHdrPostPipeline(
            dev,
            cmd,
            bindingCache,
            sharedSamplers,
            bloomPass,
            dispPass,
            &fxaaPass,
            nullptr,
            rhi::Format::Rgba8Srgb,
            true,
            32u,
            32u,
            diagHdr,
            vOn);

        std::size_t smoothedCount = 0u;
        for (std::uint32_t y = 0u; y < 32u; ++y) {
            for (std::uint32_t x = 0u; x < 32u; ++x) {
                const std::size_t idx = (std::size_t{y} * 32u + x) * 4u;
                if (std::abs(int{diagOn[idx]} - int{diagOff[idx]}) >= 4) {
                    ++smoothedCount;
                }
            }
        }
        CHECK(smoothedCount >= 12u);
        // Flat corners far from edge stay byte-identical.
        CHECK(diagOn[(28u * 32u + 2u) * 4u] == diagOff[(28u * 32u + 2u) * 4u]);
        CHECK(diagOn[(1u * 32u + 28u) * 4u] == diagOff[(1u * 32u + 28u) * 4u]);

        // 2. Pure horizontal & vertical step edges: interior away from edge stays exact, values
        // remain bounded within [min, max].
        const auto hvHdr = makeHdr(32u, 32u, [](std::uint32_t x, std::uint32_t y) {
            return (x < 16u && y < 16u) ? 0.85F : 0.05F;
        });
        const auto hvOff = runSingleHdrPostPipeline(
            dev,
            cmd,
            bindingCache,
            sharedSamplers,
            bloomPass,
            dispPass,
            nullptr,
            nullptr,
            rhi::Format::Rgba8Srgb,
            true,
            32u,
            32u,
            hvHdr,
            vOff);
        const auto hvOn = runSingleHdrPostPipeline(
            dev,
            cmd,
            bindingCache,
            sharedSamplers,
            bloomPass,
            dispPass,
            &fxaaPass,
            nullptr,
            rhi::Format::Rgba8Srgb,
            true,
            32u,
            32u,
            hvHdr,
            vOn);
        const std::uint8_t loVal = hvOff[(24u * 32u + 24u) * 4u];
        const std::uint8_t hiVal = hvOff[(4u * 32u + 4u) * 4u];
        for (std::size_t i = 0u; i < hvOn.size(); i += 4u) {
            CHECK(hvOn[i] >= loVal);
            CHECK(hvOn[i] <= hiVal);
        }
        CHECK(hvOn[(4u * 32u + 4u) * 4u] == hiVal);
        CHECK(hvOn[(24u * 32u + 24u) * 4u] == loVal);

        // 3. 1x1 checkerboard (high-frequency): subpixelQuality=0.75 attenuates contrast more than
        // 0.0, while staying bounded.
        const auto checkHdr = makeHdr(16u, 16u, [](std::uint32_t x, std::uint32_t y) {
            return ((x + y) & 1u) != 0u ? 0.85F : 0.05F;
        });
        render::ViewDesc vSub0 = vOn;
        vSub0.config.postProcess.fxaa.subpixelQuality = 0.0F;
        const auto chkSub0 = runSingleHdrPostPipeline(
            dev,
            cmd,
            bindingCache,
            sharedSamplers,
            bloomPass,
            dispPass,
            &fxaaPass,
            nullptr,
            rhi::Format::Rgba8Srgb,
            true,
            16u,
            16u,
            checkHdr,
            vSub0);
        const auto chkSub75 = runSingleHdrPostPipeline(
            dev,
            cmd,
            bindingCache,
            sharedSamplers,
            bloomPass,
            dispPass,
            &fxaaPass,
            nullptr,
            rhi::Format::Rgba8Srgb,
            true,
            16u,
            16u,
            checkHdr,
            vOn);
        int rangeSub0 = 0;
        int rangeSub75 = 0;
        {
            std::uint8_t min0 = 255u, max0 = 0u, min75 = 255u, max75 = 0u;
            for (std::uint32_t y = 2u; y < 14u; ++y) {
                for (std::uint32_t x = 2u; x < 14u; ++x) {
                    const std::size_t idx = (std::size_t{y} * 16u + x) * 4u;
                    min0 = (std::min)(min0, chkSub0[idx]);
                    max0 = (std::max)(max0, chkSub0[idx]);
                    min75 = (std::min)(min75, chkSub75[idx]);
                    max75 = (std::max)(max75, chkSub75[idx]);
                }
            }
            rangeSub0 = int{max0} - int{min0};
            rangeSub75 = int{max75} - int{min75};
        }
        CHECK(rangeSub75 < rangeSub0);

        // 4. Tiny / odd extents & viewport border contrast stripes (1x1, 2x2, 17x9).
        for (const auto [w, h] : std::array<std::pair<std::uint32_t, std::uint32_t>, 3>{
                 {{1u, 1u}, {2u, 2u}, {17u, 9u}}}) {
            const auto borderHdr = makeHdr(w, h, [w, h](std::uint32_t x, std::uint32_t y) {
                return (x == 0u || y == 0u || x + 1u == w || y + 1u == h) ? 0.85F : 0.05F;
            });
            const auto out = runSingleHdrPostPipeline(
                dev,
                cmd,
                bindingCache,
                sharedSamplers,
                bloomPass,
                dispPass,
                &fxaaPass,
                nullptr,
                rhi::Format::Rgba8Srgb,
                true,
                w,
                h,
                borderHdr,
                vOn);
            REQUIRE(out.size() == std::size_t{w} * h * 4u);
            for (std::size_t i = 0u; i < out.size(); i += 4u) {
                CHECK(out[i + 3u] == 255u);
            }
        }

        // 5. Legal zero thresholds (contrastThreshold=0, relativeThreshold=0) on a perfectly flat
        //    color field: lumaRange == 0 MUST early-out cleanly without 0/0 NaN corruption.
        {
            const auto flatHdr =
                makeHdr(16u, 16u, [](std::uint32_t, std::uint32_t) { return 0.35F; });
            render::ViewDesc vZeroThresh = vOn;
            vZeroThresh.config.postProcess.fxaa.contrastThreshold = 0.0F;
            vZeroThresh.config.postProcess.fxaa.relativeThreshold = 0.0F;
            vZeroThresh.config.postProcess.fxaa.subpixelQuality = 1.0F;
            const auto flatOff = runSingleHdrPostPipeline(
                dev,
                cmd,
                bindingCache,
                sharedSamplers,
                bloomPass,
                dispPass,
                nullptr,
                nullptr,
                rhi::Format::Rgba8Srgb,
                true,
                16u,
                16u,
                flatHdr,
                vOff);
            const auto flatZero = runSingleHdrPostPipeline(
                dev,
                cmd,
                bindingCache,
                sharedSamplers,
                bloomPass,
                dispPass,
                &fxaaPass,
                nullptr,
                rhi::Format::Rgba8Srgb,
                true,
                16u,
                16u,
                flatHdr,
                vZeroThresh);
            CHECK(flatZero == flatOff);
        }

        REQUIRE(dev.waitIdle().has_value());
        bloomPass.release();
        dispPass.release(dev.binding());
        fxaaPass.release(dev.binding());
        sharedSamplers.release(dev.binding());
        bindingCache.clear(dev.binding());
        harness.closeAndCheckClean();
        return diagOn;
    };

    const auto heapDiag = runFxaaSuite("t132-4-fxaa-heap", rhi::BindingBackendPreference::Auto);
    const auto setDiag =
        runFxaaSuite("t132-4-fxaa-set13", rhi::BindingBackendPreference::DescriptorSet13);
    CHECK(heapDiag == setDiag);
}
