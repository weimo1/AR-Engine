#include "RenderGraphTestSupport.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <numbers>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <glm/ext/matrix_transform.hpp>

#include "RenderTestHooks.h"
#include "assets/StaticAssetCache.h"
#include "render/RenderWorld.h"
#include "render/Renderer.h"
#include "render/frame/RenderFrame.h"
#include "render/frame/TemporalCamera.h"
#include "render/frame/ViewPreparation.h"

namespace {

namespace assets = ar::assets;

float halfToFloat(std::uint16_t h) noexcept {
    const std::uint32_t sign = static_cast<std::uint32_t>(h & 0x8000u) << 16u;
    const std::uint32_t exp = (h >> 10u) & 0x1Fu;
    const std::uint32_t mant = h & 0x03FFu;
    std::uint32_t bits = 0u;
    if (exp == 0u) {
        if (mant != 0u) {
            // Subnormal FP16 -> float
            float f = static_cast<float>(mant) / 1024.0F * (1.0F / 16384.0F);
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
makeUnitQuadMesh(float halfExtent = 0.5F, bool alphaMaskCutout = false) {
    auto mesh = std::make_shared<assets::StaticMesh>();
    mesh->vertices = {
        {-halfExtent, -halfExtent, 0.0F, 0.0F, 0.0F},
        {halfExtent, -halfExtent, 0.0F, 1.0F, 0.0F},
        {halfExtent, halfExtent, 0.0F, 1.0F, 1.0F},
        {-halfExtent, halfExtent, 0.0F, 0.0F, 1.0F},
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
    if (alphaMaskCutout) {
        // Left half opaque (alpha=255), right half transparent cutout (alpha=0).
        mesh->rgba = {
            255u,
            255u,
            255u,
            255u,
            255u,
            255u,
            255u,
            0u,
            255u,
            255u,
            255u,
            255u,
            255u,
            255u,
            255u,
            0u,
        };
        mesh->material.alphaMode = assets::AlphaMode::Mask;
        mesh->material.alphaCutoff = 0.5F;
    } else {
        mesh->rgba.assign(16u, 255u);
    }
    mesh->material.baseColorFactor = {0.75F, 0.65F, 0.55F, 1.0F};
    mesh->material.metallicFactor = 0.0F;
    mesh->material.roughnessFactor = 0.5F;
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

render::StaticCamera makeCamera(glm::vec3 pos) {
    render::StaticCamera c{};
    c.position = {pos.x, pos.y, pos.z};
    c.orientation = {0.0F, 0.0F, 0.0F, 1.0F}; // Looking down -Z
    c.verticalFovRadians = 60.0F * std::numbers::pi_v<float> / 180.0F;
    c.nearPlane = 0.1F;
    c.farPlane = 100.0F;
    return c;
}

struct MotionReadbackResult {
    std::vector<std::uint16_t> motionHalfs;
    std::vector<std::uint8_t> colorRgba;
    bool wroteMotion = false;
    bool wroteHistory = false;
};

MotionReadbackResult renderFrameAndReadback(
    rhi::Device& dev,
    render::Renderer& renderer,
    render::RenderWorld& world,
    rhi::ImageHandle outImg,
    rhi::Extent2D extent,
    const render::ViewWorkInput& viewInput,
    bool readMotion = true,
    bool readColor = false) {
    const std::size_t pixels = std::size_t{extent.width} * extent.height;
    rhi::BufferHandle motionRb{};
    rhi::BufferHandle colorRb{};
    if (readMotion) {
        auto b = dev.buffers().create(
            {pixels * 8u, rhi::BufferUsage::TransferDst, rhi::MemoryDomain::GpuToCpu, "MotionRb"});
        REQUIRE(b.has_value());
        motionRb = *b;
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
    target.format = rhi::Format::Rgba8Srgb;
    target.extent = extent;
    target.finalLayout = rhi::ImageLayout::TransferSrc;
    target.isSrgbFormat = true;

    auto out = frame->appendSceneView(target, *prepared);
    REQUIRE(out.has_value());

    auto& graph = renderer.graph();
    const render::RgBufferSyncState hostRead{rhi::PipelineStage::Host, rhi::AccessFlags::HostRead};
    if (readMotion && out->gbuffer.motion.valid()) {
        const auto rgRb = graph.importBuffer("MotionRb", dev.buffers(), motionRb, {}, hostRead);
        struct Rb {
            render::RgTransferTexture src;
            render::RgTransferBuffer dst;
        };
        graph.addTransferPass<Rb>(
            "ReadbackMotion",
            [&](render::TransferPassBuilder& b, Rb& d) {
                d.src = b.readTexture(out->gbuffer.motion);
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
        const auto rgRb = graph.importBuffer("ColorRb", dev.buffers(), colorRb, {}, hostRead);
        struct Rb {
            render::RgTransferTexture src;
            render::RgTransferBuffer dst;
        };
        graph.addTransferPass<Rb>(
            "ReadbackColor",
            [&](render::TransferPassBuilder& b, Rb& d) {
                d.src = b.readTexture(out->color);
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

    MotionReadbackResult res{};
    res.wroteMotion = out->wroteMotionVectors;
    res.wroteHistory = out->wroteHistoryImages;
    if (readMotion && out->wroteMotionVectors) {
        REQUIRE(dev.buffers().invalidate(motionRb).has_value());
        res.motionHalfs.resize(pixels * 4u, 0u);
        REQUIRE(dev.buffers()
                    .read(motionRb, 0u, std::as_writable_bytes(std::span{res.motionHalfs}))
                    .has_value());
    }
    if (readColor) {
        REQUIRE(dev.buffers().invalidate(colorRb).has_value());
        res.colorRgba.resize(pixels * 4u, 0u);
        REQUIRE(dev.buffers()
                    .read(colorRb, 0u, std::as_writable_bytes(std::span{res.colorRgba}))
                    .has_value());
    }
    if (motionRb.valid()) {
        REQUIRE(dev.buffers().destroy(motionRb).has_value());
    }
    if (colorRb.valid()) {
        REQUIRE(dev.buffers().destroy(colorRb).has_value());
    }
    return res;
}

std::array<float, 4> sampleMotionPixel(
    const std::vector<std::uint16_t>& halfs, std::uint32_t w, std::uint32_t x, std::uint32_t y) {
    const std::size_t idx = (std::size_t{y} * w + x) * 4u;
    return {
        halfToFloat(halfs[idx + 0u]),
        halfToFloat(halfs[idx + 1u]),
        halfToFloat(halfs[idx + 2u]),
        halfToFloat(halfs[idx + 3u]),
    };
}

} // namespace

TEST_CASE(
    "TA-02 Camera Jitter math: Halton(2,3) 8-phase, projection/unprojection, static zero motion, "
    "and conservative frustum culling",
    "[render-temporal-foundation]") {
    constexpr rhi::Extent2D k1080p{1920u, 1080u};
    const auto baseCamRes = render::buildCameraData(makeCamera({0.0F, 0.0F, 5.0F}), k1080p);
    REQUIRE(baseCamRes.has_value());
    const render::CameraData& unjittered = *baseCamRes;

    // 1. Halton(2,3) 8-phase sequence: centered in [-0.5, 0.5), 1-based (never degenerate (0,0)),
    //    distinct within one period and exact modulo wrap.
    std::array<glm::vec2, 8> phases{};
    for (std::uint32_t i = 0u; i < 8u; ++i) {
        phases[i] = render::halton23JitterPixels(i, 8u);
        CHECK(phases[i].x >= -0.5F);
        CHECK(phases[i].x < 0.5F);
        CHECK(phases[i].y >= -0.5F);
        CHECK(phases[i].y < 0.5F);
        CHECK(render::halton23JitterPixels(i + 8u, 8u) == phases[i]);
        for (std::uint32_t j = 0u; j < i; ++j) {
            CHECK(glm::length(phases[i] - phases[j]) > 1e-3F);
        }
    }
    // Phase 0 -> index 1: Halton(1,2)=0.5 -> 0.0; Halton(1,3)=1/3 -> -1/6.
    CHECK(phases[0].x == Catch::Approx(0.0F).margin(1e-6F));
    CHECK(phases[0].y == Catch::Approx(1.0F / 3.0F - 0.5F).margin(1e-6F));

    // 2. Projection & unprojection roundtrip across all 8 phases + exact screen pixel shift sign.
    const glm::vec3 worldPt{0.7F, -0.4F, 0.0F}; // 5 m in front of camera
    const auto baseUv = render::projectWorldToUv(unjittered.viewProj, worldPt);
    REQUIRE(baseUv.has_value());
    for (std::uint32_t i = 0u; i < 8u; ++i) {
        const render::CameraData jCam = render::applyCameraJitter(unjittered, k1080p, phases[i]);
        CHECK(jCam.effectiveUnjitteredProj() == unjittered.proj);
        CHECK(jCam.effectiveUnjitteredViewProj() == unjittered.viewProj);

        const auto jUv = render::projectWorldToUv(jCam.viewProj, worldPt);
        REQUIRE(jUv.has_value());
        const glm::vec2 deltaPx = (*jUv - *baseUv) * glm::vec2{1920.0F, 1080.0F};
        CHECK(deltaPx.x == Catch::Approx(phases[i].x).margin(1e-3F));
        CHECK(deltaPx.y == Catch::Approx(phases[i].y).margin(1e-3F));

        // Inverse projection round-trip recovers worldPt cleanly.
        const glm::vec4 clipJ = jCam.viewProj * glm::vec4(worldPt, 1.0F);
        const glm::vec3 ndcJ = glm::vec3(clipJ) / clipJ.w;
        const glm::vec4 unproj = jCam.invViewProj * glm::vec4(ndcJ, 1.0F);
        const glm::vec3 recovered = glm::vec3(unproj) / unproj.w;
        CHECK(glm::length(recovered - worldPt) < 1e-4F);

        // Static scene with changing jitter phase produces exact zero unjittered motion.
        const auto m = render::computeReferenceMotion(
            jCam.effectiveUnjitteredViewProj(),
            unjittered.effectiveUnjitteredViewProj(),
            unjittered.view,
            glm::mat4{1.0F},
            glm::mat4{1.0F},
            worldPt,
            true);
        REQUIRE(m.valid);
        CHECK(std::abs(m.motionUv.x) < 1e-6F);
        CHECK(std::abs(m.motionUv.y) < 1e-6F);
        CHECK(m.expectedPrevViewDepth == Catch::Approx(5.0F).margin(1e-4F));
    }

    // 3. Sign check matching spec: object moves +8 px right and -4 px up on screen =>
    //    motionUV = prevUV - curUV = (-8/1920, +4/1080).
    const float halfHeightAtZ5 = 5.0F * std::tan(60.0F * std::numbers::pi_v<float> / 360.0F);
    const float halfWidthAtZ5 = halfHeightAtZ5 * (1920.0F / 1080.0F);
    const float worldDxPerPx = (2.0F * halfWidthAtZ5) / 1920.0F;
    const float worldDyPerPx = (2.0F * halfHeightAtZ5) / 1080.0F;
    const glm::mat4 prevModel{1.0F};
    // +X right moves screen +X; +Y up moves screen -Y (top-left UV).
    const glm::mat4 curModel =
        glm::translate(glm::mat4{1.0F}, glm::vec3{8.0F * worldDxPerPx, 4.0F * worldDyPerPx, 0.0F});
    const auto moved = render::computeReferenceMotion(
        unjittered.viewProj,
        unjittered.viewProj,
        unjittered.view,
        curModel,
        prevModel,
        {0, 0, 0},
        true);
    REQUIRE(moved.valid);
    CHECK(moved.motionUv.x * 1920.0F == Catch::Approx(-8.0F).margin(1e-3F));
    CHECK(moved.motionUv.y * 1080.0F == Catch::Approx(+4.0F).margin(1e-3F));

    // 4. Conservative culling stability: an object grazing the right frustum edge stays visible
    //    across all 8 jitter phases (no phase-dependent popping).
    const glm::vec3 edgeCenter{halfWidthAtZ5 + 0.25F * worldDxPerPx, 0.0F, 0.0F};
    const core::Aabb edgeBox{edgeCenter - glm::vec3{0.001F}, edgeCenter + glm::vec3{0.001F}};
    for (std::uint32_t i = 0u; i < 8u; ++i) {
        const render::CameraData jCam = render::applyCameraJitter(unjittered, k1080p, phases[i]);
        CHECK(jCam.frustum.intersects(edgeBox));
    }

    // 5. Explicit distinction between Motion Valid (0.5) and History Valid (1.0):
    //    - In-screen & in-clip-depth previous projection -> motionValid && historyValid (1.0)
    //    - Previous projection outside [0,1]^2 screen UV -> motionValid && !historyValid (0.5)
    //    - Previous point behind camera (prevClip.w <= 0) -> !motionValid && !historyValid (0.0)
    {
        CHECK(moved.motionValid);
        CHECK(moved.historyValid);
        CHECK(moved.encodedValidityFlag() == Catch::Approx(1.0F));

        const glm::mat4 offscreenPrev =
            glm::translate(glm::mat4{1.0F}, glm::vec3{-halfWidthAtZ5 * 2.0F, 0.0F, 0.0F});
        const auto offscreenSample = render::computeReferenceMotion(
            unjittered.viewProj,
            unjittered.viewProj,
            unjittered.view,
            glm::mat4{1.0F},
            offscreenPrev,
            {0.0F, 0.0F, 0.0F},
            true);
        CHECK(offscreenSample.motionValid);
        CHECK_FALSE(offscreenSample.historyValid);
        CHECK(offscreenSample.encodedValidityFlag() == Catch::Approx(0.5F));

        const glm::mat4 behindPrev = glm::translate(glm::mat4{1.0F}, glm::vec3{0.0F, 0.0F, 10.0F});
        const auto behindSample = render::computeReferenceMotion(
            unjittered.viewProj,
            unjittered.viewProj,
            unjittered.view,
            glm::mat4{1.0F},
            behindPrev,
            {0.0F, 0.0F, 0.0F},
            true);
        CHECK_FALSE(behindSample.motionValid);
        CHECK_FALSE(behindSample.historyValid);
        CHECK(behindSample.encodedValidityFlag() == Catch::Approx(0.0F));
    }
}

TEST_CASE(
    "TA-01 & TA-02 GPU Motion Vectors: static, jitter-zero-speed, 8px translation, rigid motion & "
    "stop, delete/swap/new/hide-restore, negative scale, alpha mask, direct/indirect, diagnostics, "
    "and Heap 1.4 vs Set 1.3 parity",
    "[render-temporal-foundation]") {
    auto runMotionGpuSuite = [](const std::string& runName, rhi::BindingBackendPreference pref) {
        auto harness = RgGpuHarness::open(runName, pref);
        auto& dev = *harness.device;
        auto rendererRes = render::Renderer::create(dev, fs::path(AR_TEST_SHADER_DIR));
        REQUIRE(rendererRes.has_value());
        auto& renderer = **rendererRes;
        REQUIRE(renderer.prepareOutput(rhi::Format::Rgba8Srgb).has_value());
        REQUIRE(renderer.motionVectorSupport().supported);
        CHECK(renderer.motionVectorSupport().maxColorAttachments >= 5u);

        constexpr rhi::Extent2D kExt{128u, 128u};
        rhi::ImageDesc outDesc{};
        outDesc.format = rhi::Format::Rgba8Srgb;
        outDesc.width = kExt.width;
        outDesc.height = kExt.height;
        outDesc.usage = rhi::ImageUsage::ColorAttachment | rhi::ImageUsage::TransferSrc |
                        rhi::ImageUsage::Sampled;
        auto outImgRes = dev.images().create(outDesc);
        REQUIRE(outImgRes.has_value());
        const rhi::ImageHandle outImg = *outImgRes;

        const auto quad = makeUnitQuadMesh(0.8F, false);
        const auto maskQuad = makeUnitQuadMesh(0.8F, true);
        const auto cam0 = render::buildCameraData(makeCamera({0.0F, 0.0F, 5.0F}), kExt);
        REQUIRE(cam0.has_value());

        const render::ViewHistoryKey mainView{1u, 1u};
        auto makeBaseViewInput = [&](const render::CameraData& cam,
                                     bool enableMotion,
                                     bool enableJitter,
                                     bool useGpuCull = true,
                                     render::TemporalDebugView dbg =
                                         render::TemporalDebugView::None) {
            render::ViewWorkInput vi{};
            vi.camera = cam;
            vi.viewId = mainView.viewId;
            vi.historyKey = mainView;
            vi.sceneGeneration = 1u;
            vi.renderExtent = kExt;
            vi.useGpuCull = useGpuCull;
            vi.shadowsPipelineEnabled = false;
            vi.indirectCapacity = 32u;
            vi.postProcess.temporal.enabled = enableMotion;
            vi.postProcess.temporal.jitterEnabled = enableJitter;
            vi.postProcess.temporal.debugView = dbg;
            return vi;
        };

        // Two quads side-by-side: obj 100 on left (-1.2, 0, 0), obj 200 on right (+1.2, 0, 0).
        const glm::mat4 leftModel = glm::translate(glm::mat4{1.0F}, {-1.2F, 0.0F, 0.0F});
        const glm::mat4 rightModel = glm::translate(glm::mat4{1.0F}, {+1.2F, 0.0F, 0.0F});
        render::StaticRenderInput sceneIn{};
        sceneIn.draws = {
            makeDraw(100u, quad, leftModel),
            makeDraw(200u, quad, rightModel),
        };
        auto worldRes = render::RenderWorld::create(dev, sceneIn);
        REQUIRE(worldRes.has_value());
        auto world = std::move(*worldRes);

        // 0. Motion disabled -> wroteMotionVectors == false (zero 5th attachment overhead).
        {
            const auto off = renderFrameAndReadback(
                dev, renderer, *world, outImg, kExt, makeBaseViewInput(*cam0, false, false), false);
            CHECK_FALSE(off.wroteMotion);
        }
        renderer.destroyViewHistory(mainView);

        // 1. First frame: validFlag == 0 everywhere (no previous frame history).
        {
            const auto f0 = renderFrameAndReadback(
                dev, renderer, *world, outImg, kExt, makeBaseViewInput(*cam0, true, false));
            REQUIRE(f0.wroteMotion);
            const auto pRight = sampleMotionPixel(f0.motionHalfs, kExt.width, 84u, 64u);
            CHECK(pRight[3] == Catch::Approx(0.0F).margin(1e-3F));
        }

        // 2. Second frame static: exact zero velocity, valid == 1 on geometry, valid == 0 on sky.
        {
            const auto f1 = renderFrameAndReadback(
                dev, renderer, *world, outImg, kExt, makeBaseViewInput(*cam0, true, false));
            const auto pLeft = sampleMotionPixel(f1.motionHalfs, kExt.width, 44u, 64u);
            const auto pSky = sampleMotionPixel(f1.motionHalfs, kExt.width, 4u, 4u);
            CHECK(pLeft[3] == Catch::Approx(1.0F).margin(1e-3F));
            CHECK(std::abs(pLeft[0] * 128.0F) < 1e-3F);
            CHECK(std::abs(pLeft[1] * 128.0F) < 1e-3F);
            CHECK(pLeft[2] == Catch::Approx(5.0F).margin(0.02F));
            CHECK(pSky[3] == Catch::Approx(0.0F).margin(1e-3F));
        }

        // 3. Static scene with Halton(2,3) Jitter advancing phases + pause/fixed phase:
        //    velocity MUST stay zero!
        for (int step = 0; step < 3; ++step) {
            auto vi = makeBaseViewInput(*cam0, true, true);
            const auto fj = renderFrameAndReadback(dev, renderer, *world, outImg, kExt, vi);
            const auto pLeft = sampleMotionPixel(fj.motionHalfs, kExt.width, 44u, 64u);
            CHECK(pLeft[3] == Catch::Approx(1.0F).margin(1e-3F));
            CHECK(std::abs(pLeft[0] * 128.0F) < 0.02F);
            CHECK(std::abs(pLeft[1] * 128.0F) < 0.02F);
        }
        const std::uint32_t phaseBeforePause = renderer.viewHistoryStats(mainView).nextJitterPhase;
        {
            auto viPaused = makeBaseViewInput(*cam0, true, true);
            viPaused.postProcess.temporal.jitterPaused = true;
            static_cast<void>(
                renderFrameAndReadback(dev, renderer, *world, outImg, kExt, viPaused));
            CHECK(renderer.viewHistoryStats(mainView).nextJitterPhase == phaseBeforePause);
            viPaused.cameraCut = true;
            static_cast<void>(
                renderFrameAndReadback(dev, renderer, *world, outImg, kExt, viPaused));
            CHECK(renderer.viewHistoryStats(mainView).nextJitterPhase == 0u);
        }

        // 4. Rigid body moves by exact +8 px (128x128 scale) on X, while object 100 stays still.
        const float halfH = 5.0F * std::tan(60.0F * std::numbers::pi_v<float> / 360.0F);
        const float dxPerPx = (2.0F * halfH) / 128.0F;
        const glm::mat4 movedRight =
            glm::translate(glm::mat4{1.0F}, {+1.2F + 8.0F * dxPerPx, 0.0F, 0.0F});
        sceneIn.draws = {
            makeDraw(100u, quad, leftModel),
            makeDraw(200u, quad, movedRight),
        };
        world = *render::RenderWorld::create(dev, sceneIn, world);
        std::vector<std::uint16_t> rigidMotionDirect;
        std::vector<std::uint16_t> rigidMotionIndirect;
        {
            // Indirect path (useGpuCull = true)
            const auto fm = renderFrameAndReadback(
                dev, renderer, *world, outImg, kExt, makeBaseViewInput(*cam0, true, false, true));
            rigidMotionIndirect = fm.motionHalfs;
            // Sample center of moved right quad: world x = 1.2 + 8*dxPerPx
            const auto uvMoved =
                render::projectWorldToUv(cam0->viewProj, {+1.2F + 8.0F * dxPerPx, 0.0F, 0.0F});
            REQUIRE(uvMoved.has_value());
            const auto sx = static_cast<std::uint32_t>(uvMoved->x * 128.0F);
            const auto sy = static_cast<std::uint32_t>(uvMoved->y * 128.0F);
            const auto pMoved = sampleMotionPixel(fm.motionHalfs, kExt.width, sx, sy);
            const auto pStill = sampleMotionPixel(fm.motionHalfs, kExt.width, 44u, 64u);
            CHECK(pMoved[3] == Catch::Approx(1.0F).margin(1e-3F));
            // Moving +8 px right => motionUV.x * 128 == -8.0 px (within <= 0.1 px!)
            CHECK(std::abs(pMoved[0] * 128.0F - (-8.0F)) <= 0.1F);
            CHECK(std::abs(pMoved[1] * 128.0F) <= 0.1F);
            CHECK(pStill[3] == Catch::Approx(1.0F).margin(1e-3F));
            CHECK(std::abs(pStill[0] * 128.0F) < 0.01F);
        }

        // 5. Object stops on next frame -> velocity immediately returns to 0!
        {
            const auto fStop = renderFrameAndReadback(
                dev, renderer, *world, outImg, kExt, makeBaseViewInput(*cam0, true, false, true));
            const auto uvMoved =
                render::projectWorldToUv(cam0->viewProj, {+1.2F + 8.0F * dxPerPx, 0.0F, 0.0F});
            REQUIRE(uvMoved.has_value());
            const auto pStop = sampleMotionPixel(
                fStop.motionHalfs,
                kExt.width,
                static_cast<std::uint32_t>(uvMoved->x * 128.0F),
                static_cast<std::uint32_t>(uvMoved->y * 128.0F));
            CHECK(pStop[3] == Catch::Approx(1.0F).margin(1e-3F));
            CHECK(std::abs(pStop[0] * 128.0F) < 0.01F);
        }

        // 6. Delete obj 100 (forces obj 200 to shift compact row index 1 -> 0!), insert new obj 300
        //    with negative scale (-1, 1, 1) and parent/child transform, plus Alpha Mask obj 400.
        const glm::mat4 negScaleModel = glm::translate(glm::mat4{1.0F}, {-1.2F, 0.0F, 0.0F}) *
                                        glm::scale(glm::mat4{1.0F}, {-1.0F, 1.0F, 1.0F});
        sceneIn.draws = {
            makeDraw(200u, quad, movedRight),    // shifted compact index, still stationary!
            makeDraw(300u, quad, negScaleModel), // brand-new object -> valid MUST be 0!
        };
        world = *render::RenderWorld::create(dev, sceneIn, world);
        {
            const auto fDel = renderFrameAndReadback(
                dev, renderer, *world, outImg, kExt, makeBaseViewInput(*cam0, true, false, false));
            const auto uv200 =
                render::projectWorldToUv(cam0->viewProj, {+1.2F + 8.0F * dxPerPx, 0.0F, 0.0F});
            REQUIRE(uv200.has_value());
            const auto p200 = sampleMotionPixel(
                fDel.motionHalfs,
                kExt.width,
                static_cast<std::uint32_t>(uv200->x * 128.0F),
                static_cast<std::uint32_t>(uv200->y * 128.0F));
            const auto p300New = sampleMotionPixel(fDel.motionHalfs, kExt.width, 44u, 64u);
            // Obj 200 matched by stable objectId despite index shift: zero velocity & valid!
            CHECK(p200[3] == Catch::Approx(1.0F).margin(1e-3F));
            CHECK(std::abs(p200[0] * 128.0F) < 0.01F);
            // Obj 300 is brand new: invalid on spawn frame!
            CHECK(p300New[3] == Catch::Approx(0.0F).margin(1e-3F));
        }

        // 7. Next frame: move negative-scale obj 300 via parent translation & restore hidden obj
        // 100
        //    + add Alpha Mask quad (right half transparent cutout -> sky valid=0, left half
        //    valid=1).
        const glm::mat4 parentShift = glm::translate(glm::mat4{1.0F}, {0.0F, 4.0F * dxPerPx, 0.0F});
        const glm::mat4 negMoved = parentShift * negScaleModel;
        const glm::mat4 maskModel = glm::translate(glm::mat4{1.0F}, {0.0F, -1.6F, 0.0F});
        sceneIn.draws = {
            makeDraw(200u, quad, movedRight),
            makeDraw(300u, quad, negMoved),
            makeDraw(
                100u, quad, glm::translate(glm::mat4{1.0F}, {0.0F, 1.6F, 0.0F})), // hide->restore
            makeDraw(400u, maskQuad, maskModel),
        };
        world = *render::RenderWorld::create(dev, sceneIn, world);
        {
            const auto fNext = renderFrameAndReadback(
                dev, renderer, *world, outImg, kExt, makeBaseViewInput(*cam0, true, false, true));
            const auto uv300 =
                render::projectWorldToUv(cam0->viewProj, {-1.2F, 4.0F * dxPerPx, 0.0F});
            const auto uv100Restored = render::projectWorldToUv(cam0->viewProj, {0.0F, 1.6F, 0.0F});
            REQUIRE(uv300.has_value());
            REQUIRE(uv100Restored.has_value());
            const auto p300 = sampleMotionPixel(
                fNext.motionHalfs,
                kExt.width,
                static_cast<std::uint32_t>(uv300->x * 128.0F),
                static_cast<std::uint32_t>(uv300->y * 128.0F));
            const auto p100 = sampleMotionPixel(
                fNext.motionHalfs,
                kExt.width,
                static_cast<std::uint32_t>(uv100Restored->x * 128.0F),
                static_cast<std::uint32_t>(uv100Restored->y * 128.0F));
            // Moved +4 px up => motionUV.y * 128 == +4.0 px!
            CHECK(p300[3] == Catch::Approx(1.0F).margin(1e-3F));
            CHECK(std::abs(p300[1] * 128.0F - 4.0F) <= 0.1F);
            // Hidden->restored obj 100 has valid == 0 on restore frame!
            CHECK(p100[3] == Catch::Approx(0.0F).margin(1e-3F));
        }

        // 7b. Next frame: Alpha Mask cutout (obj 400) has valid==1 on opaque left half and
        //     valid==0 (discarded to sky) on transparent right half.
        {
            const auto fMask = renderFrameAndReadback(
                dev, renderer, *world, outImg, kExt, makeBaseViewInput(*cam0, true, false, true));
            const auto uvMaskOpaque =
                render::projectWorldToUv(cam0->viewProj, {-0.4F, -1.6F, 0.0F});
            const auto uvMaskCutout =
                render::projectWorldToUv(cam0->viewProj, {+0.4F, -1.6F, 0.0F});
            REQUIRE(uvMaskOpaque.has_value());
            REQUIRE(uvMaskCutout.has_value());
            const auto pOpaque = sampleMotionPixel(
                fMask.motionHalfs,
                kExt.width,
                static_cast<std::uint32_t>(uvMaskOpaque->x * 128.0F),
                static_cast<std::uint32_t>(uvMaskOpaque->y * 128.0F));
            const auto pCutout = sampleMotionPixel(
                fMask.motionHalfs,
                kExt.width,
                static_cast<std::uint32_t>(uvMaskCutout->x * 128.0F),
                static_cast<std::uint32_t>(uvMaskCutout->y * 128.0F));
            CHECK(pOpaque[3] == Catch::Approx(1.0F).margin(1e-3F));
            CHECK(std::abs(pOpaque[0] * 128.0F) < 0.01F);
            CHECK(pCutout[3] == Catch::Approx(0.0F).margin(1e-3F));
        }

        // 8. Three diagnostic visualizations (Direction, Magnitude, Invalid) produce distinct,
        //    expected colors (and sky is magenta in InvalidMotion).
        const auto camPan = render::buildCameraData(makeCamera({4.0F * dxPerPx, 0.0F, 5.0F}), kExt);
        REQUIRE(camPan.has_value());
        const auto visDir = renderFrameAndReadback(
            dev,
            renderer,
            *world,
            outImg,
            kExt,
            makeBaseViewInput(
                *camPan, true, false, true, render::TemporalDebugView::MotionDirection),
            false,
            true);
        const auto visMag = renderFrameAndReadback(
            dev,
            renderer,
            *world,
            outImg,
            kExt,
            makeBaseViewInput(*cam0, true, false, true, render::TemporalDebugView::MotionMagnitude),
            false,
            true);
        const auto visInv = renderFrameAndReadback(
            dev,
            renderer,
            *world,
            outImg,
            kExt,
            makeBaseViewInput(*camPan, true, false, true, render::TemporalDebugView::InvalidMotion),
            false,
            true);
        CHECK(visDir.colorRgba != visMag.colorRgba);
        CHECK(visMag.colorRgba != visInv.colorRgba);
        // Sky corner (4, 4) in InvalidMotion is bright magenta (R high, G low, B high).
        const std::size_t skyIdx = (4u * kExt.width + 4u) * 4u;
        CHECK(visInv.colorRgba[skyIdx + 0u] > 200u);
        CHECK(visInv.colorRgba[skyIdx + 1u] < 110u);
        CHECK(visInv.colorRgba[skyIdx + 2u] > 180u);

        // 9. Odd & tiny extents (17x9, 1x1) execute cleanly with zero validation errors.
        for (const rhi::Extent2D ext : {rhi::Extent2D{17u, 9u}, rhi::Extent2D{1u, 1u}}) {
            rhi::ImageDesc tinyDesc = outDesc;
            tinyDesc.width = ext.width;
            tinyDesc.height = ext.height;
            auto tinyImg = dev.images().create(tinyDesc);
            REQUIRE(tinyImg.has_value());
            const auto tinyCam = render::buildCameraData(makeCamera({0.0F, 0.0F, 5.0F}), ext);
            REQUIRE(tinyCam.has_value());
            auto vi = makeBaseViewInput(*tinyCam, true, true, true);
            vi.renderExtent = ext;
            vi.historyKey = render::ViewHistoryKey{77u, ext.width};
            const auto r = renderFrameAndReadback(dev, renderer, *world, *tinyImg, ext, vi);
            CHECK(r.wroteMotion);
            renderer.destroyViewHistory(vi.historyKey);
            REQUIRE(dev.images().destroy(*tinyImg).has_value());
        }

        // 10. Direct vs Indirect check on identical rigid motion setup.
        renderer.destroyViewHistory(mainView);
        sceneIn.draws = {makeDraw(200u, quad, rightModel)};
        world = *render::RenderWorld::create(dev, sceneIn, world);
        static_cast<void>(renderFrameAndReadback(
            dev,
            renderer,
            *world,
            outImg,
            kExt,
            makeBaseViewInput(*cam0, true, false, false),
            false));
        sceneIn.draws = {makeDraw(200u, quad, movedRight)};
        world = *render::RenderWorld::create(dev, sceneIn, world);
        rigidMotionDirect =
            renderFrameAndReadback(
                dev, renderer, *world, outImg, kExt, makeBaseViewInput(*cam0, true, false, false))
                .motionHalfs;
        {
            const auto uvMoved =
                render::projectWorldToUv(cam0->viewProj, {+1.2F + 8.0F * dxPerPx, 0.0F, 0.0F});
            REQUIRE(uvMoved.has_value());
            const auto pDirect = sampleMotionPixel(
                rigidMotionDirect,
                kExt.width,
                static_cast<std::uint32_t>(uvMoved->x * 128.0F),
                static_cast<std::uint32_t>(uvMoved->y * 128.0F));
            CHECK(pDirect[3] == Catch::Approx(1.0F).margin(1e-3F));
            CHECK(std::abs(pDirect[0] * 128.0F - (-8.0F)) <= 0.1F);
        }

        // 11. 1080p (1920x1080) GPU camera +8 px translation precision probe (<= 0.1 px error).
        {
            constexpr rhi::Extent2D k1080p{1920u, 1080u};
            rhi::ImageDesc hdDesc = outDesc;
            hdDesc.width = k1080p.width;
            hdDesc.height = k1080p.height;
            auto hdImg = dev.images().create(hdDesc);
            REQUIRE(hdImg.has_value());
            const float halfH1080 = 5.0F * std::tan(60.0F * std::numbers::pi_v<float> / 360.0F);
            const float halfW1080 = halfH1080 * (1920.0F / 1080.0F);
            const float dx1080 = (2.0F * halfW1080) / 1920.0F;
            const auto camHd0 = render::buildCameraData(makeCamera({0.0F, 0.0F, 5.0F}), k1080p);
            const auto camHd1 =
                render::buildCameraData(makeCamera({8.0F * dx1080, 0.0F, 5.0F}), k1080p);
            REQUIRE(camHd0.has_value());
            REQUIRE(camHd1.has_value());

            const auto bigQuad = makeUnitQuadMesh(3.0F, false);
            render::StaticRenderInput hdScene{};
            hdScene.draws = {makeDraw(900u, bigQuad, glm::mat4{1.0F})};
            auto hdWorld = *render::RenderWorld::create(dev, hdScene);

            const render::ViewHistoryKey hdKey{900u, 1u};
            auto makeHdVi = [&](const render::CameraData& c) {
                auto vi = makeBaseViewInput(c, true, false, true);
                vi.renderExtent = k1080p;
                vi.viewId = hdKey.viewId;
                vi.historyKey = hdKey;
                return vi;
            };
            static_cast<void>(renderFrameAndReadback(
                dev, renderer, *hdWorld, *hdImg, k1080p, makeHdVi(*camHd0), false));
            const auto hdMoved = renderFrameAndReadback(
                dev, renderer, *hdWorld, *hdImg, k1080p, makeHdVi(*camHd1), true);
            REQUIRE(hdMoved.wroteMotion);
            // Camera translates +8 px right => static object at origin shifts -8 px on screen =>
            // motionUV = prevUV - curUV = (+8/1920, 0).
            const auto pCenter = sampleMotionPixel(hdMoved.motionHalfs, k1080p.width, 960u, 540u);
            CHECK(pCenter[3] == Catch::Approx(1.0F).margin(1e-3F));
            CHECK(std::abs(pCenter[0] * 1920.0F - 8.0F) <= 0.1F);
            CHECK(std::abs(pCenter[1] * 1080.0F) <= 0.1F);
            CHECK(pCenter[2] == Catch::Approx(5.0F).margin(0.05F));

            renderer.destroyViewHistory(hdKey);
            REQUIRE(dev.waitIdle().has_value());
            REQUIRE(dev.images().destroy(*hdImg).has_value());
        }

        // 12. Off-screen previous projection: GPU outputs MotionValidOnly (gMotion.a == 0.5)
        //     distinct from HistoryValid (1.0) and Invalid (0.0), and InvalidMotion diagnostic
        //     renders Amber (high R, mid-high G, low B).
        {
            const render::ViewHistoryKey offKey{950u, 1u};
            auto makeOffVi = [&](const render::CameraData& c, render::TemporalDebugView dbg) {
                auto vi = makeBaseViewInput(c, true, false, true, dbg);
                vi.viewId = offKey.viewId;
                vi.historyKey = offKey;
                return vi;
            };
            const glm::mat4 prevOutside =
                glm::translate(glm::mat4{1.0F}, {-halfH * 2.2F, 0.0F, 0.0F});
            const glm::mat4 curCenter = glm::mat4{1.0F};
            sceneIn.draws = {makeDraw(950u, quad, prevOutside)};
            world = *render::RenderWorld::create(dev, sceneIn, world);
            static_cast<void>(renderFrameAndReadback(
                dev,
                renderer,
                *world,
                outImg,
                kExt,
                makeOffVi(*cam0, render::TemporalDebugView::None),
                false));

            sceneIn.draws = {makeDraw(950u, quad, curCenter)};
            world = *render::RenderWorld::create(dev, sceneIn, world);
            const auto offRes = renderFrameAndReadback(
                dev,
                renderer,
                *world,
                outImg,
                kExt,
                makeOffVi(*cam0, render::TemporalDebugView::InvalidMotion),
                true,
                true);
            const auto pCenter = sampleMotionPixel(offRes.motionHalfs, kExt.width, 64u, 64u);
            // Motion math is valid (moving from left outside screen -> negative motionUV.x),
            // while gMotion.w == 0.5 flags history out-of-bounds for TA-04!
            CHECK(pCenter[0] < -0.5F);
            CHECK(pCenter[3] == Catch::Approx(0.5F).margin(1e-3F));
            const std::size_t cIdx = (64u * kExt.width + 64u) * 4u;
            CHECK(offRes.colorRgba[cIdx + 0u] > 200u); // High R
            CHECK(offRes.colorRgba[cIdx + 1u] > 140u); // Mid-high G (Amber)
            CHECK(offRes.colorRgba[cIdx + 2u] < 120u); // Low B
            renderer.destroyViewHistory(offKey);
        }

        REQUIRE(dev.waitIdle().has_value());
        REQUIRE(dev.images().destroy(outImg).has_value());
        world.reset();
        REQUIRE(renderer.close().has_value());
        harness.closeAndVerifyClean();
        return std::pair{rigidMotionIndirect, visInv.colorRgba};
    };

    const auto [heapMotion, heapVis] =
        runMotionGpuSuite("ta01-02-heap", rhi::BindingBackendPreference::Auto);
    const auto [setMotion, setVis] =
        runMotionGpuSuite("ta01-02-set13", rhi::BindingBackendPreference::DescriptorSet13);
    CHECK(heapMotion == setMotion);
    CHECK(heapVis == setVis);
}

TEST_CASE(
    "TA-03 ViewHistoryStore: physical HDR/Depth history lifecycle, multi-view isolation, "
    "commit-only publishing, cancel rollback, cut/resize/scene/recreate resets, and in-flight "
    "reuse without waitIdle",
    "[render-temporal-foundation]") {
    auto harness = RgGpuHarness::open("ta03-view-history", rhi::BindingBackendPreference::Auto);
    auto& dev = *harness.device;
    auto rendererRes = render::Renderer::create(dev, fs::path(AR_TEST_SHADER_DIR));
    REQUIRE(rendererRes.has_value());
    auto& renderer = **rendererRes;
    REQUIRE(renderer.prepareOutput(rhi::Format::Rgba8Srgb).has_value());

    constexpr rhi::Extent2D kExtA{64u, 64u};
    constexpr rhi::Extent2D kExtB{80u, 48u};
    auto createOut = [&](rhi::Extent2D ext) {
        rhi::ImageDesc d{};
        d.format = rhi::Format::Rgba8Srgb;
        d.width = ext.width;
        d.height = ext.height;
        d.usage = rhi::ImageUsage::ColorAttachment | rhi::ImageUsage::TransferSrc;
        auto r = dev.images().create(d);
        REQUIRE(r.has_value());
        return *r;
    };
    const rhi::ImageHandle outA = createOut(kExtA);
    const rhi::ImageHandle outB = createOut(kExtB);

    const auto quad = makeUnitQuadMesh(0.8F, false);
    render::StaticRenderInput sceneIn{};
    sceneIn.draws = {makeDraw(1u, quad, glm::mat4{1.0F})};
    auto world = *render::RenderWorld::create(dev, sceneIn);

    const auto camA = *render::buildCameraData(makeCamera({0.0F, 0.0F, 5.0F}), kExtA);
    const auto camB = *render::buildCameraData(makeCamera({1.0F, 0.5F, 6.0F}), kExtB);

    const render::ViewHistoryKey viewA{10u, 1u};
    const render::ViewHistoryKey viewB{20u, 1u};

    auto makeInput = [&](render::ViewHistoryKey key,
                         const render::CameraData& cam,
                         rhi::Extent2D ext,
                         std::uint64_t sceneGen,
                         bool cut,
                         bool captureHist) {
        render::ViewWorkInput vi{};
        vi.camera = cam;
        vi.viewId = key.viewId;
        vi.historyKey = key;
        vi.sceneGeneration = sceneGen;
        vi.cameraCut = cut;
        vi.renderExtent = ext;
        vi.useGpuCull = true;
        vi.indirectCapacity = 16u;
        vi.postProcess.temporal.enabled = true;
        vi.postProcess.temporal.jitterEnabled = true;
        vi.postProcess.temporal.captureHistory = captureHist;
        return vi;
    };

    auto submitSingle = [&](rhi::ImageHandle outImg,
                            const render::ViewWorkInput& vi,
                            bool waitAfterSubmit = false) {
        auto frame = render::RenderFrame::begin(renderer);
        REQUIRE(frame.has_value());
        REQUIRE(frame->prepareWorld(*world, vi).has_value());
        auto pv = frame->prepareView(vi);
        REQUIRE(pv.has_value());
        render::RenderOutputTarget t{};
        t.image = outImg;
        t.format = rhi::Format::Rgba8Srgb;
        t.extent = vi.renderExtent;
        t.finalLayout = rhi::ImageLayout::TransferSrc;
        t.isSrgbFormat = true;
        auto out = frame->appendSceneView(t, *pv);
        REQUIRE(out.has_value());
        auto sp = frame->submit();
        REQUIRE(sp.has_value());
        if (waitAfterSubmit) {
            REQUIRE(dev.queues().wait(*sp).has_value());
        }
        return *out;
    };

    // 1. First frame: FirstFrame reset, allocates 1 physical image pair, historyAge == 1.
    const auto out0 = submitSingle(outA, makeInput(viewA, camA, kExtA, 1u, false, true));
    CHECK(out0.wroteHistoryImages);
    const auto st1 = renderer.viewHistoryStats(viewA);
    CHECK(st1.exists);
    CHECK(st1.hasValidHistory);
    CHECK(st1.hasPreviousCamera);
    CHECK(st1.hasPreviousObjectTransforms);
    CHECK(st1.hasReadableColorHistory);
    CHECK(st1.hasReadableDepthHistory);
    CHECK(st1.historyAge == 1u);
    CHECK(st1.nextJitterPhase == 1u);
    CHECK(st1.lastResetReason == render::HistoryResetReason::FirstFrame);
    CHECK(st1.liveImagePairCount == 1u);
    CHECK(st1.estimatedVramBytes == std::uint64_t{64u} * 64u * 12u);

    // 2. Continuous submission without Device::waitIdle (6 frames across ring slots):
    //    image pool stays bounded <= maxFramesInFlight + 1, historyAge advances smoothly, zero sync
    //    validation errors!
    for (int f = 0; f < 6; ++f) {
        const auto o = submitSingle(outA, makeInput(viewA, camA, kExtA, 1u, false, true), false);
        CHECK(o.wroteHistoryImages);
    }
    const auto st7 = renderer.viewHistoryStats(viewA);
    CHECK(st7.historyAge == 7u);
    CHECK(st7.lastResetReason == render::HistoryResetReason::None);
    CHECK(st7.nextJitterPhase == 7u);
    CHECK(st7.liveImagePairCount <= dev.frameClock().maxFramesInFlight() + 1u);

    // 3. Cancelled frame MUST NOT advance historyAge or jitterPhase.
    {
        auto frame = render::RenderFrame::begin(renderer);
        REQUIRE(frame.has_value());
        const auto vi = makeInput(viewA, camA, kExtA, 1u, false, true);
        REQUIRE(frame->prepareWorld(*world, vi).has_value());
        auto pv = frame->prepareView(vi);
        REQUIRE(pv.has_value());
        render::RenderOutputTarget t{
            outA, rhi::Format::Rgba8Srgb, kExtA, rhi::ImageLayout::TransferSrc, true, false};
        REQUIRE(frame->appendSceneView(t, *pv).has_value());
        // Duplicate writer for same ViewHistoryKey within same frame MUST be rejected!
        auto dup = frame->appendSceneView(t, *pv);
        CHECK_FALSE(dup.has_value());
        CHECK(dup.error().category == core::ErrorCategory::InvalidState);
        frame->cancel();
    }
    const auto stAfterCancel = renderer.viewHistoryStats(viewA);
    CHECK(stAfterCancel.historyAge == 7u);
    CHECK(stAfterCancel.nextJitterPhase == 7u);

    // 4. Multi-view isolation & reversed order across frames: ViewA & ViewB stay independent.
    {
        auto submitPair = [&](bool reverseOrder) {
            auto frame = render::RenderFrame::begin(renderer);
            REQUIRE(frame.has_value());
            const auto viA = makeInput(viewA, camA, kExtA, 1u, false, true);
            const auto viB = makeInput(viewB, camB, kExtB, 1u, false, true);
            REQUIRE(frame->prepareWorld(*world, viA).has_value());
            auto pvA = frame->prepareView(viA);
            auto pvB = frame->prepareView(viB);
            REQUIRE(pvA.has_value());
            REQUIRE(pvB.has_value());
            render::RenderOutputTarget tA{
                outA, rhi::Format::Rgba8Srgb, kExtA, rhi::ImageLayout::TransferSrc, true, false};
            render::RenderOutputTarget tB{
                outB, rhi::Format::Rgba8Srgb, kExtB, rhi::ImageLayout::TransferSrc, true, false};
            if (!reverseOrder) {
                REQUIRE(frame->appendSceneView(tA, *pvA).has_value());
                REQUIRE(frame->appendSceneView(tB, *pvB).has_value());
            } else {
                REQUIRE(frame->appendSceneView(tB, *pvB).has_value());
                REQUIRE(frame->appendSceneView(tA, *pvA).has_value());
            }
            auto sp = frame->submit();
            REQUIRE(sp.has_value());
        };
        submitPair(false);
        submitPair(true);
        CHECK(renderer.viewHistoryStats(viewA).historyAge == 9u);
        CHECK(renderer.viewHistoryStats(viewB).historyAge == 2u);
    }

    // 5. Camera Cut, Scene Change, Resize, Disable Capture, and View Recreation resets.
    static_cast<void>(submitSingle(outA, makeInput(viewA, camA, kExtA, 1u, true, true)));
    CHECK(
        renderer.viewHistoryStats(viewA).lastResetReason == render::HistoryResetReason::CameraCut);
    CHECK(renderer.viewHistoryStats(viewA).historyAge == 1u);

    static_cast<void>(submitSingle(outA, makeInput(viewA, camA, kExtA, 2u, false, true)));
    CHECK(
        renderer.viewHistoryStats(viewA).lastResetReason ==
        render::HistoryResetReason::SceneChanged);
    CHECK(renderer.viewHistoryStats(viewA).historyAge == 1u);

    // Resize ViewA from kExtA to kExtB.
    static_cast<void>(submitSingle(outB, makeInput(viewA, camB, kExtB, 2u, false, true)));
    CHECK(renderer.viewHistoryStats(viewA).lastResetReason == render::HistoryResetReason::Resize);
    CHECK(renderer.viewHistoryStats(viewA).historyAge == 1u);

    // Turning off captureHistory retires physical images -> VRAM drops to 0 for viewA.
    static_cast<void>(submitSingle(outB, makeInput(viewA, camB, kExtB, 2u, false, false), true));
    CHECK(renderer.viewHistoryStats(viewA).liveImagePairCount == 0u);
    CHECK(renderer.viewHistoryStats(viewA).estimatedVramBytes == 0u);

    // Destroy viewA and recreate with same viewId=10, new incarnation=2 -> ViewRecreated.
    renderer.destroyViewHistory(viewA);
    CHECK_FALSE(renderer.viewHistoryStats(viewA).exists);
    const render::ViewHistoryKey viewARecreated{10u, 2u};
    static_cast<void>(submitSingle(outA, makeInput(viewARecreated, camA, kExtA, 2u, false, true)));
    CHECK(
        renderer.viewHistoryStats(viewARecreated).lastResetReason ==
        render::HistoryResetReason::ViewRecreated);
    CHECK(renderer.viewHistoryStats(viewARecreated).historyAge == 1u);

    // Destroy all views -> total VRAM drops to 0.
    renderer.destroyViewHistory(viewARecreated);
    renderer.destroyViewHistory(viewB);
    CHECK(renderer.activeViewHistoryCount() == 0u);
    CHECK(renderer.totalViewHistoryVramBytes() == 0u);

    REQUIRE(dev.waitIdle().has_value());
    REQUIRE(dev.images().destroy(outA).has_value());
    REQUIRE(dev.images().destroy(outB).has_value());
    world.reset();
    REQUIRE(renderer.close().has_value());
    harness.closeAndVerifyClean();
}

TEST_CASE(
    "TA-03 Closure: disabled-path zero CPU work, resize/disable cancel rollback, partial "
    "allocation failure rollback, and deferred destroyViewHistory during active frame",
    "[render-temporal-foundation]") {
    auto harness =
        RgGpuHarness::open("ta03-transaction-and-offpath", rhi::BindingBackendPreference::Auto);
    auto& dev = *harness.device;
    auto rendererRes = render::Renderer::create(dev, fs::path(AR_TEST_SHADER_DIR));
    REQUIRE(rendererRes.has_value());
    auto& renderer = **rendererRes;
    REQUIRE(renderer.prepareOutput(rhi::Format::Rgba8Srgb).has_value());

    constexpr rhi::Extent2D kExtLarge{80u, 60u};
    constexpr rhi::Extent2D kExtSmall{64u, 48u};
    auto createOut = [&](rhi::Extent2D ext) {
        rhi::ImageDesc d{};
        d.format = rhi::Format::Rgba8Srgb;
        d.width = ext.width;
        d.height = ext.height;
        d.usage = rhi::ImageUsage::ColorAttachment | rhi::ImageUsage::TransferSrc;
        auto r = dev.images().create(d);
        REQUIRE(r.has_value());
        return *r;
    };
    const rhi::ImageHandle outLarge = createOut(kExtLarge);
    const rhi::ImageHandle outSmall = createOut(kExtSmall);

    const auto quad = makeUnitQuadMesh(0.8F, false);
    render::StaticRenderInput sceneIn{};
    sceneIn.draws = {
        makeDraw(1u, quad, glm::translate(glm::mat4{1.0F}, {-1.0F, 0.0F, 0.0F})),
        makeDraw(2u, quad, glm::translate(glm::mat4{1.0F}, {0.0F, 0.0F, 0.0F})),
        makeDraw(3u, quad, glm::translate(glm::mat4{1.0F}, {+1.0F, 0.0F, 0.0F})),
    };
    auto world = *render::RenderWorld::create(dev, sceneIn);
    const auto camLarge = *render::buildCameraData(makeCamera({0.0F, 0.0F, 5.0F}), kExtLarge);
    const auto camSmall = *render::buildCameraData(makeCamera({0.0F, 0.0F, 5.0F}), kExtSmall);
    const render::ViewHistoryKey mainKey{1u, 1u};

    auto makeVi = [&](const render::CameraData& cam,
                      rhi::Extent2D ext,
                      bool temporalOn,
                      bool captureHist,
                      bool fxaaOn = false) {
        render::ViewWorkInput vi{};
        vi.camera = cam;
        vi.viewId = mainKey.viewId;
        vi.historyKey = mainKey;
        vi.sceneGeneration = 1u;
        vi.renderExtent = ext;
        vi.useGpuCull = true;
        vi.indirectCapacity = 16u;
        vi.postProcess.fxaa.enabled = fxaaOn;
        vi.postProcess.temporal.enabled = temporalOn;
        vi.postProcess.temporal.jitterEnabled = temporalOn;
        vi.postProcess.temporal.captureHistory = captureHist;
        return vi;
    };

    auto submitOne = [&](rhi::ImageHandle outImg, const render::ViewWorkInput& vi) {
        auto frame = render::RenderFrame::begin(renderer);
        REQUIRE(frame.has_value());
        REQUIRE(frame->prepareWorld(*world, vi).has_value());
        auto pv = frame->prepareView(vi);
        REQUIRE(pv.has_value());
        render::RenderOutputTarget t{
            outImg,
            rhi::Format::Rgba8Srgb,
            vi.renderExtent,
            rhi::ImageLayout::TransferSrc,
            true,
            false};
        auto out = frame->appendSceneView(t, *pv);
        REQUIRE(out.has_value());
        auto sp = frame->submit();
        REQUIRE(sp.has_value());
        return *out;
    };

    // P1-3: Disabled temporal (Off & FXAA) with valid ViewHistoryKey performs ZERO O(N) object
    //       history traversal, zero allocations, zero motion attachment, and zero history VRAM.
    for (int i = 0; i < 4; ++i) {
        const auto out =
            submitOne(outLarge, makeVi(camLarge, kExtLarge, false, false, (i % 2) == 1));
        CHECK_FALSE(out.wroteMotionVectors);
        CHECK_FALSE(out.wroteHistoryImages);
    }
    CHECK(renderer.activeViewHistoryCount() == 0u);
    CHECK(renderer.totalViewHistoryVramBytes() == 0u);
    CHECK(renderer.totalTemporalObjectHistoryCopies() == 0u);
    CHECK_FALSE(renderer.viewHistoryStats(mainKey).exists);

    // Regression C1: Initial HDR / RefDepth allocation failure leaves NO orphan entry and 0 VRAM.
#ifdef AR_ENABLE_TEST_HOOKS
    for (std::uint32_t failCall : {1u, 2u}) {
        render::detail::failNextHistoryImageCreateForTesting(failCall);
        auto frame = render::RenderFrame::begin(renderer);
        REQUIRE(frame.has_value());
        const auto vi = makeVi(camLarge, kExtLarge, true, true);
        REQUIRE(frame->prepareWorld(*world, vi).has_value());
        auto pv = frame->prepareView(vi);
        REQUIRE(pv.has_value());
        render::RenderOutputTarget t{
            outLarge,
            rhi::Format::Rgba8Srgb,
            kExtLarge,
            rhi::ImageLayout::TransferSrc,
            true,
            false};
        auto appended = frame->appendSceneView(t, *pv);
        CHECK_FALSE(appended.has_value());
        frame->cancel();
        CHECK_FALSE(renderer.viewHistoryStats(mainKey).exists);
        CHECK(renderer.totalViewHistoryVramBytes() == 0u);
    }
#endif

    // Establish published 80x60 history (2 committed frames).
    static_cast<void>(submitOne(outLarge, makeVi(camLarge, kExtLarge, true, true)));
    static_cast<void>(submitOne(outLarge, makeVi(camLarge, kExtLarge, true, true)));
    const auto pubBeforeCancel = renderer.viewHistoryStats(mainKey);
    REQUIRE(pubBeforeCancel.hasPreviousCamera);
    REQUIRE(pubBeforeCancel.hasReadableColorHistory);
    REQUIRE(pubBeforeCancel.hasReadableDepthHistory);
    REQUIRE(pubBeforeCancel.historyAge == 2u);
    const std::uint64_t vramBeforeCancel = pubBeforeCancel.estimatedVramBytes;
    REQUIRE(vramBeforeCancel > 0u);

    // Regression A: Published 80x60 -> prepare Resize 64x48 -> cancel() -> restore 80x60.
    // Prior 80x60 physical history images & age MUST remain intact!
    {
        auto frame = render::RenderFrame::begin(renderer);
        REQUIRE(frame.has_value());
        const auto viSmall = makeVi(camSmall, kExtSmall, true, true);
        REQUIRE(frame->prepareWorld(*world, viSmall).has_value());
        auto pv = frame->prepareView(viSmall);
        REQUIRE(pv.has_value());
        render::RenderOutputTarget t{
            outSmall,
            rhi::Format::Rgba8Srgb,
            kExtSmall,
            rhi::ImageLayout::TransferSrc,
            true,
            false};
        REQUIRE(frame->appendSceneView(t, *pv).has_value());
        frame->cancel();
    }
    const auto afterResizeCancel = renderer.viewHistoryStats(mainKey);
    CHECK(afterResizeCancel.hasReadableColorHistory);
    CHECK(afterResizeCancel.hasReadableDepthHistory);
    CHECK(afterResizeCancel.historyAge == 2u);
    CHECK(afterResizeCancel.estimatedVramBytes == vramBeforeCancel);
    // Resuming at original 80x60 continues seamlessly (historyAge == 3, resetReason == None).
    static_cast<void>(submitOne(outLarge, makeVi(camLarge, kExtLarge, true, true)));
    CHECK(renderer.viewHistoryStats(mainKey).historyAge == 3u);
    CHECK(renderer.viewHistoryStats(mainKey).lastResetReason == render::HistoryResetReason::None);

    // Regression C2: Partial allocation failure during Resize preserves prior 80x60 published
    //                history images and leaks zero images.
#ifdef AR_ENABLE_TEST_HOOKS
    {
        render::detail::failNextHistoryImageCreateForTesting(2u); // HDR succeeds, RefDepth fails
        auto frame = render::RenderFrame::begin(renderer);
        REQUIRE(frame.has_value());
        const auto viSmall = makeVi(camSmall, kExtSmall, true, true);
        REQUIRE(frame->prepareWorld(*world, viSmall).has_value());
        auto pv = frame->prepareView(viSmall);
        REQUIRE(pv.has_value());
        render::RenderOutputTarget t{
            outSmall,
            rhi::Format::Rgba8Srgb,
            kExtSmall,
            rhi::ImageLayout::TransferSrc,
            true,
            false};
        CHECK_FALSE(frame->appendSceneView(t, *pv).has_value());
        frame->cancel();
        const auto afterPartialFail = renderer.viewHistoryStats(mainKey);
        CHECK(afterPartialFail.hasReadableColorHistory);
        CHECK(afterPartialFail.hasReadableDepthHistory);
        CHECK(afterPartialFail.historyAge == 3u);
    }
#endif

    // Regression B: Disable captureHistory (and full temporal Off) -> cancel() -> prior physical
    //               images stay intact; only commit retires them and subsequent re-enable resets
    //               with HistoryResetReason::Disabled.
    {
        auto frame = render::RenderFrame::begin(renderer);
        REQUIRE(frame.has_value());
        const auto viOff = makeVi(camLarge, kExtLarge, true, false);
        REQUIRE(frame->prepareWorld(*world, viOff).has_value());
        auto pv = frame->prepareView(viOff);
        REQUIRE(pv.has_value());
        render::RenderOutputTarget t{
            outLarge,
            rhi::Format::Rgba8Srgb,
            kExtLarge,
            rhi::ImageLayout::TransferSrc,
            true,
            false};
        REQUIRE(frame->appendSceneView(t, *pv).has_value());
        frame->cancel();
    }
    CHECK(renderer.viewHistoryStats(mainKey).hasReadableColorHistory);
    CHECK(renderer.viewHistoryStats(mainKey).liveImagePairCount > 0u);

    // Full temporal Off cancelled -> still preserves history.
    const std::uint64_t copiesBeforeOff = renderer.totalTemporalObjectHistoryCopies();
    {
        auto frame = render::RenderFrame::begin(renderer);
        REQUIRE(frame.has_value());
        const auto viFullOff = makeVi(camLarge, kExtLarge, false, false, true);
        REQUIRE(frame->prepareWorld(*world, viFullOff).has_value());
        auto pv = frame->prepareView(viFullOff);
        REQUIRE(pv.has_value());
        render::RenderOutputTarget t{
            outLarge,
            rhi::Format::Rgba8Srgb,
            kExtLarge,
            rhi::ImageLayout::TransferSrc,
            true,
            false};
        REQUIRE(frame->appendSceneView(t, *pv).has_value());
        frame->cancel();
    }
    CHECK(renderer.totalTemporalObjectHistoryCopies() == copiesBeforeOff);
    CHECK(renderer.viewHistoryStats(mainKey).hasReadableColorHistory);

    // Full temporal Off submitted -> retires images, invalidates history, zero object copies.
    static_cast<void>(submitOne(outLarge, makeVi(camLarge, kExtLarge, false, false, true)));
    CHECK(renderer.totalTemporalObjectHistoryCopies() == copiesBeforeOff);
    const auto afterDisableCommit = renderer.viewHistoryStats(mainKey);
    CHECK_FALSE(afterDisableCommit.hasPreviousCamera);
    CHECK_FALSE(afterDisableCommit.hasReadableColorHistory);
    CHECK(afterDisableCommit.liveImagePairCount == 0u);
    CHECK(afterDisableCommit.estimatedVramBytes == 0u);
    CHECK(afterDisableCommit.lastResetReason == render::HistoryResetReason::Disabled);

    // Re-enabling after disable gap MUST report HistoryResetReason::Disabled (never stale reuse).
    static_cast<void>(submitOne(outLarge, makeVi(camLarge, kExtLarge, true, true)));
    CHECK(
        renderer.viewHistoryStats(mainKey).lastResetReason == render::HistoryResetReason::Disabled);
    CHECK(renderer.viewHistoryStats(mainKey).historyAge == 1u);

    // Regression E: Calling destroyViewHistory() during an active frame defers retirement until
    //               commit (keeping active RenderGraph handles valid), then erases cleanly.
    {
        auto frame = render::RenderFrame::begin(renderer);
        REQUIRE(frame.has_value());
        const auto vi = makeVi(camLarge, kExtLarge, true, true);
        REQUIRE(frame->prepareWorld(*world, vi).has_value());
        auto pv = frame->prepareView(vi);
        REQUIRE(pv.has_value());
        render::RenderOutputTarget t{
            outLarge,
            rhi::Format::Rgba8Srgb,
            kExtLarge,
            rhi::ImageLayout::TransferSrc,
            true,
            false};
        REQUIRE(frame->appendSceneView(t, *pv).has_value());

        renderer.destroyViewHistory(mainKey);
        CHECK(renderer.viewHistoryStats(mainKey).exists);
        CHECK(renderer.viewHistoryStats(mainKey).destroyDeferred);

        auto sp = frame->submit();
        REQUIRE(sp.has_value());
        CHECK_FALSE(renderer.viewHistoryStats(mainKey).exists);
        CHECK(renderer.totalViewHistoryVramBytes() == 0u);
    }

    // Active-frame destroy followed by cancel also erases cleanly.
    static_cast<void>(submitOne(outLarge, makeVi(camLarge, kExtLarge, true, true)));
    {
        auto frame = render::RenderFrame::begin(renderer);
        REQUIRE(frame.has_value());
        const auto vi = makeVi(camLarge, kExtLarge, true, true);
        REQUIRE(frame->prepareWorld(*world, vi).has_value());
        auto pv = frame->prepareView(vi);
        REQUIRE(pv.has_value());
        render::RenderOutputTarget t{
            outLarge,
            rhi::Format::Rgba8Srgb,
            kExtLarge,
            rhi::ImageLayout::TransferSrc,
            true,
            false};
        REQUIRE(frame->appendSceneView(t, *pv).has_value());

        renderer.destroyViewHistory(mainKey);
        CHECK(renderer.viewHistoryStats(mainKey).destroyDeferred);
        frame->cancel();
        CHECK_FALSE(renderer.viewHistoryStats(mainKey).exists);
        CHECK(renderer.totalViewHistoryVramBytes() == 0u);
    }

    REQUIRE(dev.waitIdle().has_value());
    REQUIRE(dev.images().destroy(outLarge).has_value());
    REQUIRE(dev.images().destroy(outSmall).has_value());
    world.reset();
    REQUIRE(renderer.close().has_value());
    harness.closeAndVerifyClean();
}
