#include "RenderGraphTestSupport.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <random>
#include <set>
#include <span>
#include <string>
#include <vector>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>

#include "assets/StaticAssetCache.h"
#include "core/Memory.h"
#include "frame/OcclusionHistoryStore.h"
#include "passes/geometry/HzbPass.h"
#include "support/render/HzbReference.h"
#include "render/RenderPipeline.h"
#include "render/RenderWorld.h"
#include "render/Renderer.h"
#include "render/View.h"
#include "render/frame/RenderFrame.h"
#include "render/frame/TemporalCamera.h"
#include "render/graph/BindingTrace.h"
#include "render/graph/RenderGraph.h"
#include "render/lighting/DirectionalShadow.h"
#include "rhi/Binding.h"
#include "rhi/CommandContext.h"

namespace {

gpu::FrameGpu makeFrameGpuFromCamera(const render::CameraData& cam, rhi::Extent2D extent) {
    gpu::FrameGpu f{};
    f.view = cam.view;
    f.proj = cam.proj;
    f.viewProj = cam.viewProj;
    f.invViewProj = cam.invViewProj;
    f.cameraPosAndTime[0] = cam.position.x;
    f.cameraPosAndTime[1] = cam.position.y;
    f.cameraPosAndTime[2] = cam.position.z;
    f.viewportAndInvExtent[0] = static_cast<float>(extent.width);
    f.viewportAndInvExtent[1] = static_cast<float>(extent.height);
    f.viewportAndInvExtent[2] = 1.0F / static_cast<float>(extent.width);
    f.viewportAndInvExtent[3] = 1.0F / static_cast<float>(extent.height);
    f.nearFarAndFlags[0] = cam.nearPlane;
    f.nearFarAndFlags[1] = cam.farPlane;
    f.nearFarAndFlags[2] = cam.reverseZ ? 1.0F : 0.0F;
    return f;
}

gpu::InstanceGpu makeUnitBoxInstance(
    const glm::mat4& model,
    std::array<float, 3> bmin = {-0.5F, -0.5F, -0.5F},
    std::array<float, 3> bmax = {0.5F, 0.5F, 0.5F}) {
    gpu::InstanceGpu inst{};
    inst.modelMatrix = model;
    inst.boundsMin[0] = bmin[0];
    inst.boundsMin[1] = bmin[1];
    inst.boundsMin[2] = bmin[2];
    inst.boundsMax[0] = bmax[0];
    inst.boundsMax[1] = bmax[1];
    inst.boundsMax[2] = bmax[2];
    inst.indexCount = 36u;
    return inst;
}

std::shared_ptr<ar::assets::StaticMesh> makeColoredBoxMesh(
    float hx,
    float hy,
    float hz,
    std::uint8_t r,
    std::uint8_t g,
    std::uint8_t b,
    bool doubleSided = false) {
    auto mesh = std::make_shared<ar::assets::StaticMesh>();
    struct Face {
        std::array<float, 3> n;
        std::array<std::array<float, 3>, 4> p;
    };
    const std::array<Face, 6> faces{{
        {{0, 1, 0}, {{{-hx, hy, hz}, {hx, hy, hz}, {hx, hy, -hz}, {-hx, hy, -hz}}}},
        {{0, -1, 0}, {{{-hx, -hy, -hz}, {hx, -hy, -hz}, {hx, -hy, hz}, {-hx, -hy, hz}}}},
        {{0, 0, 1}, {{{-hx, -hy, hz}, {hx, -hy, hz}, {hx, hy, hz}, {-hx, hy, hz}}}},
        {{0, 0, -1}, {{{hx, -hy, -hz}, {-hx, -hy, -hz}, {-hx, hy, -hz}, {hx, hy, -hz}}}},
        {{1, 0, 0}, {{{hx, -hy, hz}, {hx, -hy, -hz}, {hx, hy, -hz}, {hx, hy, hz}}}},
        {{-1, 0, 0}, {{{-hx, -hy, -hz}, {-hx, -hy, hz}, {-hx, hy, hz}, {-hx, hy, -hz}}}},
    }};
    constexpr std::array<std::array<float, 2>, 4> kUvs{
        {{0.F, 0.F}, {1.F, 0.F}, {1.F, 1.F}, {0.F, 1.F}}};
    for (const auto& f : faces) {
        const auto base = static_cast<std::uint32_t>(mesh->vertices.size());
        for (std::size_t i = 0u; i < 4u; ++i) {
            ar::assets::StaticVertex v{};
            v.position = f.p[i];
            v.uv = kUvs[i];
            mesh->vertices.push_back(v);
            mesh->normals.push_back(f.n);
            mesh->tangents.push_back({1.F, 0.F, 0.F, 1.F});
        }
        mesh->indices.insert(
            mesh->indices.end(), {base, base + 1u, base + 2u, base, base + 2u, base + 3u});
    }
    mesh->width = 4u;
    mesh->height = 4u;
    mesh->rgba.resize(4u * 4u * 4u, 255u);
    // Encode linear ID color via baseColorFactor so GBuffer Rgba8Unorm baseColor reads back
    // linearly without sRGB texture decoding distortion.
    mesh->material.baseColorFactor = {
        static_cast<float>(r) / 255.0F,
        static_cast<float>(g) / 255.0F,
        static_cast<float>(b) / 255.0F,
        1.0F};
    mesh->material.metallicFactor = 0.F;
    mesh->material.roughnessFactor = 0.9F;
    mesh->material.alphaMode = ar::assets::AlphaMode::Opaque;
    mesh->material.doubleSided = doubleSided;
    return mesh;
}

std::array<float, 16> makeMatArray(const glm::mat4& m) {
    std::array<float, 16> out{};
    std::memcpy(out.data(), glm::value_ptr(m), sizeof(out));
    return out;
}

} // namespace

// ============================================================================
// Pure-CPU T139 + T140 reference & adversarial counterexample tests
// ============================================================================

TEST_CASE(
    "T139-T140 pure-CPU HZB pyramid reduction and conservative occlusion counterexamples",
    "[render-hzb-cpu-reference]") {
    SECTION("Odd, single-axis, and 1919x1079 mip extents and 5x3 hand-checked reduction") {
        CHECK(render::computeHzbMipCount({1u, 1u}) == 1u);
        CHECK(render::computeHzbMipCount({1u, 7u}) == 3u);
        CHECK(render::computeHzbMipCount({5u, 3u}) == 3u);
        CHECK(render::computeHzbMipCount({17u, 9u}) == 5u);
        CHECK(render::computeHzbMipCount({1919u, 1079u}) == 11u);

        // 5x3 hand-checked reduction:
        // Row 0..2, Col 0..4; put a single 0.0 hole at bottom-right (4, 2) and near 0.95 at (0, 0).
        // Mip 1 (2x1): dst(0,0) covers x=[0,3), y=[0,3); dst(1,0) covers x=[2,5), y=[0,3).
        // Therefore dst(0,0) furthest = 0.50 (interior), dst(1,0) furthest = 0.0 (sees (4,2)!).
        // Mip 2 (1x1): furthest = 0.0, closest = 0.95.
        std::vector<float> depth(5u * 3u, 0.50F);
        depth[0u] = 0.95F;
        depth[2u * 5u + 4u] = 0.0F;

        const auto furthest = render::buildHzbPyramidCpu({5u, 3u}, depth, false);
        const auto closest = render::buildHzbPyramidCpu({5u, 3u}, depth, true);
        REQUIRE(furthest.levelCount() == 3u);
        CHECK(furthest.levelExtents[0] == rhi::Extent2D{5u, 3u});
        CHECK(furthest.levelExtents[1] == rhi::Extent2D{2u, 1u});
        CHECK(furthest.levelExtents[2] == rhi::Extent2D{1u, 1u});

        CHECK(furthest.levels[1][0] == Catch::Approx(0.50F));
        CHECK(furthest.levels[1][1] == Catch::Approx(0.0F));
        CHECK(furthest.levels[2][0] == Catch::Approx(0.0F));

        CHECK(closest.levels[1][0] == Catch::Approx(0.95F));
        CHECK(closest.levels[1][1] == Catch::Approx(0.50F));
        CHECK(closest.levels[2][0] == Catch::Approx(0.95F));
    }

    SECTION(
        "Bottom-right single background pixel & center pinhole propagate to 1x1 across odd sizes") {
        const std::array<rhi::Extent2D, 5> sizes{
            rhi::Extent2D{1u, 1u},
            rhi::Extent2D{1u, 7u},
            rhi::Extent2D{5u, 3u},
            rhi::Extent2D{17u, 9u},
            rhi::Extent2D{1919u, 1079u},
        };
        for (const auto ext : sizes) {
            const std::size_t n = static_cast<std::size_t>(ext.width) * ext.height;
            // Case A: solid wall with ONLY bottom-right pixel == 0.0 (catches odd-edge omission).
            std::vector<float> edgeHole(n, 0.80F);
            edgeHole[n - 1u] = 0.0F;
            const auto furEdge = render::buildHzbPyramidCpu(ext, edgeHole, false);
            CHECK(furEdge.levels.back()[0] == 0.0F);
            const auto cloEdge = render::buildHzbPyramidCpu(ext, edgeHole, true);
            CHECK(cloEdge.levels.back()[0] == Catch::Approx(n == 1u ? 0.0F : 0.80F));

            // Case B: center pinhole == 0.0.
            std::vector<float> centerHole(n, 0.72F);
            const std::size_t cx = ext.width / 2u;
            const std::size_t cy = ext.height / 2u;
            centerHole[cy * ext.width + cx] = 0.0F;
            const auto furCenter = render::buildHzbPyramidCpu(ext, centerHole, false);
            CHECK(furCenter.levels.back()[0] == 0.0F);

            // Case C: all background == 0.0 & all solid == 0.65.
            std::vector<float> allBg(n, 0.0F);
            CHECK(render::buildHzbPyramidCpu(ext, allBg, false).levels.back()[0] == 0.0F);
            std::vector<float> allSolid(n, 0.65F);
            CHECK(
                render::buildHzbPyramidCpu(ext, allSolid, false).levels.back()[0] ==
                Catch::Approx(0.65F));
        }

        // Non-finite and negative depths are conservatively clamped to 0.0.
        std::vector<float> badDepth = {0.8F, std::numeric_limits<float>::quiet_NaN(), 0.8F, 0.8F};
        const auto badFur = render::buildHzbPyramidCpu({2u, 2u}, badDepth, false);
        CHECK(badFur.levels[0][1] == 0.0F);
        CHECK(badFur.levels[1][0] == 0.0F);
    }

    SECTION(
        "Conservative occlusion query counterexamples: wall, pinhole, equal depth, near/neg-w, "
        "mirrored scale, TAA jitter, UV=1, and brute-force zero-false-cull fuzz") {
        constexpr rhi::Extent2D kExt{63u, 35u}; // Intentionally odd on both axes.
        render::StaticCamera sc{};
        sc.position = {0.F, 0.F, 0.F};
        sc.orientation = {0.F, 0.F, 0.F, 1.F};
        sc.verticalFovRadians = 1.04719755F; // 60 deg
        sc.nearPlane = 0.5F;
        sc.farPlane = 100.F;
        const auto cam = render::buildCameraData(sc, kExt);
        REQUIRE(cam.has_value());
        const gpu::FrameGpu frame = makeFrameGpuFromCamera(*cam, kExt);

        // Compute exact Reverse-Z depth of a plane at z = -5.0.
        const glm::vec4 wallClip = cam->viewProj * glm::vec4(0.F, 0.F, -5.F, 1.F);
        const float wallDepth = wallClip.z / wallClip.w;
        REQUIRE(wallDepth > 0.05F);
        REQUIRE(wallDepth < 0.95F);

        // 1. Solid wall at z=-5 covering entire viewport -> box behind at z=-10 is occluded.
        std::vector<float> solidWall(static_cast<std::size_t>(kExt.width) * kExt.height, wallDepth);
        const auto solidHzb = render::buildHzbPyramidCpu(kExt, solidWall, false);

        const auto behindInst =
            makeUnitBoxInstance(glm::translate(glm::mat4(1.F), glm::vec3(0.F, 0.F, -10.F)));
        const auto behindRes = render::queryHzbOcclusionCpu(solidHzb, frame, behindInst, 1u, 0.F);
        CHECK(behindRes.visibility == 0u);
        CHECK(behindRes.rejectReason == gpu::kHzbReasonOccluded);
        CHECK(behindRes.nearestDepth < behindRes.furthestDepth);

        // 2. Same box with center pinhole in the wall (4 corners still on wallDepth!) -> KEPT!
        // Specifically catches 4-corner-only sampling bugs.
        std::vector<float> holeWall = solidWall;
        holeWall[(kExt.height / 2u) * kExt.width + (kExt.width / 2u)] = 0.0F;
        const auto holeHzb = render::buildHzbPyramidCpu(kExt, holeWall, false);
        const auto holeRes = render::queryHzbOcclusionCpu(holeHzb, frame, behindInst, 1u, 0.F);
        CHECK(holeRes.visibility == 1u);
        CHECK(holeRes.rejectReason == gpu::kHzbReasonBackground);
        CHECK(holeRes.furthestDepth == 0.0F);

        // 3. Box in front of wall (z=-3) -> KEPT (VisibleDepth).
        const auto frontInst =
            makeUnitBoxInstance(glm::translate(glm::mat4(1.F), glm::vec3(0.F, 0.F, -3.F)));
        const auto frontRes = render::queryHzbOcclusionCpu(solidHzb, frame, frontInst, 1u, 0.F);
        CHECK(frontRes.visibility == 1u);
        CHECK(frontRes.rejectReason == gpu::kHzbReasonVisibleDepth);

        // 4. Equal depth (front face of box sits exactly at z = -5.0 -> nearest == wallDepth) ->
        // KEPT!
        const auto equalInst = makeUnitBoxInstance(
            glm::translate(glm::mat4(1.F), glm::vec3(0.F, 0.F, -5.5F)),
            {-0.5F, -0.5F, -0.5F},
            {0.5F, 0.5F, 0.5F});
        const auto equalRes = render::queryHzbOcclusionCpu(solidHzb, frame, equalInst, 1u, 0.F);
        CHECK(equalRes.visibility == 1u);
        CHECK(equalRes.rejectReason == gpu::kHzbReasonVisibleDepth);

        // 5. Positive depthBias pushes an occluded object across equality -> conservatively KEPT!
        const float gap = behindRes.furthestDepth - behindRes.nearestDepth;
        const auto biasedRes =
            render::queryHzbOcclusionCpu(solidHzb, frame, behindInst, 1u, gap + 1e-4F);
        CHECK(biasedRes.visibility == 1u);
        CHECK(biasedRes.rejectReason == gpu::kHzbReasonVisibleDepth);

        // 6. Camera inside AABB / crossing near plane / negative-w corner -> KEPT!
        const auto nearCrossInst =
            makeUnitBoxInstance(glm::translate(glm::mat4(1.F), glm::vec3(0.F, 0.F, -0.4F)));
        const auto nearRes = render::queryHzbOcclusionCpu(solidHzb, frame, nearCrossInst, 1u, 0.F);
        CHECK(nearRes.visibility == 1u);
        CHECK(nearRes.rejectReason == gpu::kHzbReasonNearClipOrBehind);

        const auto behindCamInst =
            makeUnitBoxInstance(glm::translate(glm::mat4(1.F), glm::vec3(0.F, 0.F, 2.0F)));
        const auto negWRes = render::queryHzbOcclusionCpu(solidHzb, frame, behindCamInst, 1u, 0.F);
        CHECK(negWRes.visibility == 1u);
        CHECK(negWRes.rejectReason == gpu::kHzbReasonNearClipOrBehind);

        // 7. Mirrored negative-determinant scale matrix behind solid wall -> accurately occluded,
        // and behind hole wall -> conservatively kept!
        const glm::mat4 mirroredModel = glm::scale(
            glm::translate(glm::mat4(1.F), glm::vec3(0.F, 0.F, -10.F)), glm::vec3(-1.F, 1.F, 1.F));
        const auto mirrorInst = makeUnitBoxInstance(mirroredModel);
        CHECK(render::queryHzbOcclusionCpu(solidHzb, frame, mirrorInst, 1u, 0.F).visibility == 0u);
        CHECK(render::queryHzbOcclusionCpu(holeHzb, frame, mirrorInst, 1u, 0.F).visibility == 1u);

        // 8. Partially off-screen box -> conservatively KEPT.
        const auto offscreenInst =
            makeUnitBoxInstance(glm::translate(glm::mat4(1.F), glm::vec3(10.F, 0.F, -10.F)));
        const auto offRes = render::queryHzbOcclusionCpu(solidHzb, frame, offscreenInst, 1u, 0.F);
        CHECK(offRes.visibility == 1u);
        CHECK(offRes.rejectReason == gpu::kHzbReasonPartialOffscreen);

        // 9. TAA jittered camera matrix query works identically with jittered FrameGpu.
        const auto jitterCam =
            render::applyCameraJitter(*cam, kExt, render::halton23JitterPixels(5u, 8u));
        const gpu::FrameGpu jitterFrame = makeFrameGpuFromCamera(jitterCam, kExt);
        CHECK(
            render::queryHzbOcclusionCpu(solidHzb, jitterFrame, behindInst, 1u, 0.F).visibility ==
            0u);
        CHECK(
            render::queryHzbOcclusionCpu(holeHzb, jitterFrame, behindInst, 1u, 0.F).visibility ==
            1u);

        // 10. UV == 1.0 boundary (u=1, v=1) with guard == 0:
        // Clamps safely into last pixel [W-1, W) x [H-1, H) without out-of-bounds access.
        // Behind solid wall (z = wallDepth * 0.5 < wallDepth) -> occluded;
        // if bottom-right pixel is background 0.0 -> conservatively kept.
        const float behindWallZ = wallDepth * 0.5F;
        gpu::FrameGpu idFrame{};
        idFrame.viewProj = glm::mat4(1.F);
        const auto uvOnePt = makeUnitBoxInstance(
            glm::mat4(1.F), {1.0F, -1.0F, behindWallZ}, {1.0F, -1.0F, behindWallZ});
        const auto uvOnePtRes = render::queryHzbOcclusionCpu(solidHzb, idFrame, uvOnePt, 0u, 0.F);
        CHECK(uvOnePtRes.visibility == 0u);
        CHECK(uvOnePtRes.rejectReason == gpu::kHzbReasonOccluded);
        CHECK(uvOnePtRes.texelBounds[2] < solidHzb.levelExtents[uvOnePtRes.selectedMip].width);
        CHECK(uvOnePtRes.texelBounds[3] < solidHzb.levelExtents[uvOnePtRes.selectedMip].height);

        std::vector<float> brHoleWall = solidWall;
        brHoleWall.back() = 0.0F;
        const auto brHoleHzb = render::buildHzbPyramidCpu(kExt, brHoleWall, false);
        const auto uvOneBrRes = render::queryHzbOcclusionCpu(brHoleHzb, idFrame, uvOnePt, 0u, 0.F);
        CHECK(uvOneBrRes.visibility == 1u);
        CHECK(uvOneBrRes.rejectReason == gpu::kHzbReasonBackground);

        // 11. Randomized brute-force invariance fuzz on odd 63x35 depth with sparse holes:
        // HZB furthestDepth must ALWAYS be <= exact brute-force min over raw Mip 0 rect (0 false
        // culls).
        std::mt19937 rng(20261228u);
        std::uniform_real_distribution<float> depthDist(0.15F, 0.85F);
        std::uniform_int_distribution<int> holeDist(0, 35);
        std::vector<float> randomDepth(static_cast<std::size_t>(kExt.width) * kExt.height);
        for (float& z : randomDepth) {
            z = (holeDist(rng) == 0) ? 0.0F : depthDist(rng);
        }
        const auto randHzb = render::buildHzbPyramidCpu(kExt, randomDepth, false);

        std::uniform_real_distribution<float> posX(-3.0F, 3.0F);
        std::uniform_real_distribution<float> posY(-1.6F, 1.6F);
        std::uniform_real_distribution<float> posZ(-25.0F, -6.0F);
        std::uniform_real_distribution<float> halfExtent(0.05F, 1.4F);
        for (int iter = 0; iter < 200; ++iter) {
            const float hx = halfExtent(rng);
            const float hy = halfExtent(rng);
            const float hz = halfExtent(rng);
            const auto inst = makeUnitBoxInstance(
                glm::translate(glm::mat4(1.F), glm::vec3(posX(rng), posY(rng), posZ(rng))),
                {-hx, -hy, -hz},
                {hx, hy, hz});
            const auto r = render::queryHzbOcclusionCpu(randHzb, frame, inst, 1u, 0.F);
            if (r.coveredTexelCount > 0u) {
                const std::array<std::uint32_t, 4> rect{
                    static_cast<std::uint32_t>(r.projectedRectPx[0]),
                    static_cast<std::uint32_t>(r.projectedRectPx[1]),
                    static_cast<std::uint32_t>(r.projectedRectPx[2]),
                    static_cast<std::uint32_t>(r.projectedRectPx[3]),
                };
                const float bruteMin = render::scanOriginalDepthMinCpu(kExt, randomDepth, rect);
                // Conservative invariant: HZB furthestDepth <= exact brute-force raw depth min!
                CHECK(r.furthestDepth <= bruteMin + 1e-6F);
                // If brute-force says visible (nearest >= bruteMin or bruteMin == 0), HZB MUST NOT
                // cull!
                if (bruteMin <= 0.0F || r.nearestDepth >= bruteMin) {
                    CHECK(r.visibility == 1u);
                }
            }
        }
    }
}

// ============================================================================
// GPU T139 + T140 dual-backend (Heap 1.4 + Set 1.3) & Sync Validation suite
// ============================================================================

TEST_CASE(
    "T139-T140 GPU HZB pyramid per-mip readback, visible-ID zero-false-cull query, Off pruning, "
    "and Heap/Set parity",
    "[render-hzb-pyramid-and-query-gpu]") {
    std::vector<gpu::HzbOcclusionResultGpu> heapDiagResults;
    gpu::HzbOcclusionSummaryGpu heapSummary{};

    for (auto backend :
         {rhi::BindingBackendPreference::Auto, rhi::BindingBackendPreference::DescriptorSet13}) {
        auto h = RgGpuHarness::open(
            backend == rhi::BindingBackendPreference::Auto ? "hzb-heap" : "hzb-set", backend);
        auto& dev = *h.device;

        // --------------------------------------------------------------------
        // Part A: Per-mip GPU readback vs CPU reference across 1x1, 1x7, 5x3,
        //         17x9, and 1919x1079 (Furthest & Closest).
        // --------------------------------------------------------------------
        {
            render::HzbPass hzbPass{};
            render::PassPrepareContext pctx(dev);
            REQUIRE(pctx.shaders().loadManifest(fs::path(AR_TEST_SHADER_DIR)).has_value());
            REQUIRE(hzbPass.prepare(pctx));
            REQUIRE(hzbPass.support().supported);

            auto cmd = dev.createCommandContext(rhi::QueueType::Graphics);
            REQUIRE(cmd.has_value());
            render::TransientBindingCache cache{};
            core::FrameLinearArena arena(1024u * 1024u, core::MemoryTag::RenderWorld);
            render::RenderGraph graph{};
            const std::array<rhi::Extent2D, 5> extents{
                rhi::Extent2D{1u, 1u},
                rhi::Extent2D{1u, 7u},
                rhi::Extent2D{5u, 3u},
                rhi::Extent2D{17u, 9u},
                rhi::Extent2D{1919u, 1079u},
            };

            for (const auto ext : extents) {
                const std::size_t n = static_cast<std::size_t>(ext.width) * ext.height;
                std::vector<float> srcDepth(n);
                for (std::uint32_t y = 0u; y < ext.height; ++y) {
                    for (std::uint32_t x = 0u; x < ext.width; ++x) {
                        const std::size_t idx = static_cast<std::size_t>(y) * ext.width + x;
                        // Deterministic varying depth in [0.25, 0.90].
                        const float v =
                            0.25F + 0.65F * static_cast<float>((x * 37u + y * 17u) % 97u) / 96.0F;
                        srcDepth[idx] = v;
                    }
                }
                // Inject single bottom-right background 0.0 and center pinhole 0.0 (for ext > 1x1).
                srcDepth[n - 1u] = 0.0F;
                if (n > 1u) {
                    srcDepth[(ext.height / 2u) * ext.width + (ext.width / 2u)] = 0.0F;
                    srcDepth[0u] = 0.96F;
                }

                const auto cpuFur = render::buildHzbPyramidCpu(ext, srcDepth, false);
                const auto cpuClo = render::buildHzbPyramidCpu(ext, srcDepth, true);

                auto upload = dev.buffers().create(
                    {static_cast<std::uint64_t>(n) * sizeof(float),
                     rhi::BufferUsage::TransferSrc,
                     rhi::MemoryDomain::CpuToGpu});
                REQUIRE(upload.has_value());
                REQUIRE(dev.buffers().write(*upload, 0u, std::as_bytes(std::span{srcDepth})));

                // Allocate readback buffer for ALL mips of Furthest + Closest.
                const std::uint32_t mipCount = cpuFur.levelCount();
                std::vector<std::uint64_t> furOffsets(mipCount);
                std::vector<std::uint64_t> cloOffsets(mipCount);
                std::uint64_t totalBytes = 0u;
                for (std::uint32_t m = 0u; m < mipCount; ++m) {
                    const std::uint64_t mipBytes =
                        static_cast<std::uint64_t>(cpuFur.levelExtents[m].width) *
                        cpuFur.levelExtents[m].height * sizeof(float);
                    furOffsets[m] = totalBytes;
                    totalBytes += mipBytes;
                    cloOffsets[m] = totalBytes;
                    totalBytes += mipBytes;
                }
                auto readback = dev.buffers().create(
                    {totalBytes, rhi::BufferUsage::TransferDst, rhi::MemoryDomain::GpuToCpu});
                REQUIRE(readback.has_value());

                REQUIRE(dev.beginFrame().has_value());
                arena.reset();
                graph.reset(arena);
                auto rgDepth = graph.createTexture("TestDepth", makeDepth2D(ext.width, ext.height));
                const render::RgBufferSyncState hostWrite{
                    rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite};
                const auto rgUp =
                    graph.importBuffer("DepthUpload", dev.buffers(), *upload, hostWrite);

                struct UploadDepthData {
                    render::RgTransferBuffer src{};
                    render::RgTransferTexture dst{};
                };
                graph.addTransferPass<UploadDepthData>(
                    "UploadTestDepth",
                    [&](render::TransferPassBuilder& b, UploadDepthData& d) {
                        auto out = b.writeTexture(
                            rgDepth, render::RgSubresourceRange::all(rhi::ImageAspect::Depth));
                        d.dst = out.token;
                        rgDepth = out.texture;
                        d.src = b.readBuffer(rgUp);
                    },
                    [ext](render::TransferContext& ctx, const UploadDepthData& d) {
                        const rhi::BufferImageCopyRegion r{
                            0u,
                            0u,
                            0u,
                            rhi::ImageAspect::Depth,
                            0u,
                            0u,
                            1u,
                            {0, 0, 0},
                            {ext.width, ext.height, 1u}};
                        ctx.copyBufferToImage(d.src, d.dst, std::span{&r, 1u});
                    });

                auto hzbOut = hzbPass.addPyramidToGraph(graph, rgDepth, true);
                REQUIRE(hzbOut.has_value());
                CHECK(hzbOut->mipCount == mipCount);

                const render::RgBufferSyncState hostRead{
                    rhi::PipelineStage::Host, rhi::AccessFlags::HostRead};
                const auto rgDst =
                    graph.importBuffer("HzbMipReadback", dev.buffers(), *readback, {}, hostRead);

                struct ReadbackData {
                    render::RgTransferTexture fur{};
                    render::RgTransferTexture clo{};
                    render::RgTransferBuffer dst{};
                };
                graph.addTransferPass<ReadbackData>(
                    "HzbReadbackAllMips",
                    [&](render::TransferPassBuilder& b, ReadbackData& d) {
                        const auto allMips =
                            render::RgSubresourceRange::mipRange(0u, mipCount, 0u, 1u);
                        d.fur = b.readTexture(hzbOut->furthest, allMips);
                        d.clo = b.readTexture(hzbOut->closest, allMips);
                        d.dst = b.writeBuffer(rgDst).token;
                    },
                    [&](render::TransferContext& ctx, const ReadbackData& d) {
                        for (std::uint32_t m = 0u; m < mipCount; ++m) {
                            const auto mExt = cpuFur.levelExtents[m];
                            const rhi::BufferImageCopyRegion rFur{
                                furOffsets[m],
                                0u,
                                0u,
                                rhi::ImageAspect::Color,
                                m,
                                0u,
                                1u,
                                {0, 0, 0},
                                {mExt.width, mExt.height, 1u}};
                            ctx.copyImageToBuffer(d.fur, d.dst, std::span{&rFur, 1u});
                            const rhi::BufferImageCopyRegion rClo{
                                cloOffsets[m],
                                0u,
                                0u,
                                rhi::ImageAspect::Color,
                                m,
                                0u,
                                1u,
                                {0, 0, 0},
                                {mExt.width, mExt.height, 1u}};
                            ctx.copyImageToBuffer(d.clo, d.dst, std::span{&rClo, 1u});
                        }
                    },
                    render::RgPassFlags::SideEffect);

                REQUIRE(graph.compile());
                auto sp = graph.executeAndSubmit(dev, **cmd, cache);
                REQUIRE(sp.has_value());
                dev.endFrame(*sp);
                REQUIRE(dev.queues().wait(*sp));
                REQUIRE(dev.buffers().invalidate(*readback));

                std::vector<float> gpuBuf(static_cast<std::size_t>(totalBytes / sizeof(float)));
                REQUIRE(
                    dev.buffers().read(*readback, 0u, std::as_writable_bytes(std::span{gpuBuf})));

                for (std::uint32_t m = 0u; m < mipCount; ++m) {
                    const std::size_t count = cpuFur.levels[m].size();
                    const std::size_t furBase =
                        static_cast<std::size_t>(furOffsets[m] / sizeof(float));
                    const std::size_t cloBase =
                        static_cast<std::size_t>(cloOffsets[m] / sizeof(float));
                    for (std::size_t i = 0u; i < count; ++i) {
                        REQUIRE(gpuBuf[furBase + i] == cpuFur.levels[m][i]);
                        REQUIRE(gpuBuf[cloBase + i] == cpuClo.levels[m][i]);
                    }
                }

                graph.clear();
                cache.clear(dev.binding());
                REQUIRE(dev.buffers().destroy(*readback));
                REQUIRE(dev.buffers().destroy(*upload));
            }
            cmd->reset();
            hzbPass.release();
        }

        // --------------------------------------------------------------------
        // Part B: Full RenderPipeline GBuffer + T139 HZB + T140 Query with
        //         visible-ID ground truth, raw-depth brute force, Off pruning,
        //         and CSM/GTAO/TAA coexistence.
        // --------------------------------------------------------------------
        {
            auto renderer = render::Renderer::create(dev, fs::path(AR_TEST_SHADER_DIR));
            REQUIRE(renderer.has_value());
            REQUIRE((*renderer)->prepareOutput(rhi::Format::Rgba8Unorm));
            REQUIRE((*renderer)->hzbSupport().supported);

            // Scene with distinct color-coded object IDs (R channel encodes 1-based slot * 30):
            // 0: Large solid occluder wall at (0, 0, -6), half (3.0, 2.5, 0.25) -> blocks center.
            // 1: Small box completely behind solid wall at (0, 0, -12), half (0.5, 0.5, 0.5) ->
            // OCCLUDED! 2: Mirrored negative-scale box completely behind solid wall at (0.6, 0,
            // -13) -> OCCLUDED! 3: Foreground visible box in front of wall at (-0.8, 0, -3.5) ->
            // VISIBLE (VisibleDepth)! 4: Slit wall left half at (+5.5, 0, -6) + gap -> box visible
            // through background gap at (+4.2, 0, -12) -> KEPT! 5: Near-plane crossing box at (0,
            // 0, -0.45) -> KEPT (NearClipOrBehind)! 6: Partially off-screen box at (-9.0, 0, -10)
            // -> KEPT (PartialOffscreen)!
            render::StaticRenderInput scene{};
            const std::array<std::uint8_t, 7> kIdRed{30u, 60u, 90u, 120u, 150u, 180u, 210u};

            scene.draws.push_back(
                {1u,
                 makeMatArray(glm::translate(glm::mat4(1.F), glm::vec3(0.F, 0.F, -6.F))),
                 makeColoredBoxMesh(2.6F, 2.2F, 0.25F, kIdRed[0], 40u, 40u),
                 true});
            scene.draws.push_back(
                {2u,
                 makeMatArray(glm::translate(glm::mat4(1.F), glm::vec3(0.F, 0.F, -12.F))),
                 makeColoredBoxMesh(0.5F, 0.5F, 0.5F, kIdRed[1], 40u, 40u),
                 true});
            scene.draws.push_back(
                {3u,
                 makeMatArray(
                     glm::scale(
                         glm::translate(glm::mat4(1.F), glm::vec3(0.5F, 0.2F, -13.F)),
                         glm::vec3(-0.45F, 0.45F, 0.45F))),
                 makeColoredBoxMesh(1.0F, 1.0F, 1.0F, kIdRed[2], 40u, 40u, true),
                 true});
            scene.draws.push_back(
                {4u,
                 makeMatArray(glm::translate(glm::mat4(1.F), glm::vec3(-0.8F, 0.F, -3.5F))),
                 makeColoredBoxMesh(0.45F, 0.45F, 0.45F, kIdRed[3], 40u, 40u),
                 true});
            scene.draws.push_back(
                {5u,
                 makeMatArray(glm::translate(glm::mat4(1.F), glm::vec3(6.8F, 0.F, -12.F))),
                 makeColoredBoxMesh(0.6F, 0.6F, 0.6F, kIdRed[4], 40u, 40u),
                 true});
            scene.draws.push_back(
                {6u,
                 makeMatArray(glm::translate(glm::mat4(1.F), glm::vec3(0.F, -3.0F, -0.45F))),
                 makeColoredBoxMesh(0.3F, 0.3F, 0.3F, kIdRed[5], 40u, 40u),
                 true});
            scene.draws.push_back(
                {7u,
                 makeMatArray(glm::translate(glm::mat4(1.F), glm::vec3(-8.5F, 0.F, -10.F))),
                 makeColoredBoxMesh(1.5F, 1.0F, 0.5F, kIdRed[6], 40u, 40u),
                 true});

            const auto sceneBounds = render::computeSceneWorldBounds(scene);
            REQUIRE(sceneBounds.has_value());

            auto world = render::RenderWorld::create(dev, scene);
            REQUIRE(world.has_value());

            constexpr std::uint32_t kW = 161u; // Odd width & height to stress real scene HZB!
            constexpr std::uint32_t kH = 91u;
            rhi::ImageDesc outDesc{};
            outDesc.format = rhi::Format::Rgba8Unorm;
            outDesc.width = kW;
            outDesc.height = kH;
            outDesc.usage = rhi::ImageUsage::ColorAttachment | rhi::ImageUsage::Sampled |
                            rhi::ImageUsage::TransferSrc;
            auto outImg = dev.images().create(outDesc);
            REQUIRE(outImg.has_value());

            render::StaticCamera sc{};
            sc.position = {0.F, 0.F, 0.F};
            sc.orientation = {0.F, 0.F, 0.F, 1.F};
            sc.verticalFovRadians = 1.04719755F;
            sc.nearPlane = 0.5F;
            sc.farPlane = 100.F;
            const auto baseCam = render::buildCameraData(sc, {kW, kH});
            REQUIRE(baseCam.has_value());

            render::DirectionalLight dirLight{};
            dirLight.direction = {0.F, -0.7071068F, -0.7071068F};
            dirLight.color = {1.F, 1.F, 1.F};
            dirLight.intensity = 4.0F;
            dirLight.castShadows = true;
            const auto singleShadow = render::buildDirectionalShadowView(*sceneBounds, dirLight);
            REQUIRE(singleShadow.has_value());

            const auto makeBaseInput = [&]() {
                render::ViewWorkInput in{};
                in.camera = *baseCam;
                in.lighting.legacyViewSpace = false;
                in.lighting.directionWorld = dirLight.direction;
                in.lighting.color = dirLight.color;
                in.lighting.intensity = dirLight.intensity;
                in.lighting.shadowEnabled = true;
                in.lighting.lightViewProj = singleShadow->lightViewProj;
                in.shadowsPipelineEnabled = true;
                in.shadowResolution = 256u;
                in.shadowSettings.mode = render::DirectionalShadowMode::Csm;
                in.shadowSettings.resolution = 256u;
                in.shadowSettings.maxDistance = 40.F;
                in.sceneBounds = *sceneBounds;
                in.useGpuCull = true;
                in.indirectCapacity = 64u;
                in.renderExtent = {kW, kH};
                return in;
            };

            // 1. Off mode: zero HZB passes in BindingTrace, capture baseline output pixels.
            std::vector<std::uint8_t> offColorPx(static_cast<std::size_t>(kW) * kH * 4u);
            {
                auto colorRb = dev.buffers().create(
                    {offColorPx.size(),
                     rhi::BufferUsage::TransferDst,
                     rhi::MemoryDomain::GpuToCpu});
                REQUIRE(colorRb.has_value());

                render::BindingTraceSession trace{};
                render::BindingTraceFilter filter{};
                filter.enabled = true;
                trace.setFilter(filter);

                auto in = makeBaseInput();
                in.hzb.mode = render::HzbDiagnosticMode::Off;

                auto rf = render::RenderFrame::begin(**renderer);
                REQUIRE(rf.has_value());
                (*renderer)->graph().setBindingTrace(&trace);
                REQUIRE(rf->prepareWorld(**world, in));
                auto pv = rf->prepareView(in);
                REQUIRE(pv.has_value());
                render::RenderOutputTarget target{};
                target.image = *outImg;
                target.format = rhi::Format::Rgba8Unorm;
                target.extent = {kW, kH};
                target.finalLayout = rhi::ImageLayout::TransferSrc;
                target.isSrgbFormat = false;
                auto pipeOut = rf->appendSceneView(target, *pv);
                REQUIRE(pipeOut.has_value());
                CHECK_FALSE(pipeOut->ranHzbPass);
                CHECK_FALSE(pipeOut->ranHzbQueryPass);
                CHECK_FALSE(pipeOut->hzbFurthest.valid());
                CHECK_FALSE(pipeOut->hzbClosest.valid());
                CHECK_FALSE(pipeOut->hzbOcclusionDiag.valid());

                auto& graph = (*renderer)->graph();
                const render::RgBufferSyncState hostRead{
                    rhi::PipelineStage::Host, rhi::AccessFlags::HostRead};
                auto dstBuf =
                    graph.importBuffer("OffColorRb", dev.buffers(), *colorRb, {}, hostRead);
                struct CopyColor {
                    render::RgTransferTexture src{};
                    render::RgTransferBuffer dst{};
                };
                graph.addTransferPass<CopyColor>(
                    "CopyOffColor",
                    [&](render::TransferPassBuilder& b, CopyColor& d) {
                        d.src = b.readTexture(pipeOut->color);
                        d.dst = b.writeBuffer(dstBuf).token;
                    },
                    [](render::TransferContext& ctx, const CopyColor& d) {
                        const rhi::BufferImageCopyRegion r{
                            0u,
                            0u,
                            0u,
                            rhi::ImageAspect::Color,
                            0u,
                            0u,
                            1u,
                            {0, 0, 0},
                            {kW, kH, 1u}};
                        ctx.copyImageToBuffer(d.src, d.dst, std::span{&r, 1u});
                    },
                    render::RgPassFlags::SideEffect);

                auto sp = rf->submit();
                REQUIRE(sp.has_value());
                (*renderer)->graph().setBindingTrace(nullptr);
                REQUIRE(dev.queues().wait(*sp));

                const auto snap = trace.latestSnapshot();
                REQUIRE(snap.has_value());
                for (const auto& p : snap->passes) {
                    CHECK(p.passName.find("Hzb") == std::string::npos);
                }
                REQUIRE(dev.buffers().invalidate(*colorRb));
                REQUIRE(dev.buffers().read(
                    *colorRb, 0u, std::as_writable_bytes(std::span{offColorPx})));
                REQUIRE(dev.buffers().destroy(*colorRb));
            }

            // 2. PyramidAndQuery + Closest + CSM + GTAO + TAA coexistence & full readback
            // verification.
            {
                const std::size_t instCount = scene.draws.size();
                auto diagRb = dev.buffers().create(
                    {instCount * sizeof(gpu::HzbOcclusionResultGpu),
                     rhi::BufferUsage::TransferDst,
                     rhi::MemoryDomain::GpuToCpu});
                auto sumRb = dev.buffers().create(
                    {sizeof(gpu::HzbOcclusionSummaryGpu),
                     rhi::BufferUsage::TransferDst,
                     rhi::MemoryDomain::GpuToCpu});
                auto depthRb = dev.buffers().create(
                    {static_cast<std::uint64_t>(kW) * kH * sizeof(float),
                     rhi::BufferUsage::TransferDst,
                     rhi::MemoryDomain::GpuToCpu});
                auto idRb = dev.buffers().create(
                    {static_cast<std::uint64_t>(kW) * kH * 4u,
                     rhi::BufferUsage::TransferDst,
                     rhi::MemoryDomain::GpuToCpu});
                auto colorRb = dev.buffers().create(
                    {static_cast<std::uint64_t>(kW) * kH * 4u,
                     rhi::BufferUsage::TransferDst,
                     rhi::MemoryDomain::GpuToCpu});
                REQUIRE(diagRb.has_value());
                REQUIRE(sumRb.has_value());
                REQUIRE(depthRb.has_value());
                REQUIRE(idRb.has_value());
                REQUIRE(colorRb.has_value());

                auto in = makeBaseInput();
                in.hzb.mode = render::HzbDiagnosticMode::PyramidAndQuery;
                in.hzb.buildClosest = true;
                in.hzb.rectGuardPixels = 1u;
                in.hzb.depthBias = 0.0F;

                auto rf = render::RenderFrame::begin(**renderer);
                REQUIRE(rf.has_value());
                REQUIRE(rf->prepareWorld(**world, in));
                auto pv = rf->prepareView(in);
                REQUIRE(pv.has_value());
                render::RenderOutputTarget target{};
                target.image = *outImg;
                target.format = rhi::Format::Rgba8Unorm;
                target.extent = {kW, kH};
                target.finalLayout = rhi::ImageLayout::TransferSrc;
                target.isSrgbFormat = false;
                auto pipeOut = rf->appendSceneView(target, *pv);
                REQUIRE(pipeOut.has_value());
                CHECK(pipeOut->ranHzbPass);
                CHECK(pipeOut->ranHzbQueryPass);
                CHECK(pipeOut->hzbFurthest.valid());
                CHECK(pipeOut->hzbClosest.valid());
                CHECK(pipeOut->hzbOcclusionDiag.valid());
                CHECK(pipeOut->hzbOcclusionSummary.valid());

                auto& graph = (*renderer)->graph();
                const render::RgBufferSyncState hostRead{
                    rhi::PipelineStage::Host, rhi::AccessFlags::HostRead};
                auto rgDiagDst = graph.importBuffer("DiagRb", dev.buffers(), *diagRb, {}, hostRead);
                auto rgSumDst = graph.importBuffer("SumRb", dev.buffers(), *sumRb, {}, hostRead);
                auto rgDepthDst =
                    graph.importBuffer("DepthRb", dev.buffers(), *depthRb, {}, hostRead);
                auto rgIdDst = graph.importBuffer("IdRb", dev.buffers(), *idRb, {}, hostRead);
                auto rgColorDst =
                    graph.importBuffer("ColorRb", dev.buffers(), *colorRb, {}, hostRead);

                struct CopyAll {
                    render::RgTransferBuffer diagSrc{}, sumSrc{};
                    render::RgTransferBuffer diagDst{}, sumDst{}, depthDst{}, idDst{}, colorDst{};
                    render::RgTransferTexture depthSrc{}, idSrc{}, colorSrc{};
                };
                graph.addTransferPass<CopyAll>(
                    "CopyHzbDiagnostics",
                    [&](render::TransferPassBuilder& b, CopyAll& d) {
                        d.diagSrc = b.readBuffer(pipeOut->hzbOcclusionDiag);
                        d.sumSrc = b.readBuffer(pipeOut->hzbOcclusionSummary);
                        d.depthSrc = b.readTexture(
                            pipeOut->gbuffer.depth,
                            render::RgSubresourceRange::all(rhi::ImageAspect::Depth));
                        d.idSrc = b.readTexture(pipeOut->gbuffer.baseColor);
                        d.colorSrc = b.readTexture(pipeOut->color);
                        d.diagDst = b.writeBuffer(rgDiagDst).token;
                        d.sumDst = b.writeBuffer(rgSumDst).token;
                        d.depthDst = b.writeBuffer(rgDepthDst).token;
                        d.idDst = b.writeBuffer(rgIdDst).token;
                        d.colorDst = b.writeBuffer(rgColorDst).token;
                    },
                    [&](render::TransferContext& ctx, const CopyAll& d) {
                        const rhi::BufferCopyRegion rDiag{
                            0u, 0u, instCount * sizeof(gpu::HzbOcclusionResultGpu)};
                        ctx.copyBuffer(d.diagSrc, d.diagDst, std::span{&rDiag, 1u});
                        const rhi::BufferCopyRegion rSum{
                            0u, 0u, sizeof(gpu::HzbOcclusionSummaryGpu)};
                        ctx.copyBuffer(d.sumSrc, d.sumDst, std::span{&rSum, 1u});
                        const rhi::BufferImageCopyRegion rDepth{
                            0u,
                            0u,
                            0u,
                            rhi::ImageAspect::Depth,
                            0u,
                            0u,
                            1u,
                            {0, 0, 0},
                            {kW, kH, 1u}};
                        ctx.copyImageToBuffer(d.depthSrc, d.depthDst, std::span{&rDepth, 1u});
                        const rhi::BufferImageCopyRegion rColor{
                            0u,
                            0u,
                            0u,
                            rhi::ImageAspect::Color,
                            0u,
                            0u,
                            1u,
                            {0, 0, 0},
                            {kW, kH, 1u}};
                        ctx.copyImageToBuffer(d.idSrc, d.idDst, std::span{&rColor, 1u});
                        ctx.copyImageToBuffer(d.colorSrc, d.colorDst, std::span{&rColor, 1u});
                    },
                    render::RgPassFlags::SideEffect);

                auto sp = rf->submit();
                REQUIRE(sp.has_value());
                REQUIRE(dev.queues().wait(*sp));

                std::vector<gpu::HzbOcclusionResultGpu> gpuResults(instCount);
                gpu::HzbOcclusionSummaryGpu gpuSummary{};
                std::vector<float> rawDepth(static_cast<std::size_t>(kW) * kH);
                std::vector<std::uint8_t> idImg(static_cast<std::size_t>(kW) * kH * 4u);
                std::vector<std::uint8_t> onColorPx(static_cast<std::size_t>(kW) * kH * 4u);
                REQUIRE(dev.buffers().invalidate(*diagRb));
                REQUIRE(dev.buffers().invalidate(*sumRb));
                REQUIRE(dev.buffers().invalidate(*depthRb));
                REQUIRE(dev.buffers().invalidate(*idRb));
                REQUIRE(dev.buffers().invalidate(*colorRb));
                REQUIRE(
                    dev.buffers().read(*diagRb, 0u, std::as_writable_bytes(std::span{gpuResults})));
                REQUIRE(dev.buffers().read(
                    *sumRb, 0u, std::as_writable_bytes(std::span{&gpuSummary, 1u})));
                REQUIRE(
                    dev.buffers().read(*depthRb, 0u, std::as_writable_bytes(std::span{rawDepth})));
                REQUIRE(dev.buffers().read(*idRb, 0u, std::as_writable_bytes(std::span{idImg})));
                REQUIRE(
                    dev.buffers().read(*colorRb, 0u, std::as_writable_bytes(std::span{onColorPx})));

                // Production draw output is byte-identical to Off mode (T140 is strictly
                // diagnostic).
                CHECK(onColorPx == offColorPx);

                // Summary accounting matches total tested instances.
                CHECK(gpuSummary.testedCount == instCount);
                CHECK(
                    gpuSummary.occludedCount + gpuSummary.visibleDepthCount +
                        gpuSummary.conservativeKeepCount ==
                    instCount);
                // Solid wall truly occludes both hidden boxes (#1 and mirrored #2)!
                CHECK(gpuSummary.occludedCount >= 2u);
                CHECK(gpuResults[1].visibility == 0u);
                CHECK(gpuResults[1].rejectReason == gpu::kHzbReasonOccluded);
                CHECK(gpuResults[2].visibility == 0u);
                CHECK(gpuResults[2].rejectReason == gpu::kHzbReasonOccluded);
                // Foreground visible box (#3), background-gap visible box (#4), near-clip (#5),
                // and partially off-screen (#6) MUST all be kept.
                CHECK(gpuResults[0].visibility == 1u);
                CHECK(gpuResults[3].visibility == 1u);
                CHECK(gpuResults[4].visibility == 1u);
                CHECK(gpuResults[5].visibility == 1u);
                CHECK(gpuResults[5].rejectReason == gpu::kHzbReasonNearClipOrBehind);
                CHECK(gpuResults[6].visibility == 1u);
                CHECK(gpuResults[6].rejectReason == gpu::kHzbReasonPartialOffscreen);

                // Ground-truth Check 1: Visible-ID image -> ZERO false culls!
                std::set<std::size_t> visibleInIdBuffer;
                for (std::size_t p = 0u; p < static_cast<std::size_t>(kW) * kH; ++p) {
                    const std::uint8_t r = idImg[p * 4u + 0u];
                    const std::uint8_t g = idImg[p * 4u + 1u];
                    if (g == 0u && r == 0u) {
                        continue; // Background
                    }
                    for (std::size_t idx = 0u; idx < kIdRed.size(); ++idx) {
                        if (std::abs(static_cast<int>(r) - static_cast<int>(kIdRed[idx])) <= 2) {
                            visibleInIdBuffer.insert(idx);
                        }
                    }
                }
                CHECK(visibleInIdBuffer.contains(0u)); // Wall visible
                CHECK(visibleInIdBuffer.contains(3u)); // Foreground box visible
                CHECK(visibleInIdBuffer.contains(4u)); // Gap box visible
                CHECK_FALSE(visibleInIdBuffer.contains(1u));
                CHECK_FALSE(visibleInIdBuffer.contains(2u));
                for (std::size_t visIdx : visibleInIdBuffer) {
                    CHECK(gpuResults[visIdx].visibility == 1u); // Zero false culls!
                }

                // Ground-truth Check 2: Raw full-resolution brute-force scan + CPU reference
                // parity!
                const auto cpuHzb = render::buildHzbPyramidCpu({kW, kH}, rawDepth, false);
                const gpu::FrameGpu cpuFrame = makeFrameGpuFromCamera(*baseCam, {kW, kH});
                for (std::size_t idx = 0u; idx < instCount; ++idx) {
                    if (gpuResults[idx].coveredTexelCount > 0u) {
                        const std::array<std::uint32_t, 4> rect{
                            static_cast<std::uint32_t>(gpuResults[idx].projectedRectPx[0]),
                            static_cast<std::uint32_t>(gpuResults[idx].projectedRectPx[1]),
                            static_cast<std::uint32_t>(gpuResults[idx].projectedRectPx[2]),
                            static_cast<std::uint32_t>(gpuResults[idx].projectedRectPx[3]),
                        };
                        const float bruteMin =
                            render::scanOriginalDepthMinCpu({kW, kH}, rawDepth, rect);
                        CHECK(gpuResults[idx].furthestDepth <= bruteMin + 1e-6F);
                    }
                    // Compare against CPU query on identical model + local AABB.
                    const auto& mesh = *scene.draws[idx].mesh;
                    std::array<float, 3> bmin{1e30F, 1e30F, 1e30F};
                    std::array<float, 3> bmax{-1e30F, -1e30F, -1e30F};
                    for (const auto& v : mesh.vertices) {
                        for (std::size_t a = 0u; a < 3u; ++a) {
                            bmin[a] = std::min(bmin[a], v.position[a]);
                            bmax[a] = std::max(bmax[a], v.position[a]);
                        }
                    }
                    const auto cpuInst = makeUnitBoxInstance(
                        glm::make_mat4(scene.draws[idx].modelMatrix.data()), bmin, bmax);
                    const auto cpuRes =
                        render::queryHzbOcclusionCpu(cpuHzb, cpuFrame, cpuInst, 1u, 0.0F, true);
                    CHECK(gpuResults[idx].visibility == cpuRes.visibility);
                    CHECK(gpuResults[idx].rejectReason == cpuRes.rejectReason);
                    CHECK(gpuResults[idx].selectedMip == cpuRes.selectedMip);
                    CHECK(
                        gpuResults[idx].furthestDepth ==
                        Catch::Approx(cpuRes.furthestDepth).margin(1e-5F));
                }

                // Dual-backend Heap 1.4 vs Set 1.3 parity.
                if (heapDiagResults.empty()) {
                    heapDiagResults = gpuResults;
                    heapSummary = gpuSummary;
                } else {
                    CHECK(gpuSummary.testedCount == heapSummary.testedCount);
                    CHECK(gpuSummary.occludedCount == heapSummary.occludedCount);
                    CHECK(gpuSummary.visibleDepthCount == heapSummary.visibleDepthCount);
                    CHECK(gpuSummary.conservativeKeepCount == heapSummary.conservativeKeepCount);
                    REQUIRE(gpuResults.size() == heapDiagResults.size());
                    for (std::size_t idx = 0u; idx < gpuResults.size(); ++idx) {
                        CHECK(gpuResults[idx].visibility == heapDiagResults[idx].visibility);
                        CHECK(gpuResults[idx].rejectReason == heapDiagResults[idx].rejectReason);
                        CHECK(gpuResults[idx].selectedMip == heapDiagResults[idx].selectedMip);
                        CHECK(
                            gpuResults[idx].furthestDepth ==
                            Catch::Approx(heapDiagResults[idx].furthestDepth).margin(1e-5F));
                    }
                }

                REQUIRE(dev.buffers().destroy(*diagRb));
                REQUIRE(dev.buffers().destroy(*sumRb));
                REQUIRE(dev.buffers().destroy(*depthRb));
                REQUIRE(dev.buffers().destroy(*idRb));
                REQUIRE(dev.buffers().destroy(*colorRb));
            }

            // 3. Coexistence check: HZB + GTAO + CSM + TAA Jitter in one frame without Sync2
            // errors.
            {
                auto in = makeBaseInput();
                in.camera = render::applyCameraJitter(
                    *baseCam, {kW, kH}, render::halton23JitterPixels(2u, 8u));
                in.postProcess.gtao.enabled = true;
                in.postProcess.gtao.depthMips = true;
                in.postProcess.aaMode = render::AntiAliasingMode::Taa;
                in.hzb.mode = render::HzbDiagnosticMode::PyramidAndQuery;
                in.hzb.buildClosest = false;

                auto rf = render::RenderFrame::begin(**renderer);
                REQUIRE(rf.has_value());
                REQUIRE(rf->prepareWorld(**world, in));
                auto pv = rf->prepareView(in);
                REQUIRE(pv.has_value());
                render::RenderOutputTarget target{};
                target.image = *outImg;
                target.format = rhi::Format::Rgba8Unorm;
                target.extent = {kW, kH};
                target.finalLayout = rhi::ImageLayout::TransferSrc;
                target.isSrgbFormat = false;
                auto pipeOut = rf->appendSceneView(target, *pv);
                REQUIRE(pipeOut.has_value());
                CHECK(pipeOut->ranHzbPass);
                CHECK(pipeOut->ranHzbQueryPass);
                CHECK(pipeOut->ranCsm);
                CHECK(pipeOut->ranTaaPass);
                auto sp = rf->submit();
                REQUIRE(sp.has_value());
                REQUIRE(dev.queues().wait(*sp));
            }

            REQUIRE((*renderer)->close());
            renderer->reset();
            world->reset();
            REQUIRE(dev.images().destroy(*outImg));
        }

        h.closeAndVerifyClean();
    }
}

namespace {

std::shared_ptr<ar::assets::StaticMesh> makeAlphaMaskFenceMesh(
    float hx, float hy, float hz, std::uint8_t r, std::uint8_t g, std::uint8_t b) {
    auto mesh = makeColoredBoxMesh(hx, hy, hz, r, g, b, true);
    // 4x4 checkerboard alpha texture: center 2x2 pixels are transparent (alpha=0) so a box behind
    // the fence remains visible through the hole.
    mesh->width = 4u;
    mesh->height = 4u;
    mesh->rgba.assign(4u * 4u * 4u, 255u);
    for (std::uint32_t y = 1u; y <= 2u; ++y) {
        for (std::uint32_t x = 1u; x <= 2u; ++x) {
            mesh->rgba[(y * 4u + x) * 4u + 3u] = 0u;
        }
    }
    mesh->material.alphaMode = ar::assets::AlphaMode::Mask;
    mesh->material.alphaCutoff = 0.5F;
    return mesh;
}

std::shared_ptr<ar::assets::StaticMesh> makeTransparentBoxMesh(
    float hx, float hy, float hz, std::uint8_t r, std::uint8_t g, std::uint8_t b) {
    auto mesh = makeColoredBoxMesh(hx, hy, hz, r, g, b, true);
    mesh->material.baseColorFactor[3] = 0.45F;
    mesh->material.alphaMode = ar::assets::AlphaMode::Blend;
    return mesh;
}

} // namespace

// ============================================================================
// T141: DepthPrepass (Mode B) & Current-Frame GPU HZB Occlusion Cull (Mode C)
// ============================================================================

TEST_CASE(
    "T141 DepthPrepass and CurrentFrame HZB GPU occlusion cull match Mode A pixels with Alpha "
    "Mask, Blend, CSM, ghost-depth guard, and DebugVis",
    "[render-hzb-depth-prepass-and-cull-gpu]") {
    for (auto backend :
         {rhi::BindingBackendPreference::Auto, rhi::BindingBackendPreference::DescriptorSet13}) {
        auto h = RgGpuHarness::open(
            backend == rhi::BindingBackendPreference::Auto ? "hzb-t141-heap" : "hzb-t141-set",
            backend);
        auto& dev = *h.device;

        auto renderer = render::Renderer::create(dev, fs::path(AR_TEST_SHADER_DIR));
        REQUIRE(renderer.has_value());
        REQUIRE((*renderer)->prepareOutput(rhi::Format::Rgba8Unorm));
        REQUIRE((*renderer)->hzbSupport().supported);

        render::StaticRenderInput scene{};
        // 0: Solid opaque wall covering left/center screen.
        scene.draws.push_back(
            {101u,
             makeMatArray(glm::translate(glm::mat4(1.F), glm::vec3(-1.2F, 0.F, -6.F))),
             makeColoredBoxMesh(2.5F, 2.2F, 0.25F, 180u, 80u, 60u),
             true});
        // 1: Small box completely behind solid wall -> OCCLUDED in Mode C.
        scene.draws.push_back(
            {102u,
             makeMatArray(glm::translate(glm::mat4(1.F), glm::vec3(-1.2F, 0.F, -12.F))),
             makeColoredBoxMesh(0.45F, 0.45F, 0.45F, 60u, 220u, 80u),
             true});
        // 2: Mirrored negative-scale box behind solid wall -> OCCLUDED in Mode C.
        scene.draws.push_back(
            {103u,
             makeMatArray(
                 glm::scale(
                     glm::translate(glm::mat4(1.F), glm::vec3(-0.7F, 0.3F, -13.F)),
                     glm::vec3(-0.45F, 0.45F, 0.45F))),
             makeColoredBoxMesh(1.0F, 1.0F, 1.0F, 90u, 190u, 230u, true),
             true});
        // 3: Alpha Mask fence on right side with transparent 2x2 center hole.
        scene.draws.push_back(
            {104u,
             makeMatArray(glm::translate(glm::mat4(1.F), glm::vec3(2.8F, 0.F, -6.F))),
             makeAlphaMaskFenceMesh(1.1F, 1.1F, 0.05F, 220u, 200u, 50u),
             true});
        // 4: Bright box behind Alpha Mask fence center hole -> MUST stay VISIBLE (zero false cull).
        scene.draws.push_back(
            {105u,
             makeMatArray(glm::translate(glm::mat4(1.F), glm::vec3(2.8F, 0.F, -9.5F))),
             makeColoredBoxMesh(0.4F, 0.4F, 0.4F, 40u, 250u, 240u),
             true});
        // 5: Foreground transparent Blend glass panel -> must NOT write prepass depth.
        scene.draws.push_back(
            {106u,
             makeMatArray(glm::translate(glm::mat4(1.F), glm::vec3(2.8F, 0.F, -4.0F))),
             makeTransparentBoxMesh(0.7F, 0.7F, 0.05F, 200u, 80u, 220u),
             false});
        // 6: Floor receiving directional CSM shadow from occluded/offscreen casters.
        scene.draws.push_back(
            {107u,
             makeMatArray(glm::translate(glm::mat4(1.F), glm::vec3(0.F, -2.5F, -8.F))),
             makeColoredBoxMesh(10.0F, 0.1F, 10.0F, 150u, 150u, 150u),
             true});

        const auto sceneBounds = render::computeSceneWorldBounds(scene);
        REQUIRE(sceneBounds.has_value());
        auto world = render::RenderWorld::create(dev, scene);
        REQUIRE(world.has_value());

        constexpr std::uint32_t kW = 161u;
        constexpr std::uint32_t kH = 91u;
        rhi::ImageDesc outDesc{};
        outDesc.format = rhi::Format::Rgba8Unorm;
        outDesc.width = kW;
        outDesc.height = kH;
        outDesc.usage = rhi::ImageUsage::ColorAttachment | rhi::ImageUsage::Sampled |
                        rhi::ImageUsage::TransferSrc;
        auto outImg = dev.images().create(outDesc);
        REQUIRE(outImg.has_value());

        render::StaticCamera sc{};
        sc.position = {0.F, 0.F, 0.F};
        sc.orientation = {0.F, 0.F, 0.F, 1.F};
        sc.verticalFovRadians = 1.04719755F;
        sc.nearPlane = 0.5F;
        sc.farPlane = 100.F;
        const auto baseCam = render::buildCameraData(sc, {kW, kH});
        REQUIRE(baseCam.has_value());

        render::DirectionalLight dirLight{};
        dirLight.direction = {0.F, -0.7071068F, -0.7071068F};
        dirLight.color = {1.F, 1.F, 1.F};
        dirLight.intensity = 4.0F;
        dirLight.castShadows = true;
        const auto singleShadow = render::buildDirectionalShadowView(*sceneBounds, dirLight);
        REQUIRE(singleShadow.has_value());

        const auto renderMode = [&](render::OcclusionCullingMode mode,
                                    render::HzbDebugView dbg = render::HzbDebugView::None,
                                    bool withTaaGtao = false) {
            struct Captured {
                std::vector<std::uint8_t> color;
                std::vector<float> depth;
                gpu::HzbCullStatsGpu stats{};
                bool hasStats = false;
                render::RenderPipelineOutputs pipeOut{};
            } cap{};
            cap.color.resize(static_cast<std::size_t>(kW) * kH * 4u);
            cap.depth.resize(static_cast<std::size_t>(kW) * kH);

            auto colorRb = dev.buffers().create(
                {cap.color.size(), rhi::BufferUsage::TransferDst, rhi::MemoryDomain::GpuToCpu});
            auto depthRb = dev.buffers().create(
                {cap.depth.size() * sizeof(float),
                 rhi::BufferUsage::TransferDst,
                 rhi::MemoryDomain::GpuToCpu});
            auto statsRb = dev.buffers().create(
                {sizeof(gpu::HzbCullStatsGpu),
                 rhi::BufferUsage::TransferDst,
                 rhi::MemoryDomain::GpuToCpu});
            REQUIRE(colorRb.has_value());
            REQUIRE(depthRb.has_value());
            REQUIRE(statsRb.has_value());

            render::ViewWorkInput in{};
            in.camera = withTaaGtao ? render::applyCameraJitter(
                                          *baseCam, {kW, kH}, render::halton23JitterPixels(3u, 8u))
                                    : *baseCam;
            in.lighting.legacyViewSpace = false;
            in.lighting.directionWorld = dirLight.direction;
            in.lighting.color = dirLight.color;
            in.lighting.intensity = dirLight.intensity;
            in.lighting.shadowEnabled = true;
            in.lighting.lightViewProj = singleShadow->lightViewProj;
            in.shadowsPipelineEnabled = true;
            in.shadowResolution = 256u;
            in.shadowSettings.mode = render::DirectionalShadowMode::Csm;
            in.shadowSettings.resolution = 256u;
            in.shadowSettings.maxDistance = 40.F;
            in.sceneBounds = *sceneBounds;
            in.useGpuCull = true;
            in.indirectCapacity = 64u;
            in.renderExtent = {kW, kH};
            in.hzb.cullingMode = mode;
            in.hzb.debugView = dbg;
            if (withTaaGtao) {
                in.postProcess.gtao.enabled = true;
                in.postProcess.aaMode = render::AntiAliasingMode::Taa;
            }

            auto rf = render::RenderFrame::begin(**renderer);
            REQUIRE(rf.has_value());
            REQUIRE(rf->prepareWorld(**world, in));
            auto pv = rf->prepareView(in);
            REQUIRE(pv.has_value());
            render::RenderOutputTarget target{};
            target.image = *outImg;
            target.format = rhi::Format::Rgba8Unorm;
            target.extent = {kW, kH};
            target.finalLayout = rhi::ImageLayout::TransferSrc;
            target.isSrgbFormat = false;
            auto pipeOut = rf->appendSceneView(target, *pv);
            REQUIRE(pipeOut.has_value());
            cap.pipeOut = *pipeOut;
            cap.hasStats = pipeOut->hzbCullStats.valid();

            auto& graph = (*renderer)->graph();
            const render::RgBufferSyncState hostRead{
                rhi::PipelineStage::Host, rhi::AccessFlags::HostRead};
            auto rgColor = graph.importBuffer("T141ColorRb", dev.buffers(), *colorRb, {}, hostRead);
            auto rgDepth = graph.importBuffer("T141DepthRb", dev.buffers(), *depthRb, {}, hostRead);
            auto rgStats = graph.importBuffer("T141StatsRb", dev.buffers(), *statsRb, {}, hostRead);

            struct CopyData {
                render::RgTransferTexture colorSrc{}, depthSrc{};
                render::RgTransferBuffer statsSrc{};
                render::RgTransferBuffer colorDst{}, depthDst{}, statsDst{};
                bool copyStats = false;
            };
            graph.addTransferPass<CopyData>(
                "CopyT141Outputs",
                [&](render::TransferPassBuilder& b, CopyData& d) {
                    d.colorSrc = b.readTexture(pipeOut->color);
                    d.depthSrc = b.readTexture(
                        pipeOut->gbuffer.depth,
                        render::RgSubresourceRange::all(rhi::ImageAspect::Depth));
                    d.colorDst = b.writeBuffer(rgColor).token;
                    d.depthDst = b.writeBuffer(rgDepth).token;
                    d.copyStats = pipeOut->hzbCullStats.valid();
                    if (d.copyStats) {
                        d.statsSrc = b.readBuffer(pipeOut->hzbCullStats);
                        d.statsDst = b.writeBuffer(rgStats).token;
                    }
                },
                [](render::TransferContext& ctx, const CopyData& d) {
                    const rhi::BufferImageCopyRegion rc{
                        0u, 0u, 0u, rhi::ImageAspect::Color, 0u, 0u, 1u, {0, 0, 0}, {kW, kH, 1u}};
                    const rhi::BufferImageCopyRegion rd{
                        0u, 0u, 0u, rhi::ImageAspect::Depth, 0u, 0u, 1u, {0, 0, 0}, {kW, kH, 1u}};
                    ctx.copyImageToBuffer(d.colorSrc, d.colorDst, std::span{&rc, 1u});
                    ctx.copyImageToBuffer(d.depthSrc, d.depthDst, std::span{&rd, 1u});
                    if (d.copyStats) {
                        const rhi::BufferCopyRegion rs{0u, 0u, sizeof(gpu::HzbCullStatsGpu)};
                        ctx.copyBuffer(d.statsSrc, d.statsDst, std::span{&rs, 1u});
                    }
                },
                render::RgPassFlags::SideEffect);

            auto sp = rf->submit();
            REQUIRE(sp.has_value());
            REQUIRE(dev.queues().wait(*sp));
            REQUIRE(dev.buffers().invalidate(*colorRb));
            REQUIRE(dev.buffers().invalidate(*depthRb));
            REQUIRE(dev.buffers().read(*colorRb, 0u, std::as_writable_bytes(std::span{cap.color})));
            REQUIRE(dev.buffers().read(*depthRb, 0u, std::as_writable_bytes(std::span{cap.depth})));
            if (cap.hasStats) {
                REQUIRE(dev.buffers().invalidate(*statsRb));
                REQUIRE(dev.buffers().read(
                    *statsRb, 0u, std::as_writable_bytes(std::span{&cap.stats, 1u})));
            }
            REQUIRE(dev.buffers().destroy(*colorRb));
            REQUIRE(dev.buffers().destroy(*depthRb));
            REQUIRE(dev.buffers().destroy(*statsRb));
            return cap;
        };

        // 1. Compare Mode A (FrustumOnly), Mode B (DepthPrepass), Mode C (HzbCurrentFrame).
        const auto resA = renderMode(render::OcclusionCullingMode::FrustumOnly);
        const auto resB = renderMode(render::OcclusionCullingMode::DepthPrepass);
        const auto resC = renderMode(render::OcclusionCullingMode::HzbCurrentFrame);

        CHECK_FALSE(resA.pipeOut.ranDepthPrepass);
        CHECK_FALSE(resA.pipeOut.ranHzbPass);
        CHECK(resB.pipeOut.ranDepthPrepass);
        CHECK_FALSE(resB.pipeOut.ranHzbPass);
        CHECK(resC.pipeOut.ranDepthPrepass);
        CHECK(resC.pipeOut.ranHzbPass);
        CHECK(resC.pipeOut.ranHzbCullPass);
        CHECK(resC.pipeOut.ranCsm);
        CHECK(resC.pipeOut.ranTransparentPass);
        CHECK(resC.pipeOut.additionalHzbMemoryBytes > 0u);

        // Exact pixel & depth parity across Mode A, B, and C (includes Alpha Mask hole, Blend
        // glass, and CSM shadows -> zero false culls, zero ghost depth).
        CHECK(resB.depth == resA.depth);
        CHECK(resC.depth == resA.depth);
        CHECK(resB.color == resA.color);
        CHECK(resC.color == resA.color);

        // Mode C actually culled the 2 hidden boxes behind the solid wall!
        REQUIRE(resC.hasStats);
        CHECK(
            resC.stats.totalInstances == 6u); // 6 opaque/mask instances (Blend is separate bucket)
        CHECK(resC.stats.occlusionCulled >= 2u);
        CHECK(resC.stats.finalVisible + resC.stats.occlusionCulled == resC.stats.frustumVisible);
        CHECK(resC.stats.finalVisible < resC.stats.frustumVisible);

        // 2. Ghost-depth guard: indirect capacity < instanceCount MUST be rejected cleanly!
        {
            render::ViewWorkInput badIn{};
            badIn.camera = *baseCam;
            badIn.lighting.legacyViewSpace = false;
            badIn.lighting.directionWorld = dirLight.direction;
            badIn.lighting.color = dirLight.color;
            badIn.lighting.intensity = dirLight.intensity;
            badIn.shadowsPipelineEnabled = false;
            badIn.useGpuCull = true;
            badIn.indirectCapacity = 2u; // Too small for 6 instances!
            badIn.renderExtent = {kW, kH};
            badIn.hzb.cullingMode = render::OcclusionCullingMode::HzbCurrentFrame;

            auto rf = render::RenderFrame::begin(**renderer);
            REQUIRE(rf.has_value());
            REQUIRE(rf->prepareWorld(**world, badIn));
            auto pv = rf->prepareView(badIn);
            REQUIRE(pv.has_value());
            render::RenderOutputTarget target{};
            target.image = *outImg;
            target.format = rhi::Format::Rgba8Unorm;
            target.extent = {kW, kH};
            target.finalLayout = rhi::ImageLayout::TransferSrc;
            auto rejected = rf->appendSceneView(target, *pv);
            CHECK_FALSE(rejected.has_value());
            rf->cancel();
        }

        // 3. Mode C + TAA + GTAO + CSM coexistence without Sync2 errors.
        const auto resCoexist = renderMode(
            render::OcclusionCullingMode::HzbCurrentFrame, render::HzbDebugView::None, true);
        CHECK(resCoexist.pipeOut.ranHzbCullPass);
        CHECK(resCoexist.pipeOut.ranTaaPass);
        CHECK(resCoexist.pipeOut.ranCsm);

        // 4. T143 HZB DebugVis views produce valid non-empty visualization frames.
        for (auto dbgView :
             {render::HzbDebugView::FurthestMip,
              render::HzbDebugView::ClosestMip,
              render::HzbDebugView::QueryStatus,
              render::HzbDebugView::SelectedMipHeatmap}) {
            const auto vis = renderMode(render::OcclusionCullingMode::HzbCurrentFrame, dbgView);
            CHECK(vis.pipeOut.hzbDebugVis.valid());
            std::uint64_t sum = 0u;
            for (std::uint8_t ch : vis.color) {
                sum += ch;
            }
            CHECK(sum > 0u);
        }

        // 5. Zero-instance empty scene in Mode C executes cleanly without dispatch errors.
        {
            render::StaticRenderInput emptyScene{};
            auto emptyWorld = render::RenderWorld::create(dev, emptyScene);
            REQUIRE(emptyWorld.has_value());
            render::ViewWorkInput in{};
            in.camera = *baseCam;
            in.lighting.legacyViewSpace = false;
            in.shadowsPipelineEnabled = false;
            in.useGpuCull = true;
            in.indirectCapacity = 16u;
            in.renderExtent = {kW, kH};
            in.hzb.cullingMode = render::OcclusionCullingMode::HzbCurrentFrame;

            auto rf = render::RenderFrame::begin(**renderer);
            REQUIRE(rf.has_value());
            REQUIRE(rf->prepareWorld(**emptyWorld, in));
            auto pv = rf->prepareView(in);
            REQUIRE(pv.has_value());
            render::RenderOutputTarget target{};
            target.image = *outImg;
            target.format = rhi::Format::Rgba8Unorm;
            target.extent = {kW, kH};
            target.finalLayout = rhi::ImageLayout::TransferSrc;
            auto ok = rf->appendSceneView(target, *pv);
            REQUIRE(ok.has_value());
            auto sp = rf->submit();
            REQUIRE(sp.has_value());
            REQUIRE(dev.queues().wait(*sp));
        }

        // 6. DebugVis >256 inspectedInstanceIndex regression: instance #265 (>= 256 cap) must still
        // receive independent white border highlight without scanning all instances per pixel.
        {
            render::StaticRenderInput bigScene{};
            bigScene.camera = sc;
            bigScene.draws.reserve(270u);
            const auto boxMesh = makeColoredBoxMesh(0.6F, 0.6F, 0.6F, 220u, 180u, 60u);
            for (std::uint32_t i = 0u; i < 270u; ++i) {
                const float x = (i == 265u) ? 0.0F : -20.0F;
                const float z = (i == 265u) ? -5.0F : -15.0F;
                bigScene.draws.push_back(
                    {static_cast<std::uint64_t>(i + 1u),
                     makeMatArray(glm::translate(glm::mat4(1.F), glm::vec3(x, 0.F, z))),
                     boxMesh,
                     true});
            }
            auto bigWorld = render::RenderWorld::create(dev, bigScene);
            REQUIRE(bigWorld.has_value());

            const auto renderInspect = [&](std::uint32_t inspectIdx) {
                std::vector<std::uint8_t> rgba(static_cast<std::size_t>(kW) * kH * 4u, 0u);
                auto rb = dev.buffers().create(
                    {rgba.size(), rhi::BufferUsage::TransferDst, rhi::MemoryDomain::GpuToCpu});
                REQUIRE(rb.has_value());
                render::ViewWorkInput in{};
                in.camera = *baseCam;
                in.lighting.legacyViewSpace = false;
                in.shadowsPipelineEnabled = false;
                in.useGpuCull = true;
                in.indirectCapacity = 300u;
                in.renderExtent = {kW, kH};
                in.hzb.cullingMode = render::OcclusionCullingMode::HzbCurrentFrame;
                in.hzb.debugView = render::HzbDebugView::QueryStatus;
                in.hzb.inspectedInstanceIndex = inspectIdx;
                auto rf = render::RenderFrame::begin(**renderer);
                REQUIRE(rf.has_value());
                REQUIRE(rf->prepareWorld(**bigWorld, in));
                auto pv = rf->prepareView(in);
                REQUIRE(pv.has_value());
                render::RenderOutputTarget target{};
                target.image = *outImg;
                target.format = rhi::Format::Rgba8Unorm;
                target.extent = {kW, kH};
                target.finalLayout = rhi::ImageLayout::TransferSrc;
                auto out = rf->appendSceneView(target, *pv);
                REQUIRE(out.has_value());
                auto& graph = (*renderer)->graph();
                const render::RgBufferSyncState hostRead{
                    rhi::PipelineStage::Host, rhi::AccessFlags::HostRead};
                auto rgRb = graph.importBuffer("InspectRb", dev.buffers(), *rb, {}, hostRead);
                struct CopyD {
                    render::RgTransferTexture src{};
                    render::RgTransferBuffer dst{};
                };
                graph.addTransferPass<CopyD>(
                    "CopyInspectVis",
                    [&](render::TransferPassBuilder& b, CopyD& d) {
                        d.src = b.readTexture(out->color);
                        d.dst = b.writeBuffer(rgRb).token;
                    },
                    [](render::TransferContext& ctx, const CopyD& d) {
                        const rhi::BufferImageCopyRegion r{
                            0u,
                            0u,
                            0u,
                            rhi::ImageAspect::Color,
                            0u,
                            0u,
                            1u,
                            {0, 0, 0},
                            {kW, kH, 1u}};
                        ctx.copyImageToBuffer(d.src, d.dst, std::span{&r, 1u});
                    },
                    render::RgPassFlags::SideEffect);
                auto sp = rf->submit();
                REQUIRE(sp.has_value());
                REQUIRE(dev.queues().wait(*sp));
                REQUIRE(dev.buffers().invalidate(*rb));
                REQUIRE(dev.buffers().read(*rb, 0u, std::as_writable_bytes(std::span{rgba})));
                REQUIRE(dev.buffers().destroy(*rb));
                return rgba;
            };

            const auto withoutInspect = renderInspect(UINT32_MAX);
            const auto withInspect265 = renderInspect(265u);
            CHECK(withInspect265 != withoutInspect);
        }

        REQUIRE((*renderer)->close());
        renderer->reset();
        world->reset();
        REQUIRE(dev.images().destroy(*outImg));
        h.closeAndVerifyClean();
    }
}

// ============================================================================
// T142: Two-Pass Occlusion Culling (steady culling, same-frame door reveal,
//       moved/new/recreated objects, TAA jitter stability, cancel/cut/multi-view)
// ============================================================================

TEST_CASE(
    "T142 Two-Pass Occlusion Culling: steady prepass skip, same-frame reveal, moved/new "
    "conservative keep, TAA jitter stability, cancel and multi-view isolation",
    "[render-hzb-twopass-occlusion-gpu]") {
    for (auto backend :
         {rhi::BindingBackendPreference::Auto, rhi::BindingBackendPreference::DescriptorSet13}) {
        auto h = RgGpuHarness::open(
            backend == rhi::BindingBackendPreference::Auto ? "hzb-t142-heap" : "hzb-t142-set",
            backend);
        auto& dev = *h.device;

        auto renderer = render::Renderer::create(dev, fs::path(AR_TEST_SHADER_DIR));
        REQUIRE(renderer.has_value());
        REQUIRE((*renderer)->prepareOutput(rhi::Format::Rgba8Unorm));

        auto wallMesh = makeColoredBoxMesh(2.6F, 2.2F, 0.25F, 180u, 80u, 60u);
        auto hiddenMeshA = makeColoredBoxMesh(0.5F, 0.5F, 0.5F, 60u, 220u, 80u);
        auto hiddenMeshB = makeColoredBoxMesh(0.5F, 0.5F, 0.5F, 80u, 140u, 240u);
        auto frontMesh = makeColoredBoxMesh(0.45F, 0.45F, 0.45F, 240u, 200u, 50u);

        render::StaticRenderInput scene{};
        // 1: Movable "door/wall" blocking center
        scene.draws.push_back(
            {1u,
             makeMatArray(glm::translate(glm::mat4(1.F), glm::vec3(0.F, 0.F, -6.F))),
             wallMesh,
             true});
        // 2 & 3: Hidden boxes behind the door/wall
        scene.draws.push_back(
            {2u,
             makeMatArray(glm::translate(glm::mat4(1.F), glm::vec3(-0.6F, 0.F, -12.F))),
             hiddenMeshA,
             true});
        scene.draws.push_back(
            {3u,
             makeMatArray(glm::translate(glm::mat4(1.F), glm::vec3(0.6F, 0.F, -12.F))),
             hiddenMeshB,
             true});
        // 4: Foreground visible box
        scene.draws.push_back(
            {4u,
             makeMatArray(glm::translate(glm::mat4(1.F), glm::vec3(0.F, -1.5F, -3.5F))),
             frontMesh,
             true});

        auto world = render::RenderWorld::create(dev, scene);
        REQUIRE(world.has_value());

        constexpr std::uint32_t kW = 161u;
        constexpr std::uint32_t kH = 91u;
        rhi::ImageDesc outDesc{};
        outDesc.format = rhi::Format::Rgba8Unorm;
        outDesc.width = kW;
        outDesc.height = kH;
        outDesc.usage = rhi::ImageUsage::ColorAttachment | rhi::ImageUsage::Sampled |
                        rhi::ImageUsage::TransferSrc;
        auto outImg = dev.images().create(outDesc);
        REQUIRE(outImg.has_value());

        render::StaticCamera sc{};
        sc.position = {0.F, 0.F, 0.F};
        sc.orientation = {0.F, 0.F, 0.F, 1.F};
        sc.verticalFovRadians = 1.04719755F;
        sc.nearPlane = 0.5F;
        sc.farPlane = 100.F;
        const auto baseCam = render::buildCameraData(sc, {kW, kH});
        REQUIRE(baseCam.has_value());

        struct PlainCullStats {
            std::uint32_t totalInstances = 0u;
            std::uint32_t frustumVisible = 0u;
            std::uint32_t occlusionCulled = 0u;
            std::uint32_t conservativeVisible = 0u;
            std::uint32_t mainVisible = 0u;
            std::uint32_t retested = 0u;
            std::uint32_t recovered = 0u;
            std::uint32_t finalVisible = 0u;
        };
        static_assert(sizeof(PlainCullStats) == sizeof(gpu::HzbCullStatsGpu));

        struct StepOut {
            std::vector<std::uint8_t> color;
            PlainCullStats stats{};
            bool hasStats = false;
        };

        const auto runFrame = [&](render::OcclusionCullingMode mode,
                                  render::ViewHistoryKey key,
                                  const render::CameraData& cam,
                                  bool cameraCut = false,
                                  bool cancelBeforeSubmit = false,
                                  std::uint64_t sceneGen = 1u) {
            StepOut out{};
            out.color.resize(static_cast<std::size_t>(kW) * kH * 4u);
            auto colorRb = dev.buffers().create(
                {out.color.size(), rhi::BufferUsage::TransferDst, rhi::MemoryDomain::GpuToCpu});
            auto statsRb = dev.buffers().create(
                {sizeof(gpu::HzbCullStatsGpu),
                 rhi::BufferUsage::TransferDst,
                 rhi::MemoryDomain::GpuToCpu});
            REQUIRE(colorRb.has_value());
            REQUIRE(statsRb.has_value());

            render::ViewWorkInput in{};
            in.camera = cam;
            in.lighting.legacyViewSpace = false;
            in.shadowsPipelineEnabled = false;
            in.useGpuCull = true;
            in.indirectCapacity = 32u;
            in.renderExtent = {kW, kH};
            in.viewId = key.viewId;
            in.historyKey = key;
            in.sceneGeneration = sceneGen;
            in.cameraCut = cameraCut;
            in.hzb.cullingMode = mode;

            auto rf = render::RenderFrame::begin(**renderer);
            REQUIRE(rf.has_value());
            REQUIRE(rf->prepareWorld(**world, in));
            auto pv = rf->prepareView(in);
            REQUIRE(pv.has_value());
            render::RenderOutputTarget target{};
            target.image = *outImg;
            target.format = rhi::Format::Rgba8Unorm;
            target.extent = {kW, kH};
            target.finalLayout = rhi::ImageLayout::TransferSrc;
            auto pipeOut = rf->appendSceneView(target, *pv);
            REQUIRE(pipeOut.has_value());
            out.hasStats = pipeOut->hzbCullStats.valid();

            if (cancelBeforeSubmit) {
                rf->cancel();
                REQUIRE(dev.buffers().destroy(*colorRb));
                REQUIRE(dev.buffers().destroy(*statsRb));
                return out;
            }

            auto& graph = (*renderer)->graph();
            const render::RgBufferSyncState hostRead{
                rhi::PipelineStage::Host, rhi::AccessFlags::HostRead};
            auto rgColor = graph.importBuffer("T142ColorRb", dev.buffers(), *colorRb, {}, hostRead);
            auto rgStats = graph.importBuffer("T142StatsRb", dev.buffers(), *statsRb, {}, hostRead);
            struct CopyD {
                render::RgTransferTexture colorSrc{};
                render::RgTransferBuffer statsSrc{}, colorDst{}, statsDst{};
                bool hasStats = false;
            };
            graph.addTransferPass<CopyD>(
                "CopyT142",
                [&](render::TransferPassBuilder& b, CopyD& d) {
                    d.colorSrc = b.readTexture(pipeOut->color);
                    d.colorDst = b.writeBuffer(rgColor).token;
                    d.hasStats = pipeOut->hzbCullStats.valid();
                    if (d.hasStats) {
                        d.statsSrc = b.readBuffer(pipeOut->hzbCullStats);
                        d.statsDst = b.writeBuffer(rgStats).token;
                    }
                },
                [](render::TransferContext& ctx, const CopyD& d) {
                    const rhi::BufferImageCopyRegion rc{
                        0u, 0u, 0u, rhi::ImageAspect::Color, 0u, 0u, 1u, {0, 0, 0}, {kW, kH, 1u}};
                    ctx.copyImageToBuffer(d.colorSrc, d.colorDst, std::span{&rc, 1u});
                    if (d.hasStats) {
                        const rhi::BufferCopyRegion rs{0u, 0u, sizeof(gpu::HzbCullStatsGpu)};
                        ctx.copyBuffer(d.statsSrc, d.statsDst, std::span{&rs, 1u});
                    }
                },
                render::RgPassFlags::SideEffect);

            auto sp = rf->submit();
            REQUIRE(sp.has_value());
            REQUIRE(dev.queues().wait(*sp));
            REQUIRE(dev.buffers().invalidate(*colorRb));
            REQUIRE(dev.buffers().read(*colorRb, 0u, std::as_writable_bytes(std::span{out.color})));
            if (out.hasStats) {
                REQUIRE(dev.buffers().invalidate(*statsRb));
                REQUIRE(dev.buffers().read(
                    *statsRb, 0u, std::as_writable_bytes(std::span{&out.stats, 1u})));
            }
            REQUIRE(dev.buffers().destroy(*colorRb));
            REQUIRE(dev.buffers().destroy(*statsRb));
            return out;
        };

        const render::ViewHistoryKey kViewA{1u, 1u};
        const render::ViewHistoryKey kViewB{2u, 1u};

        // Reference Mode A with wall closed.
        const auto refClosed = runFrame(render::OcclusionCullingMode::FrustumOnly, {}, *baseCam);

        // Frame 1 (cold start): all 4 visible instances go to Main, Stage 3 marks #2 & #3 occluded.
        const auto f1 = runFrame(render::OcclusionCullingMode::HzbTwoPass, kViewA, *baseCam);
        REQUIRE(f1.hasStats);
        CHECK(f1.stats.mainVisible == 4u);
        CHECK(f1.stats.retested == 0u);
        CHECK(f1.color == refClosed.color);

        // Frame 2 (steady state): #2 & #3 skip Main DepthPrepass -> enter Retest & stay occluded!
        const auto f2 = runFrame(render::OcclusionCullingMode::HzbTwoPass, kViewA, *baseCam);
        REQUIRE(f2.hasStats);
        CHECK(f2.stats.mainVisible == 2u);
        CHECK(f2.stats.retested == 2u);
        CHECK(f2.stats.occlusionCulled == 2u);
        CHECK(f2.stats.recovered == 0u);
        CHECK(f2.stats.finalVisible == 2u);
        CHECK(f2.color == refClosed.color);

        // Frame 3 (TAA jitter phase change): MUST NOT invalidate Two-Pass history!
        const auto jitterCam =
            render::applyCameraJitter(*baseCam, {kW, kH}, render::halton23JitterPixels(4u, 8u));
        const auto f3 = runFrame(render::OcclusionCullingMode::HzbTwoPass, kViewA, jitterCam);
        CHECK(f3.stats.mainVisible == 2u);
        CHECK(f3.stats.retested == 2u);
        CHECK(f3.stats.occlusionCulled == 2u);

        // Multi-view isolation: View B cold starts independently while View A keeps its history!
        const auto fViewB = runFrame(render::OcclusionCullingMode::HzbTwoPass, kViewB, *baseCam);
        CHECK(fViewB.stats.mainVisible == 4u);
        CHECK(fViewB.stats.retested == 0u);

        // Cancelled frame with cameraCut MUST NOT corrupt View A's published history!
        static_cast<void>(
            runFrame(render::OcclusionCullingMode::HzbTwoPass, kViewA, *baseCam, true, true));

        // Frame 4 (DOOR OPEN / WALL REMOVED): hidden #2 & #3 MUST be recovered THIS EXACT FRAME!
        render::StaticSceneDelta openDoor{};
        openDoor.upserts.push_back(
            {1u,
             makeMatArray(glm::translate(glm::mat4(1.F), glm::vec3(0.F, 12.F, -6.F))),
             wallMesh,
             true});
        REQUIRE((*world)->applyDelta(openDoor));

        const auto refOpen = runFrame(render::OcclusionCullingMode::FrustumOnly, {}, *baseCam);
        CHECK(refOpen.color != refClosed.color); // Sanity: opening door actually exposes boxes!

        const auto f4 = runFrame(render::OcclusionCullingMode::HzbTwoPass, kViewA, *baseCam);
        REQUIRE(f4.hasStats);
        // Because wall moved, stable objectId #1 was forced to Main; #2 & #3 were in Retest and
        // recovered THIS SAME FRAME!
        CHECK(f4.stats.retested == 2u);
        CHECK(f4.stats.recovered == 2u);
        CHECK(f4.stats.occlusionCulled == 0u);
        CHECK(f4.color == refOpen.color); // Zero 1-frame pop-in lag!

        // Frame 5 (close door again + move object #2): moved object #2 forced to Main
        // conservatively.
        render::StaticSceneDelta closeAndMove{};
        closeAndMove.upserts.push_back(
            {1u,
             makeMatArray(glm::translate(glm::mat4(1.F), glm::vec3(0.F, 0.F, -6.F))),
             wallMesh,
             true});
        closeAndMove.upserts.push_back(
            {2u,
             makeMatArray(glm::translate(glm::mat4(1.F), glm::vec3(-0.4F, 0.F, -12.F))),
             hiddenMeshA,
             true});
        REQUIRE((*world)->applyDelta(closeAndMove));
        // Frame 5a re-establishes occlusion; Frame 5b verifies cameraCut resets history cleanly.
        static_cast<void>(runFrame(render::OcclusionCullingMode::HzbTwoPass, kViewA, *baseCam));
        const auto fCut =
            runFrame(render::OcclusionCullingMode::HzbTwoPass, kViewA, *baseCam, true);
        CHECK(fCut.stats.retested == 0u);
        CHECK(fCut.stats.mainVisible == 4u);

        // BLOCK-02 regression: Mode D with invalid ViewHistoryKey and non-zero instances must
        // compile and render cleanly using transient overwrite CurVisibility (no uninit-read fail).
        {
            const auto fNoKey = runFrame(
                render::OcclusionCullingMode::HzbTwoPass, render::ViewHistoryKey{}, *baseCam);
            REQUIRE(fNoKey.hasStats);
            CHECK(fNoKey.stats.mainVisible == 4u);
            CHECK(fNoKey.stats.retested == 0u);
            CHECK(fNoKey.color == refClosed.color);
        }

        // BLOCK-03 regression: changing unjittered projection (FOV change at same extent, no
        // cameraCut) MUST invalidate Two-Pass history so stale projection grouping is not reused.
        {
            static_cast<void>(runFrame(render::OcclusionCullingMode::HzbTwoPass, kViewA, *baseCam));
            const auto fSteady =
                runFrame(render::OcclusionCullingMode::HzbTwoPass, kViewA, *baseCam);
            CHECK(fSteady.stats.retested == 2u);

            render::StaticCamera narrowCam = sc;
            narrowCam.verticalFovRadians = glm::radians(42.0F);
            const auto narrowData = render::buildCameraData(narrowCam, {kW, kH});
            REQUIRE(narrowData.has_value());
            const auto fProjChanged =
                runFrame(render::OcclusionCullingMode::HzbTwoPass, kViewA, *narrowData);
            REQUIRE(fProjChanged.hasStats);
            CHECK(fProjChanged.stats.retested == 0u);
            CHECK(fProjChanged.stats.mainVisible == fProjChanged.stats.frustumVisible);
        }

        // R06 regression: multi-frame in-flight submissions without intermediate GPU waits,
        // interleaved cancelFrame, and deferred destroyViewHistory during an active frame.
        {
            std::vector<rhi::SyncPoint> inFlight;
            for (int i = 0; i < 3; ++i) {
                render::ViewWorkInput wi{};
                wi.camera = *baseCam;
                wi.lighting.legacyViewSpace = false;
                wi.shadowsPipelineEnabled = false;
                wi.useGpuCull = true;
                wi.indirectCapacity = 32u;
                wi.renderExtent = {kW, kH};
                wi.viewId = kViewA.viewId;
                wi.historyKey = kViewA;
                wi.sceneGeneration = 1u;
                wi.hzb.cullingMode = render::OcclusionCullingMode::HzbTwoPass;
                auto rf = render::RenderFrame::begin(**renderer);
                REQUIRE(rf.has_value());
                REQUIRE(rf->prepareWorld(**world, wi));
                auto pv = rf->prepareView(wi);
                REQUIRE(pv.has_value());
                render::RenderOutputTarget target{};
                target.image = *outImg;
                target.format = rhi::Format::Rgba8Unorm;
                target.extent = {kW, kH};
                target.finalLayout = rhi::ImageLayout::TransferSrc;
                auto pipeOut = rf->appendSceneView(target, *pv);
                REQUIRE(pipeOut.has_value());
                if (i == 1) {
                    rf->cancel();
                    continue;
                }
                if (i == 2) {
                    // Destroy while frame is active: must defer until submit completes.
                    (*renderer)->destroyViewHistory(kViewA);
                }
                auto sp = rf->submit();
                REQUIRE(sp.has_value());
                inFlight.push_back(*sp);
            }
            for (const auto& sp : inFlight) {
                REQUIRE(dev.queues().wait(sp));
            }
            CHECK((*renderer)->totalOcclusionHistoryVramBytes() > 0u); // kViewB still alive
        }

        // Deferred destroyViewHistory while no crash or leak on close.
        (*renderer)->destroyViewHistory(kViewA);
        (*renderer)->destroyViewHistory(kViewB);
        CHECK((*renderer)->totalOcclusionHistoryVramBytes() == 0u);

        REQUIRE((*renderer)->close());
        renderer->reset();
        world->reset();
        REQUIRE(dev.images().destroy(*outImg));
        h.closeAndVerifyClean();
    }
}

TEST_CASE(
    "T140 BLOCK-01 large-world-translation projection matches raster order without false occlusion",
    "[render-hzb-cpu-reference]") {
    namespace render = ar::render;
    namespace gpu = ar::gpu;

    // Independent counterexample from review: camera & model translated to X = 1,048,576,
    // tight local AABB [0.186, 0.189], 1920-wide viewport, occluder covering only [1138..1142]
    // (where premultiplied viewProj*model would erroneously shrink the projected box).
    constexpr std::uint32_t kW = 1920u;
    constexpr std::uint32_t kH = 16u;
    std::vector<float> baseDepth(static_cast<std::size_t>(kW) * kH, 0.0F);
    for (std::uint32_t y = 0u; y < kH; ++y) {
        for (std::uint32_t x = 1136u; x <= 1144u; ++x) {
            baseDepth[static_cast<std::size_t>(y) * kW + x] = 0.85F;
        }
    }
    const auto pyr = render::buildHzbPyramidCpu({kW, kH}, baseDepth, false);

    gpu::FrameGpu frame{};
    const float kShift = 1048576.0F;
    const glm::mat4 view = glm::translate(glm::mat4(1.0F), glm::vec3(-kShift, 0.0F, 0.0F));
    // Reverse-Z unit-focal perspective (near=0.1, far=100, fovX=90deg => P[0][0]=1).
    glm::mat4 proj(0.0F);
    proj[0][0] = 1.0F;
    proj[1][1] = 1.0F;
    proj[2][2] = 0.1F / (100.0F - 0.1F);
    proj[2][3] = -1.0F;
    proj[3][2] = (100.0F * 0.1F) / (100.0F - 0.1F);
    frame.view = view;
    frame.proj = proj;
    frame.viewProj = proj * view;

    gpu::InstanceGpu inst{};
    inst.modelMatrix = glm::translate(glm::mat4(1.0F), glm::vec3(kShift, 0.0F, -1.0F));
    inst.boundsMin = glm::vec4(0.186F, -0.05F, -0.01F, 0.0F);
    inst.boundsMax = glm::vec4(0.189F, 0.05F, 0.01F, 0.0F);

    const auto res = render::queryHzbOcclusionCpu(pyr, frame, inst, 1u, 1e-5F, true);
    // Must NEVER be false-occluded by the narrow [1136..1144] blocker.
    CHECK(res.visibility == 1u);
}

TEST_CASE(
    "A3-perf OcclusionHistoryStore flat double-buffered table avoids steady-state reallocations "
    "and preserves dynamic edit/duplicate/abort invariants",
    "[render-hzb-twopass-occlusion-gpu]") {
    auto h =
        RgGpuHarness::open("occlusion-history-flat-table", rhi::BindingBackendPreference::Auto);
    auto& dev = *h.device;

    {
        render::OcclusionHistoryStore store(dev);
        const render::ViewHistoryKey key{91u, 1u};
        const glm::mat4 proj =
            glm::perspectiveRH_ZO(glm::radians(60.0F), 16.0F / 9.0F, 200.0F, 0.1F);

        constexpr std::uint32_t kCount = 5000u;
        std::vector<gpu::InstanceGpu> instances(kCount);
        std::vector<std::uint64_t> objectIds(kCount);
        std::vector<gpu::MaterialGpu> materials(2u);
        materials[0].flagsAndMeta = glm::uvec4(0u, 0u, 1u, 0u);
        materials[1].flagsAndMeta = glm::uvec4(1u, 1u, 2u, 0u);

        for (std::uint32_t i = 0u; i < kCount; ++i) {
            objectIds[i] = 1000ull + i;
            instances[i].modelMatrix = glm::translate(
                glm::mat4(1.0F), glm::vec3(static_cast<float>(i % 100u), 0.0F, -10.0F));
            instances[i].boundsMin = glm::vec4(-0.5F, -0.5F, -0.5F, 0.0F);
            instances[i].boundsMax = glm::vec4(0.5F, 0.5F, 0.5F, 0.0F);
            instances[i].firstIndex = 0u;
            instances[i].indexCount = 36u;
            instances[i].vertexOffset = 0;
            instances[i].materialIndex = 0u;
        }

        const auto runFrame = [&](std::uint32_t frameSlot,
                                  const std::vector<gpu::InstanceGpu>& insts,
                                  const std::vector<std::uint64_t>& ids,
                                  bool abortFrame = false) {
            auto lease = store.beginView(
                render::OcclusionHistoryBeginRequest{
                    .key = key,
                    .frameSlot = frameSlot,
                    .gpuInstanceCount = static_cast<std::uint32_t>(insts.size()),
                    .sceneGeneration = 1u,
                    .extent = {320u, 180u},
                    .unjitteredProj = proj,
                    .currentInstances = insts,
                    .currentObjectIds = ids,
                    .currentMaterials = materials,
                });
            REQUIRE(lease.has_value());
            if (abortFrame) {
                store.abortPendingFrame();
            } else {
                store.commitPendingFrame(rhi::SyncPoint{});
            }
            return *lease;
        };

        // Warm up both double-buffered FlatRecordTables (2 frames).
        const auto l0 = runFrame(0u, instances, objectIds);
        CHECK_FALSE(l0.hasValidHistory);
        const auto l1 = runFrame(1u, instances, objectIds);
        CHECK(l1.hasValidHistory);
        const std::uint64_t reallocsAfterWarmup = store.recordTableReallocCount();
        CHECK(reallocsAfterWarmup == 2u);

        // 20 steady-state frames: MUST incur ZERO heap reallocations in FlatRecordTable.
        for (std::uint32_t f = 2u; f < 22u; ++f) {
            const auto lf = runFrame(f % 4u, instances, objectIds);
            CHECK(lf.hasValidHistory);
        }
        CHECK(store.recordTableReallocCount() == reallocsAfterWarmup);

        // Abort frame with modified transform MUST NOT corrupt published records.
        auto movedInsts = instances;
        movedInsts[5].modelMatrix = glm::translate(glm::mat4(1.0F), glm::vec3(99.0F, 0.0F, -10.0F));
        static_cast<void>(runFrame(2u, movedInsts, objectIds, true));

        // Next frame with original instances still matches index 5 -> prevIndex 5.
        const auto lAfterAbort = runFrame(3u, instances, objectIds);
        std::vector<std::uint32_t> slotMap(kCount, 0u);
        REQUIRE(dev.buffers().read(
            lAfterAbort.prevSlotMapBuffer,
            0u,
            std::as_writable_bytes(std::span{slotMap.data(), slotMap.size()})));
        CHECK(slotMap[5] == 5u);

        // Dynamic edits: swap indices 0 & 1, move index 2, change material on index 3,
        // and inject duplicate objectId at indices 10 & 11.
        auto editedInsts = instances;
        auto editedIds = objectIds;
        std::swap(editedInsts[0], editedInsts[1]);
        std::swap(editedIds[0], editedIds[1]);
        editedInsts[2].modelMatrix =
            glm::translate(glm::mat4(1.0F), glm::vec3(-50.0F, 0.0F, -5.0F));
        editedInsts[3].materialIndex = 1u;
        editedIds[11] = editedIds[10];

        const auto lEdited = runFrame(0u, editedInsts, editedIds);
        REQUIRE(dev.buffers().read(
            lEdited.prevSlotMapBuffer,
            0u,
            std::as_writable_bytes(std::span{slotMap.data(), slotMap.size()})));
        CHECK(slotMap[0] == 1u);                         // Swapped stably tracks old slot 1
        CHECK(slotMap[1] == 0u);                         // Swapped stably tracks old slot 0
        CHECK(slotMap[2] == gpu::kTwoPassForceMainSlot); // Moved -> forced Main
        CHECK(slotMap[3] == gpu::kTwoPassForceMainSlot); // Material changed -> forced Main

        // Following frame sees duplicate objectId from lEdited -> conservatively forced Main.
        const auto lAfterDup = runFrame(1u, editedInsts, editedIds);
        REQUIRE(dev.buffers().read(
            lAfterDup.prevSlotMapBuffer,
            0u,
            std::as_writable_bytes(std::span{slotMap.data(), slotMap.size()})));
        CHECK(slotMap[10] == gpu::kTwoPassForceMainSlot);
        CHECK(slotMap[11] == gpu::kTwoPassForceMainSlot);
        CHECK(store.recordTableReallocCount() == reallocsAfterWarmup);

        store.destroyView(key);
        CHECK(store.activeViewCount() == 0u);
    }

    h.closeAndVerifyClean();
}
