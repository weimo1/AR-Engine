#include "RenderGraphTestSupport.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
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

#include "RenderTestHooks.h"
#include "assets/StaticAssetCache.h"
#include "render/RenderWorld.h"
#include "render/Renderer.h"
#include "render/frame/RenderFrame.h"
#include "render/frame/TemporalCamera.h"
#include "render/frame/ViewPreparation.h"

namespace {

namespace assets = ar::assets;
namespace fs = std::filesystem;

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

std::shared_ptr<assets::StaticMesh> makeColoredQuadMesh(
    float halfW,
    float halfH,
    std::array<float, 4> baseColor,
    std::array<float, 3> emissive = {0.F, 0.F, 0.F},
    assets::AlphaMode alphaMode = assets::AlphaMode::Opaque) {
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
    mesh->material.emissiveFactor = emissive;
    mesh->material.metallicFactor = 0.0F;
    mesh->material.roughnessFactor = 1.0F;
    mesh->material.alphaMode = alphaMode;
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

render::CameraData makeCameraData(
    rhi::Extent2D extent, glm::vec3 pos, glm::quat rot = glm::quat(1.0F, 0.0F, 0.0F, 0.0F)) {
    render::StaticCamera c{};
    c.position = {pos.x, pos.y, pos.z};
    c.orientation = {rot.x, rot.y, rot.z, rot.w};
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

struct TaaFrameReadback {
    std::vector<std::uint16_t> hdrHalfs;
    std::vector<std::uint8_t> colorRgba;
    bool ranTaa = false;
    bool wroteHistory = false;
};

TaaFrameReadback renderTaaFrame(
    rhi::Device& dev,
    render::Renderer& renderer,
    render::RenderWorld& world,
    rhi::ImageHandle outImg,
    rhi::Extent2D extent,
    const render::ViewWorkInput& viewInput,
    bool readHdr = true,
    bool readColor = true,
    std::span<float> referenceDepth = {}) {
    const std::size_t pixels = std::size_t{extent.width} * extent.height;
    rhi::BufferHandle hdrRb{};
    rhi::BufferHandle colorRb{};
    if (readHdr) {
        auto b = dev.buffers().create(
            {pixels * 8u, rhi::BufferUsage::TransferDst, rhi::MemoryDomain::GpuToCpu, "TaaHdrRb"});
        REQUIRE(b.has_value());
        hdrRb = *b;
    }
    if (readColor) {
        auto b = dev.buffers().create(
            {pixels * 4u,
             rhi::BufferUsage::TransferDst,
             rhi::MemoryDomain::GpuToCpu,
             "TaaColorRb"});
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
    target.format = rhi::Format::Rgba8Srgb;
    target.extent = extent;
    target.finalLayout = rhi::ImageLayout::TransferSrc;
    target.isSrgbFormat = true;

    auto out = frame->appendSceneView(target, *prepared);
    REQUIRE(out.has_value());

    auto& graph = renderer.graph();
    const render::RgBufferSyncState hostRead{rhi::PipelineStage::Host, rhi::AccessFlags::HostRead};
    const render::RgTexture hdrSource = out->historyHdr.valid() ? out->historyHdr : out->hdr;
    if (readHdr && hdrSource.valid()) {
        const auto rgRb = graph.importBuffer("TaaHdrRb", dev.buffers(), hdrRb, {}, hostRead);
        struct Rb {
            render::RgTransferTexture src;
            render::RgTransferBuffer dst;
        };
        graph.addTransferPass<Rb>(
            "ReadbackTaaHdr",
            [&](render::TransferPassBuilder& b, Rb& d) {
                d.src = b.readTexture(hdrSource);
                d.dst = b.writeBuffer(rgRb).token;
            },
            [extent](render::TransferContext& ctx, const Rb& d) {
                const rhi::BufferImageCopyRegion reg{
                    0u,
                    0u,
                    0u,
                    rhi::ImageAspect::Color,
                    0u,
                    0u,
                    1u,
                    {0, 0, 0},
                    {extent.width, extent.height, 1u}};
                ctx.copyImageToBuffer(d.src, d.dst, std::span{&reg, 1u});
            });
    }
    if (readColor) {
        const auto rgRb = graph.importBuffer("TaaColorRb", dev.buffers(), colorRb, {}, hostRead);
        struct Rb {
            render::RgTransferTexture src;
            render::RgTransferBuffer dst;
        };
        graph.addTransferPass<Rb>(
            "ReadbackTaaColor",
            [&](render::TransferPassBuilder& b, Rb& d) {
                d.src = b.readTexture(referenceDepth.empty() ? out->color : out->historyDepth);
                d.dst = b.writeBuffer(rgRb).token;
            },
            [extent](render::TransferContext& ctx, const Rb& d) {
                const rhi::BufferImageCopyRegion reg{
                    0u,
                    0u,
                    0u,
                    rhi::ImageAspect::Color,
                    0u,
                    0u,
                    1u,
                    {0, 0, 0},
                    {extent.width, extent.height, 1u}};
                ctx.copyImageToBuffer(d.src, d.dst, std::span{&reg, 1u});
            });
    }

    auto sp = frame->submit();
    REQUIRE(sp.has_value());
    REQUIRE(dev.queues().wait(*sp).has_value());

    TaaFrameReadback res{};
    res.ranTaa = out->ranTaaPass;
    res.wroteHistory = out->wroteHistoryImages;
    if (readHdr && hdrSource.valid()) {
        REQUIRE(dev.buffers().invalidate(hdrRb).has_value());
        res.hdrHalfs.resize(pixels * 4u, 0u);
        REQUIRE(dev.buffers()
                    .read(hdrRb, 0u, std::as_writable_bytes(std::span{res.hdrHalfs}))
                    .has_value());
    }
    if (readColor) {
        REQUIRE(dev.buffers().invalidate(colorRb).has_value());
        if (referenceDepth.empty()) {
            res.colorRgba.resize(pixels * 4u, 0u);
            REQUIRE(dev.buffers()
                        .read(colorRb, 0u, std::as_writable_bytes(std::span{res.colorRgba}))
                        .has_value());
        } else {
            REQUIRE(referenceDepth.size() == pixels);
            REQUIRE(dev.buffers()
                        .read(colorRb, 0u, std::as_writable_bytes(referenceDepth))
                        .has_value());
        }
    }
    if (hdrRb.valid()) {
        REQUIRE(dev.buffers().destroy(hdrRb).has_value());
    }
    if (colorRb.valid()) {
        REQUIRE(dev.buffers().destroy(colorRb).has_value());
    }
    return res;
}

std::array<float, 4> sampleHdrPixel(
    const std::vector<std::uint16_t>& halfs, std::uint32_t w, std::uint32_t x, std::uint32_t y) {
    const std::size_t idx = (std::size_t{y} * w + x) * 4u;
    return {
        halfToFloat(halfs[idx + 0u]),
        halfToFloat(halfs[idx + 1u]),
        halfToFloat(halfs[idx + 2u]),
        halfToFloat(halfs[idx + 3u]),
    };
}

std::array<std::uint8_t, 4> sampleRgbaPixel(
    const std::vector<std::uint8_t>& rgba, std::uint32_t w, std::uint32_t x, std::uint32_t y) {
    const std::size_t idx = (std::size_t{y} * w + x) * 4u;
    return {rgba[idx + 0u], rgba[idx + 1u], rgba[idx + 2u], rgba[idx + 3u]};
}

void requireAllHdrFinite(const std::vector<std::uint16_t>& halfs) {
    REQUIRE_FALSE(halfs.empty());
    for (std::size_t i = 0u; i < halfs.size(); i += 4u) {
        const float r = halfToFloat(halfs[i + 0u]);
        const float g = halfToFloat(halfs[i + 1u]);
        const float b = halfToFloat(halfs[i + 2u]);
        REQUIRE(std::isfinite(r));
        REQUIRE(std::isfinite(g));
        REQUIRE(std::isfinite(b));
        REQUIRE(r >= 0.0F);
        REQUIRE(g >= 0.0F);
        REQUIRE(b >= 0.0F);
    }
}

render::ViewWorkInput makeBaseTaaViewInput(
    rhi::Extent2D extent,
    const render::CameraData& cam,
    render::ViewHistoryKey historyKey,
    std::uint64_t sceneGen = 1u) {
    render::ViewWorkInput in{};
    in.renderExtent = extent;
    in.camera = cam;
    in.useGpuCull = false;
    in.shadowsPipelineEnabled = false;
    in.indirectCapacity = 32u;
    in.exposureEV = 0.0F;
    in.viewId = historyKey.viewId;
    in.historyKey = historyKey;
    in.sceneGeneration = sceneGen;
    in.postProcess.aaMode = render::AntiAliasingMode::Taa;
    in.postProcess.fxaa.enabled = false;
    in.postProcess.toneMapping.mode = render::ToneMapMode::ACES;
    return in;
}

rhi::ImageHandle createOutputImage(rhi::Device& dev, rhi::Extent2D extent, const char* name) {
    rhi::ImageDesc desc{};
    desc.format = rhi::Format::Rgba8Srgb;
    desc.width = extent.width;
    desc.height = extent.height;
    desc.usage =
        rhi::ImageUsage::ColorAttachment | rhi::ImageUsage::TransferSrc | rhi::ImageUsage::Sampled;
    desc.debugName = name;
    auto img = dev.images().create(desc);
    REQUIRE(img.has_value());
    return *img;
}

} // namespace

TEST_CASE(
    "TA-04 Basic Temporal Reprojection: subpixel convergence, non-polluting debug views, "
    "camera cut fallback, and odd/tiny extents",
    "[render-taa-resolve]") {
    auto harness = RgGpuHarness::open("ta04-basic", rhi::BindingBackendPreference::Auto);
    auto& dev = *harness.device;

    auto rendererRes = render::Renderer::create(dev, fs::path(AR_TEST_SHADER_DIR));
    REQUIRE(rendererRes.has_value());
    auto& renderer = **rendererRes;
    REQUIRE(renderer.prepareOutput(rhi::Format::Rgba8Srgb).has_value());
    REQUIRE(renderer.taaSupport().supported);

    // Thin vertical bright emissive bar in front of a dark background to expose subpixel aliasing.
    const auto bgMesh =
        makeColoredQuadMesh(8.0F, 8.0F, {0.05F, 0.05F, 0.05F, 1.0F}, {0.04F, 0.04F, 0.04F});
    const auto barMesh =
        makeColoredQuadMesh(0.018F, 2.5F, {1.0F, 1.0F, 1.0F, 1.0F}, {2.0F, 2.0F, 2.0F});
    auto world = makeWorld(
        dev,
        {makeDraw(1u, bgMesh, glm::translate(glm::mat4(1.0F), glm::vec3(0.0F, 0.0F, -6.0F))),
         makeDraw(2u, barMesh, glm::translate(glm::mat4(1.0F), glm::vec3(0.012F, 0.0F, -3.0F)))});

    constexpr rhi::Extent2D kExtent{64u, 64u};
    const rhi::ImageHandle outImg = createOutputImage(dev, kExtent, "Ta04Out");
    const render::CameraData cam = makeCameraData(kExtent, {0.0F, 0.0F, 2.0F});

    // 1. Measure frame-to-frame luminance variance of jittered single-frame input vs converged TAA.
    const render::ViewHistoryKey jitterOnlyKey{101u, 1u};
    auto jitterOnlyInput = makeBaseTaaViewInput(kExtent, cam, jitterOnlyKey, 1u);
    jitterOnlyInput.postProcess.aaMode = render::AntiAliasingMode::Off;
    jitterOnlyInput.postProcess.temporal.enabled = true;
    jitterOnlyInput.postProcess.temporal.jitterEnabled = true;

    std::vector<float> singleFrameCenterLuma;
    for (int f = 0; f < 8; ++f) {
        const auto rb = renderTaaFrame(dev, renderer, *world, outImg, kExtent, jitterOnlyInput);
        CHECK_FALSE(rb.ranTaa);
        const auto px = sampleHdrPixel(rb.hdrHalfs, kExtent.width, 32u, 32u);
        singleFrameCenterLuma.push_back(px[0]);
    }

    const render::ViewHistoryKey taaKey{102u, 1u};
    auto taaInput = makeBaseTaaViewInput(kExtent, cam, taaKey, 1u);
    taaInput.postProcess.taa.clipMode = render::TaaClipMode::None;
    taaInput.postProcess.taa.velocityDilation = render::TaaVelocityDilation::Center;
    taaInput.postProcess.taa.depthDisocclusion = false;
    taaInput.postProcess.taa.adaptiveWeight = false;
    taaInput.postProcess.taa.baseHistoryWeight = 0.9F;
    taaInput.postProcess.taa.historyFilter = render::TaaHistoryFilter::Bilinear;
    taaInput.postProcess.taa.currentFilter = render::TaaCurrentFilter::Bilinear;

    // Warm up 12 frames then measure 8 steady frames.
    for (int f = 0; f < 12; ++f) {
        const auto rb =
            renderTaaFrame(dev, renderer, *world, outImg, kExtent, taaInput, true, false);
        REQUIRE(rb.ranTaa);
        REQUIRE(rb.wroteHistory);
        requireAllHdrFinite(rb.hdrHalfs);
    }
    std::vector<float> taaSteadyCenterLuma;
    for (int f = 0; f < 8; ++f) {
        const auto rb = renderTaaFrame(dev, renderer, *world, outImg, kExtent, taaInput);
        REQUIRE(rb.ranTaa);
        requireAllHdrFinite(rb.hdrHalfs);
        const auto px = sampleHdrPixel(rb.hdrHalfs, kExtent.width, 32u, 32u);
        taaSteadyCenterLuma.push_back(px[0]);
    }

    auto computeStdDev = [](const std::vector<float>& vals) {
        float mean = 0.0F;
        for (float v : vals) {
            mean += v;
        }
        mean /= static_cast<float>(vals.size());
        float var = 0.0F;
        for (float v : vals) {
            const float d = v - mean;
            var += d * d;
        }
        return std::sqrt(var / static_cast<float>(vals.size()));
    };
    const float jitterStd = computeStdDev(singleFrameCenterLuma);
    const float taaStd = computeStdDev(taaSteadyCenterLuma);
    INFO("jitterStd=" << jitterStd << " taaStd=" << taaStd);
    CHECK(jitterStd > 0.05F);
    CHECK(taaStd < jitterStd * 0.45F);

    // 2. Non-polluting debug view invariant: enabling TaaDebugView::HistoryDifference on identical
    //    starting state MUST write the EXACT same resolved history HDR bytes as TaaDebugView::None,
    //    while producing a distinct display output.
    const auto runPair = [&](render::TaaDebugView dbg, render::ViewHistoryKey key) {
        auto in = makeBaseTaaViewInput(kExtent, cam, key, 1u);
        in.postProcess.taa.historyFilter = render::TaaHistoryFilter::CatmullRom5Tap;
        in.postProcess.taa.currentFilter = render::TaaCurrentFilter::Gaussian3x3;
        static_cast<void>(renderTaaFrame(dev, renderer, *world, outImg, kExtent, in, false, false));
        in.postProcess.taa.debugView = dbg;
        return renderTaaFrame(dev, renderer, *world, outImg, kExtent, in, true, true);
    };
    const auto rbNormal = runPair(render::TaaDebugView::None, {103u, 1u});
    const auto rbDiff = runPair(render::TaaDebugView::HistoryDifference, {104u, 1u});
    REQUIRE(rbNormal.hdrHalfs == rbDiff.hdrHalfs);
    CHECK(rbNormal.colorRgba != rbDiff.colorRgba);

    // Exercise CameraCut direct fallback and HistoryValidity visualization.
    const render::ViewHistoryKey cutKey{104u, 1u};
    auto cutInput = makeBaseTaaViewInput(kExtent, cam, cutKey, 1u);
    cutInput.cameraCut = true;
    cutInput.postProcess.taa.debugView = render::TaaDebugView::HistoryValidity;
    const auto rbCut = renderTaaFrame(dev, renderer, *world, outImg, kExtent, cutInput);
    requireAllHdrFinite(rbCut.hdrHalfs);
    CHECK(
        renderer.viewHistoryStats(cutKey).lastResetReason == render::HistoryResetReason::CameraCut);
    const auto valPx = sampleRgbaPixel(rbCut.colorRgba, kExtent.width, 32u, 32u);
    CHECK(valPx[0] > valPx[1] + 50u);

    // 3. Odd and tiny extents (1x1 and 17x9) run cleanly with zero validation errors / NaNs.
    for (const rhi::Extent2D ext : {rhi::Extent2D{1u, 1u}, rhi::Extent2D{17u, 9u}}) {
        const rhi::ImageHandle tinyImg = createOutputImage(dev, ext, "Ta04OddOut");
        const auto tinyCam = makeCameraData(ext, {0.0F, 0.0F, 2.0F});
        auto tinyIn = makeBaseTaaViewInput(ext, tinyCam, {105u, ext.width}, 1u);
        for (int f = 0; f < 3; ++f) {
            const auto rb = renderTaaFrame(dev, renderer, *world, tinyImg, ext, tinyIn);
            REQUIRE(rb.ranTaa);
            requireAllHdrFinite(rb.hdrHalfs);
        }
        REQUIRE(dev.images().destroy(tinyImg).has_value());
    }

    REQUIRE(dev.images().destroy(outImg).has_value());
    world.reset();
    REQUIRE(renderer.close().has_value());
    harness.closeAndVerifyClean();
}

TEST_CASE(
    "TA-05 & TA-06 Neighborhood Clipping and Variance Clipping: ghost suppression across clip "
    "modes, gamma sweep, flat zero-variance stability, and HDR safety",
    "[render-taa-resolve]") {
    auto harness = RgGpuHarness::open("ta05-06-clip", rhi::BindingBackendPreference::Auto);
    auto& dev = *harness.device;

    auto rendererRes = render::Renderer::create(dev, fs::path(AR_TEST_SHADER_DIR));
    REQUIRE(rendererRes.has_value());
    auto& renderer = **rendererRes;
    REQUIRE(renderer.prepareOutput(rhi::Format::Rgba8Srgb).has_value());

    constexpr rhi::Extent2D kExtent{64u, 64u};
    const rhi::ImageHandle outImg = createOutputImage(dev, kExtent, "Ta05Out");
    const render::CameraData cam = makeCameraData(kExtent, {0.0F, 0.0F, 3.0F});

    const auto bgMesh =
        makeColoredQuadMesh(10.0F, 10.0F, {0.2F, 0.2F, 0.2F, 1.0F}, {0.25F, 0.25F, 0.25F});
    const auto redMover =
        makeColoredQuadMesh(0.75F, 0.75F, {1.0F, 0.05F, 0.05F, 1.0F}, {3.0F, 0.05F, 0.05F});
    const auto hdrSpike =
        makeColoredQuadMesh(0.15F, 0.15F, {1.0F, 1.0F, 1.0F, 1.0F}, {120.0F, 90.0F, 40.0F});

    std::shared_ptr<render::RenderWorld> world;

    auto measureResidualRed = [&](render::TaaClipMode mode, float gamma, std::uint32_t viewId) {
        world = makeWorld(
            dev,
            {makeDraw(1u, bgMesh, glm::translate(glm::mat4(1.0F), glm::vec3(0.0F, 0.0F, -4.0F))),
             makeDraw(2u, redMover, glm::translate(glm::mat4(1.0F), glm::vec3(0.0F, 0.0F, -2.0F))),
             makeDraw(3u, hdrSpike, glm::translate(glm::mat4(1.0F), glm::vec3(1.5F, 1.2F, -2.0F)))},
            world);

        auto in = makeBaseTaaViewInput(kExtent, cam, {viewId, 1u}, 1u);
        in.postProcess.taa.clipMode = mode;
        in.postProcess.taa.varianceGamma = gamma;
        in.postProcess.taa.depthDisocclusion = false;
        in.postProcess.taa.adaptiveWeight = false;
        in.postProcess.taa.baseHistoryWeight = 0.9F;
        in.postProcess.taa.velocityDilation = render::TaaVelocityDilation::Center;

        for (int f = 0; f < 4; ++f) {
            const auto rb = renderTaaFrame(dev, renderer, *world, outImg, kExtent, in, true, false);
            requireAllHdrFinite(rb.hdrHalfs);
        }

        // Remove the red mover on frame 5 (same sceneGeneration so history stays active).
        world = makeWorld(
            dev,
            {makeDraw(1u, bgMesh, glm::translate(glm::mat4(1.0F), glm::vec3(0.0F, 0.0F, -4.0F))),
             makeDraw(3u, hdrSpike, glm::translate(glm::mat4(1.0F), glm::vec3(1.5F, 1.2F, -2.0F)))},
            world);
        const auto rbAfter =
            renderTaaFrame(dev, renderer, *world, outImg, kExtent, in, true, false);
        requireAllHdrFinite(rbAfter.hdrHalfs);
        const auto px = sampleHdrPixel(rbAfter.hdrHalfs, kExtent.width, 32u, 32u);
        return px[0] - px[2];
    };

    const float ghostNone = measureResidualRed(render::TaaClipMode::None, 1.25F, 201u);
    const float ghostRgb = measureResidualRed(render::TaaClipMode::RgbClamp, 1.25F, 202u);
    const float ghostYcocg = measureResidualRed(render::TaaClipMode::YcocgClamp, 1.25F, 203u);
    const float ghostAabb = measureResidualRed(render::TaaClipMode::YcocgAabbClip, 1.25F, 204u);
    const float ghostVarTight = measureResidualRed(render::TaaClipMode::VarianceClip, 0.75F, 205u);
    const float ghostVarStd = measureResidualRed(render::TaaClipMode::VarianceClip, 1.25F, 206u);
    const float ghostVarLoose = measureResidualRed(render::TaaClipMode::VarianceClip, 2.50F, 207u);

    INFO(
        "ghostNone=" << ghostNone << " rgb=" << ghostRgb << " ycocg=" << ghostYcocg
                     << " aabb=" << ghostAabb << " var0.75=" << ghostVarTight
                     << " var1.25=" << ghostVarStd << " var2.5=" << ghostVarLoose);
    CHECK(ghostNone > 1.5F);
    CHECK(ghostRgb < 0.05F);
    CHECK(ghostYcocg < 0.05F);
    CHECK(ghostAabb < 0.05F);
    CHECK(ghostVarTight < 0.05F);
    CHECK(ghostVarStd < 0.05F);
    CHECK(ghostVarLoose < 0.05F);

    // Zero-variance flat field under VarianceClip: exact zero NaN, converges to constant wall.
    world = makeWorld(
        dev,
        {makeDraw(1u, bgMesh, glm::translate(glm::mat4(1.0F), glm::vec3(0.0F, 0.0F, -4.0F)))},
        world);
    auto flatIn = makeBaseTaaViewInput(kExtent, cam, {208u, 1u}, 2u);
    flatIn.postProcess.taa.clipMode = render::TaaClipMode::VarianceClip;
    flatIn.postProcess.taa.varianceGamma = 1.0F;
    TaaFrameReadback lastFlat{};
    for (int f = 0; f < 6; ++f) {
        lastFlat = renderTaaFrame(dev, renderer, *world, outImg, kExtent, flatIn);
        requireAllHdrFinite(lastFlat.hdrHalfs);
    }
    const auto centerFlat = sampleHdrPixel(lastFlat.hdrHalfs, kExtent.width, 32u, 32u);
    CHECK(centerFlat[0] == Catch::Approx(centerFlat[1]).margin(0.01F));
    CHECK(centerFlat[1] == Catch::Approx(centerFlat[2]).margin(0.01F));
    CHECK(centerFlat[0] > 0.1F);

    // An unchanged emissive patch must survive both clipping and temporal blending.
    const auto bright =
        makeColoredQuadMesh(10.0F, 10.0F, {0.0F, 0.0F, 0.0F, 1.0F}, {32768.0F, 32768.0F, 32768.0F});
    world = makeWorld(dev, {makeDraw(1u, bright, glm::mat4(1.0F))}, world);
    auto hdrIn = makeBaseTaaViewInput(kExtent, cam, {209u, 1u}, 3u);
    for (int f = 0; f < 3; ++f) {
        const auto rb = renderTaaFrame(dev, renderer, *world, outImg, kExtent, hdrIn);
        const auto center = sampleHdrPixel(rb.hdrHalfs, kExtent.width, 32u, 32u);
        CAPTURE(f);
        CHECK(center[0] == Catch::Approx(32768.0F).epsilon(0.005F));
    }

    REQUIRE(dev.images().destroy(outImg).has_value());
    world.reset();
    REQUIRE(renderer.close().has_value());
    harness.closeAndVerifyClean();
}

TEST_CASE(
    "TA-07 Disocclusion & Velocity Dilation: depth consistency rejects uncovered history and "
    "Cross5/Box3x3 dilation preserves moving foreground silhouette",
    "[render-taa-resolve]") {
    auto harness = RgGpuHarness::open("ta07-disocclusion", rhi::BindingBackendPreference::Auto);
    auto& dev = *harness.device;

    auto rendererRes = render::Renderer::create(dev, fs::path(AR_TEST_SHADER_DIR));
    REQUIRE(rendererRes.has_value());
    auto& renderer = **rendererRes;
    REQUIRE(renderer.prepareOutput(rhi::Format::Rgba8Srgb).has_value());

    constexpr rhi::Extent2D kExtent{64u, 64u};
    const rhi::ImageHandle outImg = createOutputImage(dev, kExtent, "Ta07Out");
    const render::CameraData cam = makeCameraData(kExtent, {0.0F, 0.0F, 3.0F});

    const auto redBg =
        makeColoredQuadMesh(10.0F, 10.0F, {0.8F, 0.1F, 0.1F, 1.0F}, {1.6F, 0.05F, 0.05F});
    const auto greenFg =
        makeColoredQuadMesh(0.75F, 0.75F, {0.1F, 0.9F, 0.1F, 1.0F}, {0.05F, 2.0F, 0.05F});

    std::shared_ptr<render::RenderWorld> world;

    auto runDisocclusion = [&](bool enableDisocclusion,
                               render::TaaVelocityDilation dilation,
                               render::TaaDebugView dbg,
                               std::uint32_t viewId) {
        world = makeWorld(
            dev,
            {makeDraw(1u, redBg, glm::translate(glm::mat4(1.0F), glm::vec3(0.0F, 0.0F, -5.0F))),
             makeDraw(2u, greenFg, glm::translate(glm::mat4(1.0F), glm::vec3(0.0F, 0.0F, -1.5F)))},
            world);

        auto in = makeBaseTaaViewInput(kExtent, cam, {viewId, 1u}, 1u);
        in.postProcess.taa.clipMode = render::TaaClipMode::None; // Isolate disocclusion!
        in.postProcess.taa.adaptiveWeight = false;
        in.postProcess.taa.baseHistoryWeight = 0.9F;
        in.postProcess.taa.depthDisocclusion = enableDisocclusion;
        in.postProcess.taa.velocityDilation = dilation;
        in.postProcess.taa.debugView = render::TaaDebugView::None;
        for (int f = 0; f < 4; ++f) {
            const auto rb = renderTaaFrame(dev, renderer, *world, outImg, kExtent, in, true, false);
            requireAllHdrFinite(rb.hdrHalfs);
        }

        // Slide green foreground rapidly to the right, uncovering the red background at center.
        world = makeWorld(
            dev,
            {makeDraw(1u, redBg, glm::translate(glm::mat4(1.0F), glm::vec3(0.0F, 0.0F, -5.0F))),
             makeDraw(2u, greenFg, glm::translate(glm::mat4(1.0F), glm::vec3(2.2F, 0.0F, -1.5F)))},
            world);
        in.postProcess.taa.debugView = dbg;
        const auto rbAfter = renderTaaFrame(dev, renderer, *world, outImg, kExtent, in, true, true);
        requireAllHdrFinite(rbAfter.hdrHalfs);
        return rbAfter;
    };

    // Compare identical first frames. Dilation can borrow motion, never the depth label.
    const auto wall =
        makeDraw(1u, redBg, glm::translate(glm::mat4(1.0F), glm::vec3(0.0F, 0.0F, -5.0F)));
    world = makeWorld(dev, {wall, makeDraw(2u, greenFg, glm::mat4(1.0F))}, world);
    auto edge = makeBaseTaaViewInput(kExtent, cam, {304u, 1u});
    edge.postProcess.taa.velocityDilation = render::TaaVelocityDilation::Center;
    edge.postProcess.taa.clipMode = render::TaaClipMode::None;
    edge.postProcess.taa.debugView = render::TaaDebugView::DisocclusionMask;
    auto dilated = makeBaseTaaViewInput(kExtent, cam, {305u, 1u});
    dilated.postProcess.taa.velocityDilation = render::TaaVelocityDilation::Box3x3;
    std::vector<float> centerDepth(64u * 64u), dilatedDepth(centerDepth.size());
    renderTaaFrame(dev, renderer, *world, outImg, kExtent, edge, false, true, centerDepth);
    renderTaaFrame(dev, renderer, *world, outImg, kExtent, dilated, false, true, dilatedDepth);
    CHECK(std::ranges::equal(centerDepth, dilatedDepth));

    // Remove the foreground. At the last covered texel the adjacent wall has no color weight.
    std::uint32_t last = 32u;
    while (last < 63u && centerDepth[32u * 64u + last + 1u] < 5.0F) {
        ++last;
    }
    REQUIRE(last > 32u);
    REQUIRE(last < 63u);
    world = makeWorld(dev, {wall}, world);
    const auto revealed = renderTaaFrame(dev, renderer, *world, outImg, kExtent, edge);
    CHECK(sampleRgbaPixel(revealed.colorRgba, 64u, last, 32u)[0] > 180u);

    const auto rbNoDisocc = runDisocclusion(
        false, render::TaaVelocityDilation::Center, render::TaaDebugView::None, 301u);
    const auto rbWithDisocc = runDisocclusion(
        true, render::TaaVelocityDilation::Cross5, render::TaaDebugView::DisocclusionMask, 302u);
    const auto rbBox3x3 = runDisocclusion(
        true, render::TaaVelocityDilation::Box3x3, render::TaaDebugView::RejectReason, 303u);

    const auto pxNo = sampleHdrPixel(rbNoDisocc.hdrHalfs, kExtent.width, 32u, 32u);
    const auto pxYes = sampleHdrPixel(rbWithDisocc.hdrHalfs, kExtent.width, 32u, 32u);
    const auto pxBox = sampleHdrPixel(rbBox3x3.hdrHalfs, kExtent.width, 32u, 32u);
    INFO("NoDisocc G=" << pxNo[1] << " WithDisocc G=" << pxYes[1] << " Box3x3 G=" << pxBox[1]);
    CHECK(pxNo[1] > 1.2F);
    CHECK(pxYes[1] < 0.25F);
    CHECK(pxYes[0] > 1.2F);
    CHECK(pxBox[1] < 0.25F);
    CHECK(pxBox[0] > 1.2F);

    const auto maskPx = sampleRgbaPixel(rbWithDisocc.colorRgba, kExtent.width, 32u, 32u);
    CHECK(maskPx[0] > 180u);
    const auto rejPx = sampleRgbaPixel(rbBox3x3.colorRgba, kExtent.width, 32u, 32u);
    CHECK(rejPx[0] > 180u);
    CHECK(rejPx[0] > rejPx[1] + 80u);

    REQUIRE(dev.images().destroy(outImg).has_value());
    world.reset();
    REQUIRE(renderer.close().has_value());
    harness.closeAndVerifyClean();
}

TEST_CASE(
    "TA-08 Product TAA Resolve: sky translation zero-motion, Sorted & OIT reactive masks, "
    "AA mode mutual exclusion, and Descriptor Set vs Descriptor Heap parity",
    "[render-taa-resolve]") {
    std::vector<std::uint16_t> setParityHdr;
    std::vector<std::uint8_t> setParityColor;
    bool ranHeap = false;

    const std::array<std::pair<const char*, rhi::BindingBackendPreference>, 2> backends{{
        {"ta08-set", rhi::BindingBackendPreference::DescriptorSet13},
        {"ta08-heap", rhi::BindingBackendPreference::Auto},
    }};

    for (const auto& [runName, pref] : backends) {
        auto harness = RgGpuHarness::open(runName, pref);
        auto& dev = *harness.device;
        if (pref == rhi::BindingBackendPreference::Auto &&
            dev.caps().bindingBackend == rhi::BindingBackend::DescriptorHeap14) {
            ranHeap = true;
        }

        auto rendererRes = render::Renderer::create(dev, fs::path(AR_TEST_SHADER_DIR));
        REQUIRE(rendererRes.has_value());
        auto& renderer = **rendererRes;
        REQUIRE(renderer.prepareOutput(rhi::Format::Rgba8Srgb).has_value());
        REQUIRE(renderer.taaSupport().supported);

        constexpr rhi::Extent2D kExtent{64u, 64u};
        const rhi::ImageHandle outImg = createOutputImage(dev, kExtent, "Ta08Out");
        std::shared_ptr<render::RenderWorld> world;

        // 1. Sky pure translation produces zero sky motion; pure rotation reprojects cleanly.
        {
            const auto floorMesh =
                makeColoredQuadMesh(1.0F, 1.0F, {0.3F, 0.3F, 0.3F, 1.0F}, {0.3F, 0.3F, 0.3F});
            world = makeWorld(
                dev,
                {makeDraw(
                    1u, floorMesh, glm::translate(glm::mat4(1.0F), glm::vec3(0.0F, -2.5F, -4.0F)))},
                world);

            auto skyIn = makeBaseTaaViewInput(
                kExtent, makeCameraData(kExtent, {0.0F, 0.0F, 3.0F}), {401u, 1u});
            skyIn.postProcess.taa.skyRotationReprojection = true;
            skyIn.postProcess.taa.debugView = render::TaaDebugView::DilatedVelocity;
            static_cast<void>(
                renderTaaFrame(dev, renderer, *world, outImg, kExtent, skyIn, true, false));

            // Pure camera translation (no rotation) -> sky pixel (32, 8) MUST have ~0 velocity
            // (arTaaHeatColor(0.0) = linear (0.0, 0.03, 0.14) -> sRGB ~(0, 48, 104)).
            skyIn.camera = makeCameraData(kExtent, {1.2F, 0.4F, 3.5F});
            const auto rbTrans = renderTaaFrame(dev, renderer, *world, outImg, kExtent, skyIn);
            requireAllHdrFinite(rbTrans.hdrHalfs);
            const auto skyVelTrans = sampleRgbaPixel(rbTrans.colorRgba, kExtent.width, 32u, 8u);
            CHECK(skyVelTrans[0] <= 2u);
            CHECK(skyVelTrans[1] >= 44u);
            CHECK(skyVelTrans[1] <= 54u);

            // Pure camera yaw rotation -> sky pixel (32, 8) MUST show non-zero horizontal motion
            // shifting arTaaHeatColor markedly warmer than the zero-velocity baseline.
            const glm::quat yaw = glm::angleAxis(0.08F, glm::vec3(0.0F, 1.0F, 0.0F));
            skyIn.camera = makeCameraData(kExtent, {1.2F, 0.4F, 3.5F}, yaw);
            const auto rbRot = renderTaaFrame(dev, renderer, *world, outImg, kExtent, skyIn);
            requireAllHdrFinite(rbRot.hdrHalfs);
            const auto skyVelRot = sampleRgbaPixel(rbRot.colorRgba, kExtent.width, 32u, 8u);
            CHECK(
                (static_cast<int>(skyVelRot[0]) + static_cast<int>(skyVelRot[1])) >
                (static_cast<int>(skyVelTrans[0]) + static_cast<int>(skyVelTrans[1]) + 80));
        }

        // 2. Sorted & OIT transparency reactive masks populate ReactiveMask debug view & lower
        //    effective history weight on glass pixels.
        {
            const auto wallMesh =
                makeColoredQuadMesh(6.0F, 6.0F, {0.2F, 0.25F, 0.3F, 1.0F}, {0.25F, 0.25F, 0.3F});
            const auto glassMesh = makeColoredQuadMesh(
                1.0F,
                1.0F,
                {0.2F, 0.6F, 0.9F, 0.65F},
                {0.05F, 0.15F, 0.25F},
                assets::AlphaMode::Blend);
            world = makeWorld(
                dev,
                {makeDraw(
                     1u, wallMesh, glm::translate(glm::mat4(1.0F), glm::vec3(0.0F, 0.0F, -5.0F))),
                 makeDraw(
                     2u, glassMesh, glm::translate(glm::mat4(1.0F), glm::vec3(0.0F, 0.0F, -2.0F)))},
                world);

            for (const auto tMode :
                 {render::TransparencyMode::SortedAlpha,
                  render::TransparencyMode::WeightedBlendedOIT}) {
                if (tMode == render::TransparencyMode::WeightedBlendedOIT &&
                    !renderer.oitSupport().supported) {
                    continue;
                }
                const std::uint32_t vid =
                    tMode == render::TransparencyMode::SortedAlpha ? 402u : 403u;
                auto in = makeBaseTaaViewInput(
                    kExtent, makeCameraData(kExtent, {0.0F, 0.0F, 3.0F}), {vid, 1u});
                in.transparencyMode = tMode;
                in.postProcess.taa.reactiveStrength = 0.85F;
                in.postProcess.taa.debugView = render::TaaDebugView::ReactiveMask;
                static_cast<void>(
                    renderTaaFrame(dev, renderer, *world, outImg, kExtent, in, true, false));
                const auto rbReact = renderTaaFrame(dev, renderer, *world, outImg, kExtent, in);
                requireAllHdrFinite(rbReact.hdrHalfs);
                const auto centerReact =
                    sampleRgbaPixel(rbReact.colorRgba, kExtent.width, 32u, 32u);
                const auto cornerReact = sampleRgbaPixel(rbReact.colorRgba, kExtent.width, 2u, 2u);
                CHECK(centerReact[0] > 80u);
                CHECK(cornerReact[0] <= 2u);

                in.postProcess.taa.debugView = render::TaaDebugView::HistoryWeight;
                in.postProcess.taa.reactiveStrength = 0.0F;
                const auto rbW0 = renderTaaFrame(dev, renderer, *world, outImg, kExtent, in);
                in.postProcess.taa.reactiveStrength = 0.9F;
                const auto rbW1 = renderTaaFrame(dev, renderer, *world, outImg, kExtent, in);
                const auto w0Px = sampleRgbaPixel(rbW0.colorRgba, kExtent.width, 32u, 32u);
                const auto w1Px = sampleRgbaPixel(rbW1.colorRgba, kExtent.width, 32u, 32u);
                CHECK(w1Px[0] + 20u < w0Px[0]);
            }
        }

        // 3. AA mode mutual exclusion (Off / FXAA / TAA) + Set/Heap parity.
        {
            const auto bgMesh =
                makeColoredQuadMesh(6.0F, 6.0F, {0.15F, 0.2F, 0.25F, 1.0F}, {0.2F, 0.25F, 0.3F});
            const auto objMesh =
                makeColoredQuadMesh(0.6F, 0.6F, {0.9F, 0.45F, 0.2F, 1.0F}, {1.0F, 0.5F, 0.2F});

            const render::ViewHistoryKey key{410u, 1u};
            auto in =
                makeBaseTaaViewInput(kExtent, makeCameraData(kExtent, {0.0F, 0.0F, 3.0F}), key, 3u);

            world = makeWorld(
                dev,
                {makeDraw(
                     1u, bgMesh, glm::translate(glm::mat4(1.0F), glm::vec3(0.0F, 0.0F, -4.0F))),
                 makeDraw(
                     2u, objMesh, glm::translate(glm::mat4(1.0F), glm::vec3(0.0F, 0.0F, -2.0F)))},
                world);

            in.postProcess.aaMode = render::AntiAliasingMode::Off;
            in.postProcess.fxaa.enabled = false;
            const auto rbOff = renderTaaFrame(dev, renderer, *world, outImg, kExtent, in);
            CHECK_FALSE(rbOff.ranTaa);

            in.postProcess.aaMode = render::AntiAliasingMode::Fxaa;
            in.postProcess.fxaa.enabled = true;
            const auto rbFxaa = renderTaaFrame(dev, renderer, *world, outImg, kExtent, in);
            CHECK_FALSE(rbFxaa.ranTaa);

            in.postProcess.aaMode = render::AntiAliasingMode::Taa;
            in.postProcess.fxaa.enabled = true; // Must be ignored when aaMode == Taa!
            TaaFrameReadback finalParity{};
            for (int f = 0; f < 4; ++f) {
                const float xShift = static_cast<float>(f) * 0.12F;
                world = makeWorld(
                    dev,
                    {makeDraw(
                         1u, bgMesh, glm::translate(glm::mat4(1.0F), glm::vec3(0.0F, 0.0F, -4.0F))),
                     makeDraw(
                         2u,
                         objMesh,
                         glm::translate(glm::mat4(1.0F), glm::vec3(xShift, 0.0F, -2.0F)))},
                    world);
                finalParity = renderTaaFrame(dev, renderer, *world, outImg, kExtent, in);
                REQUIRE(finalParity.ranTaa);
                requireAllHdrFinite(finalParity.hdrHalfs);
            }

            if (pref == rhi::BindingBackendPreference::DescriptorSet13) {
                setParityHdr = finalParity.hdrHalfs;
                setParityColor = finalParity.colorRgba;
            } else {
                REQUIRE(setParityHdr.size() == finalParity.hdrHalfs.size());
                REQUIRE(setParityColor.size() == finalParity.colorRgba.size());
                float maxHdrDiff = 0.0F;
                for (std::size_t i = 0u; i < setParityHdr.size(); ++i) {
                    maxHdrDiff = std::max(
                        maxHdrDiff,
                        std::abs(
                            halfToFloat(setParityHdr[i]) - halfToFloat(finalParity.hdrHalfs[i])));
                }
                int maxByteDiff = 0;
                for (std::size_t i = 0u; i < setParityColor.size(); ++i) {
                    maxByteDiff = std::max(
                        maxByteDiff,
                        std::abs(
                            static_cast<int>(setParityColor[i]) -
                            static_cast<int>(finalParity.colorRgba[i])));
                }
                INFO("Heap vs Set maxHdrDiff=" << maxHdrDiff << " maxByteDiff=" << maxByteDiff);
                CHECK(maxHdrDiff <= 1e-2F);
                CHECK(maxByteDiff <= 1);
            }
        }

        REQUIRE(dev.images().destroy(outImg).has_value());
        world.reset();
        REQUIRE(renderer.close().has_value());
        harness.closeAndVerifyClean();
    }
    INFO("ranHeap=" << ranHeap);
}
