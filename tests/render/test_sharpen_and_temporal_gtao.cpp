#include "RenderGraphTestSupport.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <numbers>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <glm/ext/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>

#include "assets/StaticAssetCache.h"
#include "core/Memory.h"
#include "passes/postprocess/SharpenPass.h"
#include "render/RenderWorld.h"
#include "render/Renderer.h"
#include "render/frame/RenderFrame.h"
#include "render/frame/ViewPreparation.h"
#include "render/graph/RenderGraph.h"
#include "rhi/CommandContext.h"

namespace {

namespace assets = ar::assets;

std::uint16_t floatToHalf(float f) noexcept {
    std::uint32_t bits = 0u;
    std::memcpy(&bits, &f, sizeof(bits));
    const std::uint32_t sign = (bits >> 16u) & 0x8000u;
    const std::uint32_t exp = (bits >> 23u) & 0xFFu;
    const std::uint32_t mant = bits & 0x007FFFFFu;
    if (exp == 0xFFu) {
        if (mant != 0u) {
            return static_cast<std::uint16_t>(sign | 0x7E00u); // NaN
        }
        return static_cast<std::uint16_t>(sign | 0x7C00u); // Inf
    }
    const int unbiased = static_cast<int>(exp) - 127;
    if (unbiased > 15) {
        return static_cast<std::uint16_t>(sign | 0x7BFFu);
    }
    if (unbiased < -14) {
        return static_cast<std::uint16_t>(sign);
    }
    const std::uint32_t hExp = static_cast<std::uint32_t>(unbiased + 15) << 10u;
    const std::uint32_t hMant = mant >> 13u;
    return static_cast<std::uint16_t>(sign | hExp | hMant);
}

float halfToFloat(std::uint16_t h) noexcept {
    const std::uint32_t sign = static_cast<std::uint32_t>(h & 0x8000u) << 16u;
    const std::uint32_t exp = (h >> 10u) & 0x1Fu;
    const std::uint32_t mant = h & 0x03FFu;
    std::uint32_t bits = 0u;
    if (exp == 0u) {
        if (mant != 0u) {
            const float f = static_cast<float>(mant) / 1024.0F * (1.0F / 16384.0F);
            return (sign != 0u) ? -f : f;
        }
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

std::shared_ptr<assets::StaticMesh>
makeQuadMesh(float halfW, float halfH, std::array<float, 4> baseColor) {
    auto mesh = std::make_shared<assets::StaticMesh>();
    mesh->vertices = {
        {-halfW, -halfH, 0.0F, 0.0F, 0.0F},
        {halfW, -halfH, 0.0F, 1.0F, 0.0F},
        {halfW, halfH, 0.0F, 1.0F, 1.0F},
        {-halfW, halfH, 0.0F, 0.0F, 1.0F},
    };
    mesh->indices = {0u, 1u, 2u, 0u, 2u, 3u};
    mesh->normals = {
        {0.0F, 0.0F, 1.0F},
        {0.0F, 0.0F, 1.0F},
        {0.0F, 0.0F, 1.0F},
        {0.0F, 0.0F, 1.0F},
    };
    mesh->width = 2u;
    mesh->height = 2u;
    mesh->rgba.assign(16u, 255u);
    mesh->material.baseColorFactor = baseColor;
    mesh->material.metallicFactor = 0.0F;
    mesh->material.roughnessFactor = 0.9F;
    mesh->material.doubleSided = true;
    return mesh;
}

render::StaticDraw makeDraw(
    std::uint64_t objectId,
    const std::shared_ptr<assets::StaticMesh>& mesh,
    const glm::mat4& model) {
    render::StaticDraw d{};
    d.objectId = objectId;
    d.mesh = mesh;
    std::memcpy(d.modelMatrix.data(), &model, sizeof(d.modelMatrix));
    return d;
}

render::CameraData makeCamera(rhi::Extent2D extent, glm::vec3 pos) {
    render::StaticCamera c{};
    c.position = {pos.x, pos.y, pos.z};
    c.orientation = {0.0F, 0.0F, 0.0F, 1.0F};
    c.verticalFovRadians = 60.0F * std::numbers::pi_v<float> / 180.0F;
    c.nearPlane = 0.1F;
    c.farPlane = 100.0F;
    const auto cam = render::buildCameraData(c, extent);
    REQUIRE(cam.has_value());
    return *cam;
}

std::shared_ptr<render::RenderWorld> makeWorld(
    rhi::Device& dev,
    const std::vector<render::StaticDraw>& draws,
    std::shared_ptr<const render::RenderWorld> previous = {}) {
    render::StaticRenderInput sceneIn{};
    sceneIn.draws = draws;
    auto worldRes = render::RenderWorld::create(dev, sceneIn, std::move(previous));
    REQUIRE(worldRes.has_value());
    return std::move(*worldRes);
}

struct FrameReadback {
    std::vector<std::uint16_t> hdrHalfs;
    std::vector<std::uint16_t> historyHdrHalfs;
    std::vector<std::uint8_t> colorRgba;
    bool ranTaa = false;
    bool ranSharpen = false;
    bool ranGtaoTemporal = false;
};

FrameReadback renderOneFrame(
    rhi::Device& dev,
    render::Renderer& renderer,
    render::RenderWorld& world,
    rhi::ImageHandle outImg,
    rhi::Extent2D extent,
    const render::ViewWorkInput& viewInput,
    bool readHdr = false,
    bool readHistoryHdr = false,
    bool readColor = true,
    std::span<float> readDepth = {}) {
    const std::size_t pixels = std::size_t{extent.width} * extent.height;
    rhi::BufferHandle hdrRb{};
    rhi::BufferHandle histHdrRb{};
    rhi::BufferHandle colorRb{};
    rhi::BufferHandle depthRb{};
    if (!readDepth.empty()) {
        REQUIRE(readDepth.size() == pixels);
        auto b = dev.buffers().create(
            {pixels * 4u, rhi::BufferUsage::TransferDst, rhi::MemoryDomain::GpuToCpu, "DepthRb"});
        REQUIRE(b.has_value());
        depthRb = *b;
    }
    if (readHdr) {
        auto b = dev.buffers().create(
            {pixels * 8u, rhi::BufferUsage::TransferDst, rhi::MemoryDomain::GpuToCpu, "HdrRb"});
        REQUIRE(b.has_value());
        hdrRb = *b;
    }
    if (readHistoryHdr) {
        auto b = dev.buffers().create(
            {pixels * 8u, rhi::BufferUsage::TransferDst, rhi::MemoryDomain::GpuToCpu, "HistHdrRb"});
        REQUIRE(b.has_value());
        histHdrRb = *b;
    }
    if (readColor) {
        auto b = dev.buffers().create(
            {pixels * 4u, rhi::BufferUsage::TransferDst, rhi::MemoryDomain::GpuToCpu, "ColorRb"});
        REQUIRE(b.has_value());
        colorRb = *b;
    }

    auto frame = render::RenderFrame::begin(renderer);
    REQUIRE(frame.has_value());
    REQUIRE(frame->prepareWorld(world, viewInput).has_value());
    auto prepared = frame->prepareView(viewInput);
    REQUIRE(prepared.has_value());

    render::RenderOutputTarget target{};
    target.image = outImg;
    target.format = rhi::Format::Rgba8Unorm;
    target.extent = extent;
    target.finalLayout = rhi::ImageLayout::TransferSrc;
    target.isSrgbFormat = false;

    auto out = frame->appendSceneView(target, *prepared);
    REQUIRE(out.has_value());

    auto& graph = renderer.graph();
    const render::RgBufferSyncState hostRead{rhi::PipelineStage::Host, rhi::AccessFlags::HostRead};
    const auto addCopyPass =
        [&](const char* passName, render::RgTexture srcTex, rhi::BufferHandle dstBuf) {
            const auto dstRg = graph.importBuffer(passName, dev.buffers(), dstBuf, {}, hostRead);
            struct CopyData {
                render::RgTransferTexture src{};
                render::RgTransferBuffer dst{};
            };
            graph.addTransferPass<CopyData>(
                passName,
                [&](render::TransferPassBuilder& b, CopyData& d) {
                    b.markSideEffect();
                    d.src = b.readTexture(srcTex);
                    d.dst = b.writeBuffer(dstRg).token;
                },
                [extent](render::TransferContext& ctx, const CopyData& d) {
                    const rhi::BufferImageCopyRegion region{
                        0u,
                        0u,
                        0u,
                        rhi::ImageAspect::Color,
                        0u,
                        0u,
                        1u,
                        {0, 0, 0},
                        {extent.width, extent.height, 1u}};
                    ctx.copyImageToBuffer(d.src, d.dst, std::span{&region, 1u});
                });
        };

    if (readHdr && out->hdr.valid()) {
        addCopyPass("ReadbackHdr", out->hdr, hdrRb);
    }
    if (readHistoryHdr && out->historyHdr.valid()) {
        addCopyPass("ReadbackHistoryHdr", out->historyHdr, histHdrRb);
    }
    if (readColor && out->color.valid()) {
        addCopyPass("ReadbackColor", out->color, colorRb);
    }

    if (depthRb.valid()) {
        REQUIRE(out->historyDepth.valid());
        addCopyPass("ReadbackDepth", out->historyDepth, depthRb);
    }
    auto sp = frame->submit();
    REQUIRE(sp.has_value());
    REQUIRE(dev.queues().wait(*sp).has_value());

    if (depthRb.valid()) {
        REQUIRE(dev.buffers().invalidate(depthRb).has_value());
        REQUIRE(dev.buffers().read(depthRb, 0u, std::as_writable_bytes(readDepth)).has_value());
        REQUIRE(dev.buffers().destroy(depthRb).has_value());
    }
    FrameReadback rb{};
    rb.ranTaa = out->ranTaaPass;
    rb.ranSharpen = out->ranSharpenPass;
    rb.ranGtaoTemporal = out->ranGtaoTemporalPass;
    if (readHdr && out->hdr.valid()) {
        rb.hdrHalfs.resize(pixels * 4u);
        REQUIRE(dev.buffers().invalidate(hdrRb).has_value());
        REQUIRE(dev.buffers()
                    .read(hdrRb, 0u, std::as_writable_bytes(std::span{rb.hdrHalfs}))
                    .has_value());
    }
    if (readHistoryHdr && out->historyHdr.valid()) {
        rb.historyHdrHalfs.resize(pixels * 4u);
        REQUIRE(dev.buffers().invalidate(histHdrRb).has_value());
        REQUIRE(dev.buffers()
                    .read(histHdrRb, 0u, std::as_writable_bytes(std::span{rb.historyHdrHalfs}))
                    .has_value());
    }
    if (readColor && out->color.valid()) {
        rb.colorRgba.resize(pixels * 4u);
        REQUIRE(dev.buffers().invalidate(colorRb).has_value());
        REQUIRE(dev.buffers()
                    .read(colorRb, 0u, std::as_writable_bytes(std::span{rb.colorRgba}))
                    .has_value());
    }

    if (hdrRb.valid()) {
        static_cast<void>(dev.buffers().destroy(hdrRb));
    }
    if (histHdrRb.valid()) {
        static_cast<void>(dev.buffers().destroy(histHdrRb));
    }
    if (colorRb.valid()) {
        static_cast<void>(dev.buffers().destroy(colorRb));
    }
    return rb;
}

// Standalone SharpenPass micro-harness for controlled synthetic HDR patterns (edge overshoot,
// isolated noise, mid-contrast detail, NaN/Inf/extreme HDR, and odd dimensions).
struct SharpenMicroResult {
    std::vector<float> outRgba;
    std::vector<float> debugRgba;
};

SharpenMicroResult runSharpenMicro(
    rhi::Device& dev,
    rhi::CommandContext& cmd,
    render::SharpenPass& pass,
    render::TransientBindingCache& bindingCache,
    rhi::Extent2D extent,
    std::span<const std::uint16_t> inputHalfs,
    const render::SharpenSettings& settings) {
    const std::size_t pixels = std::size_t{extent.width} * extent.height;
    REQUIRE(inputHalfs.size() == pixels * 4u);

    auto uploadBuf = dev.buffers().create(
        {pixels * 8u, rhi::BufferUsage::TransferSrc, rhi::MemoryDomain::CpuToGpu, "SharpenUpload"});
    REQUIRE(uploadBuf.has_value());
    REQUIRE(dev.buffers().write(*uploadBuf, 0u, std::as_bytes(inputHalfs)).has_value());

    rhi::ImageDesc srcDesc{};
    srcDesc.type = rhi::ImageType::Image2D;
    srcDesc.format = rhi::Format::Rgba16Float;
    srcDesc.width = extent.width;
    srcDesc.height = extent.height;
    srcDesc.usage = rhi::ImageUsage::Sampled | rhi::ImageUsage::TransferDst;
    srcDesc.debugName = "SharpenSrc";
    auto srcImg = dev.images().create(srcDesc);
    REQUIRE(srcImg.has_value());

    auto outRb = dev.buffers().create(
        {pixels * 8u, rhi::BufferUsage::TransferDst, rhi::MemoryDomain::GpuToCpu, "SharpenOutRb"});
    REQUIRE(outRb.has_value());

    const bool wantDebug = settings.debugView != render::SharpenDebugView::None;
    rhi::BufferHandle dbgRb{};
    if (wantDebug) {
        auto b = dev.buffers().create(
            {pixels * 8u,
             rhi::BufferUsage::TransferDst,
             rhi::MemoryDomain::GpuToCpu,
             "SharpenDbgRb"});
        REQUIRE(b.has_value());
        dbgRb = *b;
    }

    REQUIRE(dev.beginFrame().has_value());
    core::FrameLinearArena arena(256u * 1024u);
    render::RenderGraph graph;
    graph.reset(arena);

    const auto srcBufRg = graph.importBuffer(
        "SrcUpload",
        dev.buffers(),
        *uploadBuf,
        render::RgBufferSyncState{rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});
    const auto srcImgRg =
        graph.importTexture("SrcHdr", dev.images(), *srcImg, rhi::ImageLayout::ShaderReadOnly);

    struct UploadData {
        render::RgTransferBuffer src{};
        render::RgTransferTexture dst{};
    };
    graph.addTransferPass<UploadData>(
        "UploadHdr",
        [&](render::TransferPassBuilder& b, UploadData& d) {
            d.src = b.readBuffer(srcBufRg);
            d.dst = b.writeTexture(srcImgRg).token;
        },
        [extent](render::TransferContext& ctx, const UploadData& d) {
            const rhi::BufferImageCopyRegion r{
                0u,
                0u,
                0u,
                rhi::ImageAspect::Color,
                0u,
                0u,
                1u,
                {0, 0, 0},
                {extent.width, extent.height, 1u}};
            ctx.copyBufferToImage(d.src, d.dst, std::span{&r, 1u});
        });

    auto sharpOut = pass.addToGraph(graph, render::SharpenInputs{srcImgRg, extent}, settings);
    REQUIRE(sharpOut.has_value());

    const auto addCopy = [&](const char* name, render::RgTexture srcTex, rhi::BufferHandle dst) {
        const auto dstRg = graph.importBuffer(
            name,
            dev.buffers(),
            dst,
            render::RgBufferSyncState{},
            render::RgBufferSyncState{rhi::PipelineStage::Host, rhi::AccessFlags::HostRead});
        struct CopyData {
            render::RgTransferTexture src{};
            render::RgTransferBuffer dst{};
        };
        graph.addTransferPass<CopyData>(
            name,
            [&](render::TransferPassBuilder& b, CopyData& d) {
                b.markSideEffect();
                d.src = b.readTexture(srcTex);
                d.dst = b.writeBuffer(dstRg).token;
            },
            [extent](render::TransferContext& ctx, const CopyData& d) {
                const rhi::BufferImageCopyRegion r{
                    0u,
                    0u,
                    0u,
                    rhi::ImageAspect::Color,
                    0u,
                    0u,
                    1u,
                    {0, 0, 0},
                    {extent.width, extent.height, 1u}};
                ctx.copyImageToBuffer(d.src, d.dst, std::span{&r, 1u});
            });
    };
    addCopy("CopyOut", sharpOut->sharpenedHdr, *outRb);
    if (wantDebug && sharpOut->debugVis.valid()) {
        addCopy("CopyDbg", sharpOut->debugVis, dbgRb);
    }

    auto compiled = graph.compile();
    REQUIRE(compiled.has_value());
    auto sp = graph.executeAndSubmit(dev, cmd, bindingCache);
    REQUIRE(sp.has_value());
    dev.endFrame(*sp);
    REQUIRE(dev.queues().wait(*sp).has_value());
    graph.clear();

    std::vector<std::uint16_t> outHalfs(pixels * 4u);
    REQUIRE(dev.buffers().invalidate(*outRb).has_value());
    REQUIRE(
        dev.buffers().read(*outRb, 0u, std::as_writable_bytes(std::span{outHalfs})).has_value());
    SharpenMicroResult res{};
    res.outRgba.resize(pixels * 4u);
    for (std::size_t i = 0u; i < outHalfs.size(); ++i) {
        res.outRgba[i] = halfToFloat(outHalfs[i]);
    }
    if (wantDebug) {
        std::vector<std::uint16_t> dbgHalfs(pixels * 4u);
        REQUIRE(dev.buffers().invalidate(dbgRb).has_value());
        REQUIRE(
            dev.buffers().read(dbgRb, 0u, std::as_writable_bytes(std::span{dbgHalfs})).has_value());
        res.debugRgba.resize(pixels * 4u);
        for (std::size_t i = 0u; i < dbgHalfs.size(); ++i) {
            res.debugRgba[i] = halfToFloat(dbgHalfs[i]);
        }
    }

    if (dbgRb.valid()) {
        static_cast<void>(dev.buffers().destroy(dbgRb));
    }
    static_cast<void>(dev.buffers().destroy(*outRb));
    static_cast<void>(dev.images().destroy(*srcImg));
    static_cast<void>(dev.buffers().destroy(*uploadBuf));
    return res;
}

} // namespace

TEST_CASE(
    "TA-09 Adaptive Sharpen and TA-10 Temporal GTAO numerical, isolation, and dual-backend parity",
    "[render-sharpen-and-temporal-gtao]") {
    const fs::path shaderDir(AR_TEST_SHADER_DIR);
    REQUIRE(fs::exists(shaderDir));

    // 1. TA-09 Synthetic SharpenPass verification (UnsharpMask vs CAS vs RCAS, HDR/NaN safety,
    //    odd dimensions, debug views, and Heap 1.4 vs Set 1.3 parity).
    std::vector<float> setCasEdge;
    std::vector<float> heapCasEdge;

    for (const auto backend :
         {rhi::BindingBackendPreference::DescriptorSet13, rhi::BindingBackendPreference::Auto}) {
        const bool isAuto = (backend == rhi::BindingBackendPreference::Auto);
        auto harness = RgGpuHarness::open(isAuto ? "ta09-micro-auto" : "ta09-micro-set", backend);
        auto& dev = *harness.device;
        const bool isHeap = (dev.binding().backend() == rhi::BindingBackend::DescriptorHeap14);

        render::PassPrepareContext prepCtx(dev);
        REQUIRE(prepCtx.shaders().loadManifest(shaderDir).has_value());
        render::SharpenPass sharpenPass;
        REQUIRE(sharpenPass.prepare(prepCtx).has_value());
        REQUIRE(sharpenPass.support().supported);

        auto cmd = dev.createCommandContext();
        REQUIRE(cmd.has_value());
        render::TransientBindingCache cache;

        // 1a. High-contrast step edge (left=0.02, right=1.50): CAS & RCAS must suppress ringing
        //     far better than UnsharpMask.
        constexpr rhi::Extent2D kEdgeExt{32u, 16u};
        std::vector<std::uint16_t> edgeInput(std::size_t{kEdgeExt.width} * kEdgeExt.height * 4u);
        for (std::uint32_t y = 0u; y < kEdgeExt.height; ++y) {
            for (std::uint32_t x = 0u; x < kEdgeExt.width; ++x) {
                const float v = (x < 16u) ? 0.02F : 1.50F;
                const std::size_t idx = (std::size_t{y} * kEdgeExt.width + x) * 4u;
                edgeInput[idx + 0u] = floatToHalf(v);
                edgeInput[idx + 1u] = floatToHalf(v);
                edgeInput[idx + 2u] = floatToHalf(v);
                edgeInput[idx + 3u] = floatToHalf(1.0F);
            }
        }
        const auto resUnsharp = runSharpenMicro(
            dev,
            **cmd,
            sharpenPass,
            cache,
            kEdgeExt,
            edgeInput,
            render::SharpenSettings{.mode = render::SharpenMode::UnsharpMask, .strength = 0.85F});
        const auto resCas = runSharpenMicro(
            dev,
            **cmd,
            sharpenPass,
            cache,
            kEdgeExt,
            edgeInput,
            render::SharpenSettings{
                .mode = render::SharpenMode::Cas,
                .strength = 0.85F,
                .debugView = render::SharpenDebugView::SharpenDelta});
        const auto resRcas = runSharpenMicro(
            dev,
            **cmd,
            sharpenPass,
            cache,
            kEdgeExt,
            edgeInput,
            render::SharpenSettings{
                .mode = render::SharpenMode::Rcas,
                .strength = 0.85F,
                .debugView = render::SharpenDebugView::LocalContrastAmp});

        const std::size_t rightEdgePx = (std::size_t{8u} * kEdgeExt.width + 16u) * 4u;
        const float unsharpOvershoot = resUnsharp.outRgba[rightEdgePx] - 1.50F;
        const float casOvershoot = resCas.outRgba[rightEdgePx] - 1.50F;
        const float rcasOvershoot = resRcas.outRgba[rightEdgePx] - 1.50F;
        INFO(
            "Step edge overshoot: unsharp=" << unsharpOvershoot << " cas=" << casOvershoot
                                            << " rcas=" << rcasOvershoot);
        CHECK(unsharpOvershoot > 0.05F);
        CHECK(casOvershoot < unsharpOvershoot * 0.5F);
        CHECK(rcasOvershoot < unsharpOvershoot * 0.5F);
        CHECK(std::isfinite(resCas.debugRgba[rightEdgePx]));
        CHECK(resCas.debugRgba[rightEdgePx] > 0.01F);
        CHECK(std::isfinite(resRcas.debugRgba[rightEdgePx]));

        if (!isAuto) {
            setCasEdge = resCas.outRgba;
        } else if (isHeap) {
            heapCasEdge = resCas.outRgba;
        }

        // 1b. Single-pixel noise impulse (0.25 background, 0.95 spike at (16, 8)): RCAS damps
        //     isolated impulse noise relative to UnsharpMask.
        std::vector<std::uint16_t> noiseInput(std::size_t{kEdgeExt.width} * kEdgeExt.height * 4u);
        for (std::uint32_t y = 0u; y < kEdgeExt.height; ++y) {
            for (std::uint32_t x = 0u; x < kEdgeExt.width; ++x) {
                const float v = (x == 16u && y == 8u) ? 0.95F : 0.25F;
                const std::size_t idx = (std::size_t{y} * kEdgeExt.width + x) * 4u;
                noiseInput[idx + 0u] = floatToHalf(v);
                noiseInput[idx + 1u] = floatToHalf(v);
                noiseInput[idx + 2u] = floatToHalf(v);
                noiseInput[idx + 3u] = floatToHalf(1.0F);
            }
        }
        const auto noiseUnsharp = runSharpenMicro(
            dev,
            **cmd,
            sharpenPass,
            cache,
            kEdgeExt,
            noiseInput,
            render::SharpenSettings{.mode = render::SharpenMode::UnsharpMask, .strength = 0.85F});
        const auto noiseRcas = runSharpenMicro(
            dev,
            **cmd,
            sharpenPass,
            cache,
            kEdgeExt,
            noiseInput,
            render::SharpenSettings{.mode = render::SharpenMode::Rcas, .strength = 0.85F});
        CHECK(noiseRcas.outRgba[rightEdgePx] < noiseUnsharp.outRgba[rightEdgePx]);

        // 1c. Mid-contrast detail recovery (0.30 / 0.45 alternating stripes): CAS increases local
        //     gradient without clipping.
        std::vector<std::uint16_t> detailInput(std::size_t{kEdgeExt.width} * kEdgeExt.height * 4u);
        for (std::uint32_t y = 0u; y < kEdgeExt.height; ++y) {
            for (std::uint32_t x = 0u; x < kEdgeExt.width; ++x) {
                const float v = ((x / 2u) % 2u == 0u) ? 0.30F : 0.45F;
                const std::size_t idx = (std::size_t{y} * kEdgeExt.width + x) * 4u;
                detailInput[idx + 0u] = floatToHalf(v);
                detailInput[idx + 1u] = floatToHalf(v);
                detailInput[idx + 2u] = floatToHalf(v);
                detailInput[idx + 3u] = floatToHalf(1.0F);
            }
        }
        const auto detailCas = runSharpenMicro(
            dev,
            **cmd,
            sharpenPass,
            cache,
            kEdgeExt,
            detailInput,
            render::SharpenSettings{.mode = render::SharpenMode::Cas, .strength = 0.65F});
        const std::size_t pLo = (std::size_t{8u} * kEdgeExt.width + 13u) * 4u;
        const std::size_t pHi = (std::size_t{8u} * kEdgeExt.width + 14u) * 4u;
        const float outContrast = detailCas.outRgba[pHi] - detailCas.outRgba[pLo];
        CHECK(outContrast > 0.15F + 1e-3F);

        // Flat HDR channels have no detail to sharpen, including at the FP16 ceiling.
        const std::vector<std::uint16_t> flat{
            floatToHalf(32768.0F), floatToHalf(65504.0F), floatToHalf(2.0F), floatToHalf(1.0F)};
        for (auto mode :
             {render::SharpenMode::UnsharpMask,
              render::SharpenMode::Cas,
              render::SharpenMode::Rcas}) {
            const auto result = runSharpenMicro(
                dev,
                **cmd,
                sharpenPass,
                cache,
                {1u, 1u},
                flat,
                render::SharpenSettings{.mode = mode, .strength = 0.85F});
            CHECK(result.outRgba[0] == 32768.0F);
            CHECK(result.outRgba[1] == 65504.0F);
            CHECK(result.outRgba[2] == 2.0F);
        }

        // 1d. Extreme HDR (>100 nit) + NaN + Inf + odd dimensions (17x9 & 1x1).
        for (const rhi::Extent2D oddExt : {rhi::Extent2D{17u, 9u}, rhi::Extent2D{1u, 1u}}) {
            std::vector<std::uint16_t> extreme(std::size_t{oddExt.width} * oddExt.height * 4u);
            for (std::size_t i = 0u; i < std::size_t{oddExt.width} * oddExt.height; ++i) {
                float v = 120.0F;
                if (i == 0u && oddExt.width > 1u) {
                    v = std::numeric_limits<float>::quiet_NaN();
                } else if (i == 1u && oddExt.width > 1u) {
                    v = std::numeric_limits<float>::infinity();
                } else if (i % 3u == 0u) {
                    v = 0.0F;
                }
                extreme[i * 4u + 0u] = floatToHalf(v);
                extreme[i * 4u + 1u] = floatToHalf(v);
                extreme[i * 4u + 2u] = floatToHalf(v);
                extreme[i * 4u + 3u] = floatToHalf(1.0F);
            }
            const auto outExt = runSharpenMicro(
                dev,
                **cmd,
                sharpenPass,
                cache,
                oddExt,
                extreme,
                render::SharpenSettings{.mode = render::SharpenMode::Rcas, .strength = 0.8F});
            for (float f : outExt.outRgba) {
                CHECK(std::isfinite(f));
                CHECK(f >= 0.0F);
            }
        }

        cache.clear(dev.binding());
        sharpenPass.release();
        cmd->reset();
        harness.closeAndVerifyClean();
    }

    if (!heapCasEdge.empty()) {
        REQUIRE(setCasEdge.size() == heapCasEdge.size());
        float maxDiff = 0.0F;
        for (std::size_t i = 0u; i < setCasEdge.size(); ++i) {
            maxDiff = (std::max)(maxDiff, std::abs(setCasEdge[i] - heapCasEdge[i]));
        }
        CHECK(maxDiff <= 1e-4F);
    }

    // 2. Full Renderer pipeline tests:
    std::vector<std::uint8_t> setTemporalAoQuad;
    std::vector<std::uint8_t> heapTemporalAoQuad;

    for (const auto backend :
         {rhi::BindingBackendPreference::DescriptorSet13, rhi::BindingBackendPreference::Auto}) {
        const bool isAuto = (backend == rhi::BindingBackendPreference::Auto);
        auto harness =
            RgGpuHarness::open(isAuto ? "ta10-pipeline-auto" : "ta10-pipeline-set", backend);
        auto& dev = *harness.device;
        const bool isHeap = (dev.binding().backend() == rhi::BindingBackend::DescriptorHeap14);

        auto rendererRes = render::Renderer::create(dev, shaderDir);
        REQUIRE(rendererRes.has_value());
        auto& renderer = **rendererRes;
        REQUIRE(renderer.prepareOutput(rhi::Format::Rgba8Unorm).has_value());
        REQUIRE(renderer.taaSupport().supported);
        REQUIRE(renderer.sharpenSupport().supported);
        REQUIRE(renderer.gtaoTemporalSupport().supported);

        constexpr rhi::Extent2D kExt{64u, 64u};
        rhi::ImageDesc outDesc{};
        outDesc.type = rhi::ImageType::Image2D;
        outDesc.format = rhi::Format::Rgba8Unorm;
        outDesc.width = kExt.width;
        outDesc.height = kExt.height;
        outDesc.usage = rhi::ImageUsage::ColorAttachment | rhi::ImageUsage::TransferSrc |
                        rhi::ImageUsage::Sampled;
        auto outImg = dev.images().create(outDesc);
        REQUIRE(outImg.has_value());

        auto wallMesh = makeQuadMesh(4.0F, 4.0F, {0.75F, 0.75F, 0.75F, 1.0F});
        auto occluderMesh = makeQuadMesh(0.7F, 0.7F, {0.35F, 0.45F, 0.65F, 1.0F});
        const glm::mat4 backWall = glm::translate(glm::mat4(1.0F), glm::vec3(0.0F, 0.0F, -4.0F));
        const glm::mat4 floorWall =
            glm::translate(glm::mat4(1.0F), glm::vec3(0.0F, -1.5F, -2.5F)) *
            glm::rotate(glm::mat4(1.0F), -std::numbers::pi_v<float> * 0.5F, glm::vec3(1, 0, 0));
        const glm::mat4 fgCenter = glm::translate(glm::mat4(1.0F), glm::vec3(0.0F, 0.0F, -2.0F));
        const glm::mat4 fgMovedAway = glm::translate(glm::mat4(1.0F), glm::vec3(3.2F, 0.0F, -2.0F));

        auto worldWithFg = makeWorld(
            dev,
            {makeDraw(10u, wallMesh, backWall),
             makeDraw(11u, wallMesh, floorWall),
             makeDraw(12u, occluderMesh, fgCenter)});
        auto worldMovedFg = makeWorld(
            dev,
            {makeDraw(10u, wallMesh, backWall),
             makeDraw(11u, wallMesh, floorWall),
             makeDraw(12u, occluderMesh, fgMovedAway)},
            worldWithFg);

        const render::CameraData cam0 = makeCamera(kExt, {0.0F, 0.0F, 0.5F});
        const auto makeBaseView = [&](render::ViewHistoryKey key,
                                      const render::PostProcessSettings& pp) {
            render::ViewWorkInput vi{};
            vi.viewId = key.viewId;
            vi.historyKey = key;
            vi.sceneGeneration = 1u;
            vi.camera = cam0;
            vi.renderExtent = kExt;
            vi.useGpuCull = false;
            vi.shadowsPipelineEnabled = false;
            vi.indirectCapacity = 32u;
            vi.exposureEV = 0.0F;
            vi.postProcess = pp;
            return vi;
        };

        // 2a. TA-09 Non-Feedback Contract: TAA NextHistoryHdr MUST be bit-exact identical whether
        //     Sharpen is Off or CAS (0.8), while displayed HDR is sharpened.
        {
            const render::ViewHistoryKey kNoSharp{101u, 1u};
            const render::ViewHistoryKey kWithSharp{102u, 1u};
            render::PostProcessSettings ppNo{};
            ppNo.aaMode = render::AntiAliasingMode::Taa;
            ppNo.sharpen.mode = render::SharpenMode::Off;
            render::PostProcessSettings ppSharp = ppNo;
            ppSharp.sharpen.mode = render::SharpenMode::Cas;
            ppSharp.sharpen.strength = 0.85F;

            FrameReadback rbNo{}, rbSharp{};
            for (int f = 0; f < 3; ++f) {
                rbNo = renderOneFrame(
                    dev,
                    renderer,
                    *worldWithFg,
                    *outImg,
                    kExt,
                    makeBaseView(kNoSharp, ppNo),
                    true,
                    true,
                    false);
                rbSharp = renderOneFrame(
                    dev,
                    renderer,
                    *worldWithFg,
                    *outImg,
                    kExt,
                    makeBaseView(kWithSharp, ppSharp),
                    true,
                    true,
                    false);
            }
            CHECK(rbNo.ranTaa);
            CHECK_FALSE(rbNo.ranSharpen);
            CHECK(rbSharp.ranTaa);
            CHECK(rbSharp.ranSharpen);
            REQUIRE(rbNo.historyHdrHalfs.size() == rbSharp.historyHdrHalfs.size());
            // TAA NextHistoryHdr MUST be bit-exact identical (zero sharpen feedback!).
            CHECK(rbNo.historyHdrHalfs == rbSharp.historyHdrHalfs);
            // Display-branch HDR MUST differ because CAS sharpened the occluder silhouette.
            CHECK(rbNo.hdrHalfs != rbSharp.hdrHalfs);

            renderer.destroyViewHistory(kNoSharp);
            renderer.destroyViewHistory(kWithSharp);
        }

        // 2b. AO-05 24-phase sampling baseline bit-exactness, progression, pause & fixed phase.
        {
            const render::ViewHistoryKey kAo05{201u, 1u};
            render::PostProcessSettings ppBase{};
            ppBase.gtao.enabled = true;
            ppBase.gtao.strength = 1.5F;
            ppBase.gtao.debugView = render::GtaoDebugView::RawAo;
            ppBase.gtao.temporalSampling = false;
            const auto base0 = renderOneFrame(
                dev, renderer, *worldWithFg, *outImg, kExt, makeBaseView(kAo05, ppBase));
            const auto base1 = renderOneFrame(
                dev, renderer, *worldWithFg, *outImg, kExt, makeBaseView(kAo05, ppBase));
            CHECK(base0.colorRgba == base1.colorRgba);
            // AO-05 disabled allocates zero GPU history VRAM.
            CHECK(renderer.viewHistoryStats(kAo05).estimatedVramBytes == 0u);

            // AO-05 enabled without temporal accumulation: phase advances 0->1->2, 0 B GPU VRAM!
            render::PostProcessSettings ppPhase = ppBase;
            ppPhase.gtao.temporalSampling = true;
            const auto ph0 = renderOneFrame(
                dev, renderer, *worldWithFg, *outImg, kExt, makeBaseView(kAo05, ppPhase));
            CHECK(renderer.viewHistoryStats(kAo05).nextAoPhase == 1u);
            CHECK(renderer.viewHistoryStats(kAo05).estimatedVramBytes == 0u);
            const auto ph1 = renderOneFrame(
                dev, renderer, *worldWithFg, *outImg, kExt, makeBaseView(kAo05, ppPhase));
            CHECK(renderer.viewHistoryStats(kAo05).nextAoPhase == 2u);
            CHECK(ph0.colorRgba != ph1.colorRgba);

            // Complete the sequence and verify the next first sample, not just the counter.
            for (std::uint32_t phase = 2u; phase < 24u; ++phase) {
                static_cast<void>(renderOneFrame(
                    dev, renderer, *worldWithFg, *outImg, kExt, makeBaseView(kAo05, ppPhase)));
                CHECK(renderer.viewHistoryStats(kAo05).nextAoPhase == (phase + 1u) % 24u);
            }
            const auto repeat = renderOneFrame(
                dev, renderer, *worldWithFg, *outImg, kExt, makeBaseView(kAo05, ppPhase));
            CHECK(repeat.colorRgba == ph0.colorRgba);

            // A cut while paused must keep phase zero until playback resumes.
            ppPhase.gtao.temporalPhasePaused = true;
            auto cut = makeBaseView(kAo05, ppPhase);
            cut.cameraCut = true;
            const auto paused = renderOneFrame(dev, renderer, *worldWithFg, *outImg, kExt, cut);
            CHECK(paused.colorRgba == ph0.colorRgba);
            CHECK(renderer.viewHistoryStats(kAo05).nextAoPhase == 0u);
            const auto held = renderOneFrame(
                dev, renderer, *worldWithFg, *outImg, kExt, makeBaseView(kAo05, ppPhase));
            CHECK(std::ranges::equal(held.colorRgba, paused.colorRgba));

            ppPhase.gtao.fixedTemporalPhase = 7u;
            const auto fix0 = renderOneFrame(
                dev, renderer, *worldWithFg, *outImg, kExt, makeBaseView(kAo05, ppPhase));
            const auto fix1 = renderOneFrame(
                dev, renderer, *worldWithFg, *outImg, kExt, makeBaseView(kAo05, ppPhase));
            CHECK(fix0.colorRgba == fix1.colorRgba);
            renderer.destroyViewHistory(kAo05);
        }

        // 2c. Independent HistoryImagePool VRAM isolation & independent consumer invalidation.
        {
            const render::ViewHistoryKey kIso{301u, 1u};
            // Case 1: Temporal GTAO + TAA Off -> 0 B Color History, >0 B Depth + AO History.
            render::PostProcessSettings ppAoOnly{};
            ppAoOnly.aaMode = render::AntiAliasingMode::Off;
            ppAoOnly.gtao.enabled = true;
            ppAoOnly.gtao.temporalEnabled = true;
            const auto r1 = renderOneFrame(
                dev, renderer, *worldWithFg, *outImg, kExt, makeBaseView(kIso, ppAoOnly));
            CHECK_FALSE(r1.ranTaa);
            CHECK(r1.ranGtaoTemporal);
            const auto stAoOnly = renderer.viewHistoryStats(kIso);
            CHECK(stAoOnly.colorHistoryVramBytes == 0u);
            CHECK(stAoOnly.depthHistoryVramBytes == std::uint64_t{kExt.width} * kExt.height * 4u);
            CHECK(stAoOnly.aoHistoryVramBytes == std::uint64_t{kExt.width} * kExt.height * 1u);
            CHECK(stAoOnly.hasReadableAoHistory);
            CHECK_FALSE(stAoOnly.hasReadableColorHistory);
            CHECK(stAoOnly.aoHistoryAge == 1u);

            // Case 2: Turn TAA On while keeping Temporal GTAO On -> AO history MUST NOT reset!
            render::PostProcessSettings ppBoth = ppAoOnly;
            ppBoth.aaMode = render::AntiAliasingMode::Taa;
            const auto r2 = renderOneFrame(
                dev, renderer, *worldWithFg, *outImg, kExt, makeBaseView(kIso, ppBoth));
            CHECK(r2.ranTaa);
            CHECK(r2.ranGtaoTemporal);
            const auto stBoth = renderer.viewHistoryStats(kIso);
            CHECK(stBoth.colorHistoryVramBytes > 0u);
            CHECK(stBoth.depthHistoryVramBytes > 0u);
            CHECK(stBoth.aoHistoryVramBytes > 0u);
            CHECK(stBoth.aoHistoryAge == 2u);
            CHECK(stBoth.aoLastResetReason == render::HistoryResetReason::None);
            CHECK(stBoth.lastResetReason == render::HistoryResetReason::AaModeChanged);

            // Case 3: Turn Temporal GTAO Off while keeping TAA On -> AO pool retired (0 B),
            //         Color history MUST continue seamlessly (historyAge == 2, reset == None)!
            render::PostProcessSettings ppTaaOnly = ppBoth;
            ppTaaOnly.gtao.temporalEnabled = false;
            ppTaaOnly.gtao.temporalSampling = false;
            static_cast<void>(renderOneFrame(
                dev, renderer, *worldWithFg, *outImg, kExt, makeBaseView(kIso, ppTaaOnly)));
            const auto stTaaOnly = renderer.viewHistoryStats(kIso);
            CHECK(stTaaOnly.aoHistoryVramBytes == 0u);
            CHECK(stTaaOnly.colorHistoryVramBytes > 0u);
            CHECK(stTaaOnly.depthHistoryVramBytes > 0u);
            CHECK(stTaaOnly.historyAge == 2u);
            CHECK(stTaaOnly.lastResetReason == render::HistoryResetReason::None);

            // Case 4 (DSH suggestion #1): TAA + TemporalDebugView::MotionDirection -> Final resets
            //         Color History cleanly via AaModeChanged instead of reading raw jittered HDR.
            render::PostProcessSettings ppDbgMotion = ppTaaOnly;
            ppDbgMotion.temporal.debugView = render::TemporalDebugView::MotionDirection;
            static_cast<void>(renderOneFrame(
                dev, renderer, *worldWithFg, *outImg, kExt, makeBaseView(kIso, ppDbgMotion)));
            static_cast<void>(renderOneFrame(
                dev, renderer, *worldWithFg, *outImg, kExt, makeBaseView(kIso, ppTaaOnly)));
            const auto stAfterDbg = renderer.viewHistoryStats(kIso);
            CHECK(stAfterDbg.lastResetReason == render::HistoryResetReason::AaModeChanged);
            CHECK(stAfterDbg.historyAge == 1u);

            // Case 5: Both Off retires all pools cleanly to 0 B.
            render::PostProcessSettings ppOff{};
            static_cast<void>(renderOneFrame(
                dev, renderer, *worldWithFg, *outImg, kExt, makeBaseView(kIso, ppOff)));
            CHECK(renderer.viewHistoryStats(kIso).estimatedVramBytes == 0u);
            renderer.destroyViewHistory(kIso);
        }

        // 2d. Four quadrants + Disocclusion Rejection + CancelFrame + Multi-View + 32/18/16
        // budgets.
        {
            const render::ViewHistoryKey kDisocc{401u, 1u};
            const render::ViewHistoryKey kPeer{402u, 1u};
            render::PostProcessSettings ppTemp{};
            ppTemp.aaMode = render::AntiAliasingMode::Taa;
            ppTemp.gtao.enabled = true;
            ppTemp.gtao.strength = 1.6F;
            ppTemp.gtao.depthMips = true;
            ppTemp.gtao.temporalEnabled = true;

            // A matching wall one texel to the right must not authorize the foreground AO.
            for (auto aa : {render::AntiAliasingMode::Off, render::AntiAliasingMode::Taa}) {
                auto edgeSettings = ppTemp;
                edgeSettings.aaMode = aa;
                edgeSettings.gtao.debugView = render::GtaoDebugView::RejectReason;
                const auto id = aa == render::AntiAliasingMode::Off ? 411u : 412u;
                const auto vi = makeBaseView({id, 1u}, edgeSettings);
                std::vector<float> z(kExt.width * kExt.height);
                const auto first = renderOneFrame(
                    dev, renderer, *worldWithFg, *outImg, kExt, vi, false, false, false, z);
                REQUIRE(first.ranGtaoTemporal);
                const auto row = kExt.width * (kExt.height / 2u);
                auto x = kExt.width / 2u;
                REQUIRE(z[row + x] > 2.0F);
                REQUIRE(z[row + x] < 3.0F);
                while (x + 1u < kExt.width && z[row + x + 1u] < 3.0F) {
                    ++x;
                }
                REQUIRE(x + 1u < kExt.width);
                const auto after = renderOneFrame(dev, renderer, *worldMovedFg, *outImg, kExt, vi);
                const auto i = (row + x) * 4u;
                CHECK(after.colorRgba[i] > after.colorRgba[i + 1u] + 60u);
                CHECK(after.colorRgba[i + 5u] > after.colorRgba[i + 4u] + 60u);
            }

            // Previous Halton phase 7 shifts geometry left 7/16 px. At the first
            // wall pixel, AO phase 6 (+3/8 px) must fetch the old occluder.
            // TAA instead moves the camera by -1/4 wall pixel and keeps HDR on
            // the fixed grid. Only its depth lookup crosses the silhouette.
            for (bool checkAo : {true, false}) {
                CAPTURE(checkAo);
                auto pp = ppTemp;
                pp.temporal.fixedJitterPhase = 7u;
                pp.taa.velocityDilation = render::TaaVelocityDilation::Center;
                if (checkAo) {
                    pp.gtao.debugView = render::GtaoDebugView::RejectReason;
                } else {
                    pp.taa.debugView = render::TaaDebugView::DisocclusionMask;
                }
                auto vi = makeBaseView({checkAo ? 421u : 422u, 1u}, pp);
                std::vector<float> z(kExt.width * kExt.height);
                const auto first = renderOneFrame(
                    dev, renderer, *worldWithFg, *outImg, kExt, vi, false, false, false, z);
                REQUIRE(first.ranGtaoTemporal);
                const auto row = kExt.width * (kExt.height / 2u);
                auto x = kExt.width / 2u;
                REQUIRE(z[row + x] < 3.F);
                while (x < kExt.width && z[row + x] < 3.F) {
                    ++x;
                }
                REQUIRE(x + 1u < kExt.width);
                REQUIRE(z[row + x] > 4.F);
                vi.postProcess.temporal.fixedJitterPhase = 6u;
                if (!checkAo) {
                    const float dx = -0.5F * z[row + x] / (cam0.proj[0][0] * float(kExt.width));
                    vi.camera = makeCamera(kExt, {dx, 0.F, 0.5F});
                }
                const auto after = renderOneFrame(dev, renderer, *worldMovedFg, *outImg, kExt, vi);
                const auto i = (row + x) * 4u;
                CHECK(after.colorRgba[i] > after.colorRgba[i + 1u] + 60u);
                CHECK(after.colorRgba[i + 4u] < 140u);
            }

            // Warm up 3 frames with foreground occluder at center.
            for (int f = 0; f < 3; ++f) {
                static_cast<void>(renderOneFrame(
                    dev, renderer, *worldWithFg, *outImg, kExt, makeBaseView(kDisocc, ppTemp)));
            }
            CHECK(renderer.viewHistoryStats(kDisocc).aoHistoryAge == 3u);

            // Cancel a frame mid-recording: must preserve prior aoHistoryAge == 3!
            {
                auto canceled = render::RenderFrame::begin(renderer);
                REQUIRE(canceled.has_value());
                const auto vi = makeBaseView(kDisocc, ppTemp);
                REQUIRE(canceled->prepareWorld(*worldWithFg, vi).has_value());
                auto prep = canceled->prepareView(vi);
                REQUIRE(prep.has_value());
                canceled->cancel();
            }
            CHECK(renderer.viewHistoryStats(kDisocc).aoHistoryAge == 3u);

            // Move foreground occluder away and inspect RejectReason at newly exposed center pixel.
            render::PostProcessSettings ppRej = ppTemp;
            ppRej.gtao.debugView = render::GtaoDebugView::RejectReason;
            const auto rejRb = renderOneFrame(
                dev, renderer, *worldMovedFg, *outImg, kExt, makeBaseView(kDisocc, ppRej));
            const std::size_t centerIdx =
                (std::size_t{kExt.height / 2u} * kExt.width + (kExt.width / 2u)) * 4u;
            // Disocclusion encodes red/orange (R strongly dominates G & B).
            CHECK(rejRb.colorRgba[centerIdx + 0u] > rejRb.colorRgba[centerIdx + 1u] + 60u);

            // Inspect TemporalAo & HistoryWeight debug views + multi-view isolation.
            for (const auto dbg :
                 {render::GtaoDebugView::TemporalAo, render::GtaoDebugView::HistoryWeight}) {
                render::PostProcessSettings ppVis = ppTemp;
                ppVis.gtao.debugView = dbg;
                const auto visRb = renderOneFrame(
                    dev, renderer, *worldMovedFg, *outImg, kExt, makeBaseView(kDisocc, ppVis));
                CHECK_FALSE(visRb.colorRgba.empty());
            }

            // Peer view starts fresh independently without affecting kDisocc.
            const std::uint64_t disoccAgeBefore = renderer.viewHistoryStats(kDisocc).aoHistoryAge;
            static_cast<void>(renderOneFrame(
                dev, renderer, *worldWithFg, *outImg, kExt, makeBaseView(kPeer, ppTemp)));
            CHECK(renderer.viewHistoryStats(kPeer).aoHistoryAge == 1u);
            CHECK(renderer.viewHistoryStats(kDisocc).aoHistoryAge == disoccAgeBefore);

            // Exercise all 3 sample budgets (32 / 18 / 16) + capture steady frame for Heap vs Set.
            for (const auto samp :
                 {render::GtaoSampling::Baseline32,
                  render::GtaoSampling::Balanced18,
                  render::GtaoSampling::Radial16}) {
                render::PostProcessSettings ppSamp = ppTemp;
                ppSamp.gtao.sampling = samp;
                const auto rb = renderOneFrame(
                    dev, renderer, *worldWithFg, *outImg, kExt, makeBaseView(kPeer, ppSamp));
                CHECK(rb.ranGtaoTemporal);
                if (samp == render::GtaoSampling::Radial16) {
                    if (!isAuto) {
                        setTemporalAoQuad = rb.colorRgba;
                    } else if (isHeap) {
                        heapTemporalAoQuad = rb.colorRgba;
                    }
                }
            }

            renderer.destroyViewHistory(kDisocc);
            renderer.destroyViewHistory(kPeer);
        }

        worldMovedFg.reset();
        worldWithFg.reset();
        static_cast<void>(dev.images().destroy(*outImg));
        REQUIRE(renderer.close().has_value());
        rendererRes->reset();
        harness.closeAndVerifyClean();
    }

    if (!heapTemporalAoQuad.empty()) {
        REQUIRE(setTemporalAoQuad.size() == heapTemporalAoQuad.size());
        int maxDiff = 0;
        for (std::size_t i = 0u; i < setTemporalAoQuad.size(); ++i) {
            maxDiff = (std::max)(maxDiff,
                                 std::abs(
                                     static_cast<int>(setTemporalAoQuad[i]) -
                                     static_cast<int>(heapTemporalAoQuad[i])));
        }
        INFO("Temporal GTAO + TAA Heap vs Set max channel diff=" << maxDiff);
        CHECK(maxDiff <= 2);
    }
}
