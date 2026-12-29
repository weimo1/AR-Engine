#include "RenderGraphTestSupport.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>

#include "assets/StaticAssetCache.h"
#include "core/Memory.h"
#include "frame/ShadowRangeHistoryStore.h"
#include "passes/lighting/CascadePreparePass.h"
#include "passes/lighting/SceneDepthRangePass.h"
#include "support/render/SdsmReference.h"
#include "render/RenderPipeline.h"
#include "render/RenderWorld.h"
#include "render/Renderer.h"
#include "render/View.h"
#include "render/frame/RenderFrame.h"
#include "render/frame/TemporalCamera.h"
#include "render/frame/ViewPreparation.h"
#include "render/graph/BindingTrace.h"
#include "render/graph/RenderGraph.h"
#include "render/lighting/DirectionalShadow.h"
#include "rhi/Binding.h"
#include "rhi/CommandContext.h"

namespace {

render::CameraData makeReverseZCamera(
    glm::vec3 eye,
    glm::vec3 target,
    float fovDeg = 60.0F,
    float aspect = 16.0F / 9.0F,
    float nearP = 0.1F,
    float farP = 200.0F) {
    render::CameraData cam{};
    cam.view = glm::lookAtRH(eye, target, glm::vec3(0.0F, 1.0F, 0.0F));
    cam.proj = glm::perspectiveRH_ZO(glm::radians(fovDeg), aspect, farP, nearP);
    cam.viewProj = cam.proj * cam.view;
    cam.invViewProj = glm::inverse(cam.viewProj);
    cam.unjitteredProj = cam.proj;
    cam.unjitteredViewProj = cam.viewProj;
    cam.cullViewProj = cam.viewProj;
    cam.position = eye;
    cam.nearPlane = nearP;
    cam.farPlane = farP;
    cam.reverseZ = true;
    cam.frustum = ar::core::Frustum::fromViewProjectionReverseZ(cam.viewProj);
    return cam;
}

float linearDepthToReverseZ(const render::CameraData& cam, float linearDepth) {
    const glm::vec4 clip = cam.unjitteredProj * glm::vec4(0.0F, 0.0F, -linearDepth, 1.0F);
    return clip.z / clip.w;
}

std::shared_ptr<ar::assets::StaticMesh> makeBoxMesh(
    float hx,
    float hy,
    float hz,
    std::array<float, 4> baseColor = {0.8F, 0.8F, 0.8F, 1.0F},
    ar::assets::AlphaMode alphaMode = ar::assets::AlphaMode::Opaque,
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
    mesh->material.baseColorFactor = baseColor;
    mesh->material.metallicFactor = 0.0F;
    mesh->material.roughnessFactor = 0.85F;
    mesh->material.alphaMode = alphaMode;
    mesh->material.alphaCutoff = 0.5F;
    mesh->material.doubleSided = doubleSided;
    return mesh;
}

std::array<float, 16> toMatArray(const glm::mat4& m) {
    std::array<float, 16> out{};
    std::memcpy(out.data(), glm::value_ptr(m), sizeof(out));
    return out;
}

render::StaticRenderInput makeShadowTestScene(
    bool includeNearBox,
    bool includeFarBox,
    bool includeOffscreenCaster,
    bool includeTransparentNear,
    bool includeAlphaMaskAndMirrored) {
    render::StaticRenderInput scene{};
    std::uint64_t nextId = 1u;

    if (includeNearBox || includeFarBox || includeOffscreenCaster) {
        auto ground = makeBoxMesh(30.0F, 0.25F, 30.0F, {0.75F, 0.75F, 0.75F, 1.0F});
        scene.draws.push_back(
            render::StaticDraw{
                nextId++,
                toMatArray(glm::translate(glm::mat4(1.0F), glm::vec3(0.0F, -0.25F, -15.0F))),
                ground,
                true,
            });
    }
    if (includeNearBox) {
        auto nearBox = makeBoxMesh(1.0F, 1.5F, 1.0F, {0.85F, 0.35F, 0.25F, 1.0F});
        scene.draws.push_back(
            render::StaticDraw{
                nextId++,
                toMatArray(glm::translate(glm::mat4(1.0F), glm::vec3(0.0F, 1.5F, -6.0F))),
                nearBox,
                true,
            });
    }
    if (includeFarBox) {
        auto farBox = makeBoxMesh(2.0F, 2.5F, 2.0F, {0.25F, 0.60F, 0.85F, 1.0F});
        scene.draws.push_back(
            render::StaticDraw{
                nextId++,
                toMatArray(glm::translate(glm::mat4(1.0F), glm::vec3(3.0F, 2.5F, -32.0F))),
                farBox,
                true,
            });
    }
    if (includeOffscreenCaster) {
        auto caster = makeBoxMesh(2.5F, 3.0F, 2.5F, {0.3F, 0.3F, 0.3F, 1.0F});
        scene.draws.push_back(
            render::StaticDraw{
                nextId++,
                toMatArray(glm::translate(glm::mat4(1.0F), glm::vec3(4.0F, 9.0F, 4.0F))),
                caster,
                true,
            });
    }
    if (includeTransparentNear) {
        auto glass = makeBoxMesh(
            1.2F, 1.2F, 0.15F, {0.3F, 0.8F, 0.9F, 0.45F}, ar::assets::AlphaMode::Blend, true);
        scene.draws.push_back(
            render::StaticDraw{
                nextId++,
                toMatArray(glm::translate(glm::mat4(1.0F), glm::vec3(-1.5F, 1.2F, -3.0F))),
                glass,
                false,
            });
    }
    if (includeAlphaMaskAndMirrored) {
        auto cutout = makeBoxMesh(
            1.0F, 1.2F, 0.2F, {0.2F, 0.85F, 0.3F, 1.0F}, ar::assets::AlphaMode::Mask, true);
        scene.draws.push_back(
            render::StaticDraw{
                nextId++,
                toMatArray(glm::translate(glm::mat4(1.0F), glm::vec3(2.2F, 1.2F, -9.0F))),
                cutout,
                true,
            });
        auto mirrored = makeBoxMesh(
            0.8F, 0.8F, 0.8F, {0.9F, 0.7F, 0.2F, 1.0F}, ar::assets::AlphaMode::Opaque, true);
        const glm::mat4 mirrorM = glm::translate(glm::mat4(1.0F), glm::vec3(-2.4F, 0.8F, -8.5F)) *
                                  glm::scale(glm::mat4(1.0F), glm::vec3(-1.0F, 1.0F, 1.0F));
        scene.draws.push_back(
            render::StaticDraw{
                nextId++,
                toMatArray(mirrorM),
                mirrored,
                true,
            });
    }
    return scene;
}

render::DirectionalLightingState makeDirectionalLightingState(
    const render::DirectionalLight& dirLight, const render::SceneWorldBounds& bounds) {
    render::DirectionalLightingState st{};
    st.directionWorld = dirLight.direction;
    st.color = dirLight.color;
    st.intensity = dirLight.intensity;
    st.shadowEnabled = dirLight.castShadows;
    st.legacyViewSpace = false;
    auto single = render::buildDirectionalShadowView(bounds, dirLight, {});
    REQUIRE(single.has_value());
    st.lightViewProj = single->lightViewProj;
    st.normalBias = single->normalBias;
    st.depthBias = single->depthBias;
    st.pcfRadiusTexels = single->pcfRadiusTexels;
    return st;
}

} // namespace

// ============================================================================
// Pure-CPU T145.1 + T145.2 + T145.4 Reference & Adversarial Tests
// ============================================================================

TEST_CASE(
    "T145.1-T145.4 pure CPU SDSM depth range, cascade prepare, hysteresis, transparent bounds, "
    "and off-screen casters",
    "[render-sdsm-cpu-reference]") {
    SECTION("SceneDepthRangeCpu handles odd extents, all-sky, ultra-near/far, and invalid floats") {
        {
            const std::array<float, 1> px{0.25F};
            const auto r = render::computeSceneDepthRangeCpu(px, {1u, 1u});
            CHECK(r.validPixelCount == 1u);
            CHECK(r.minDeviceZBits == std::bit_cast<std::uint32_t>(0.25F));
            CHECK(r.maxDeviceZBits == std::bit_cast<std::uint32_t>(0.25F));
        }
        {
            const std::array<float, 15> px{
                0.0F,
                -0.0F,
                -0.5F,
                1.5F,
                std::numeric_limits<float>::quiet_NaN(),
                std::numeric_limits<float>::infinity(),
                -std::numeric_limits<float>::infinity(),
                0.0F,
                0.0F,
                0.0F,
                0.0F,
                0.0F,
                0.0F,
                0.0F,
                0.0F,
            };
            const auto r = render::computeSceneDepthRangeCpu(px, {5u, 3u});
            CHECK(r.validPixelCount == 0u);
            CHECK(r.minDeviceZBits == gpu::kSdsmInvalidMinDeviceZBits);
            CHECK(r.maxDeviceZBits == gpu::kSdsmInvalidMaxDeviceZBits);
        }
        {
            std::vector<float> px(15u, 0.0F);
            px[0] = std::numeric_limits<float>::quiet_NaN();
            px[2] = 1e-5F;
            px[7] = 0.42F;
            px[11] = 0.99999F;
            px[14] = -1.0F;
            const auto r = render::computeSceneDepthRangeCpu(px, {5u, 3u});
            CHECK(r.validPixelCount == 3u);
            CHECK(r.minDeviceZBits == std::bit_cast<std::uint32_t>(1e-5F));
            CHECK(r.maxDeviceZBits == std::bit_cast<std::uint32_t>(0.99999F));
        }
    }

    SECTION(
        "CascadePrepareCpu matches Fixed CascadeBuilder when range is full & preserves TAA "
        "jitter invariance, texel snapping, and off-screen casters") {
        const auto cam = makeReverseZCamera({0.0F, 3.0F, 5.0F}, {0.0F, 1.0F, -10.0F});
        const auto light = render::defaultDirectionalLight();
        render::DirectionalShadowSettings settings{};
        settings.mode = render::DirectionalShadowMode::Csm;
        settings.splitMode = render::ShadowSplitMode::AdaptiveRange;
        settings.resolution = 1024u;
        settings.cascadeCount = 4u;
        settings.maxDistance = 80.0F;
        settings.splitLambda = 0.75F;
        settings.adaptiveRangePadding = 0.0F;

        const render::SceneWorldBounds bounds{{-40.0F, -2.0F, -60.0F}, {40.0F, 30.0F, 40.0F}};

        auto params = render::buildCascadePrepareParamsGpu(
            render::CascadePrepareCpuInput{
                .camera = cam,
                .light = light,
                .settings = settings,
                .sceneBounds = bounds,
            });
        REQUIRE(params.has_value());

        gpu::SceneDepthRangeGpu emptyDr{};
        emptyDr.minDeviceZBits = gpu::kSdsmInvalidMinDeviceZBits;
        emptyDr.maxDeviceZBits = gpu::kSdsmInvalidMaxDeviceZBits;
        emptyDr.validPixelCount = 0u;

        const auto adaptiveFallback =
            render::prepareAdaptiveCascadesCpu(*params, emptyDr, gpu::ShadowRangeHistoryGpu{});
        CHECK((adaptiveFallback.stats.meta.y & gpu::kSdsmFlagFallbackToFixed) != 0u);

        render::CascadeShadowConfig fixedCfg{};
        fixedCfg.cascadeCount = settings.cascadeCount;
        fixedCfg.resolution = settings.resolution;
        fixedCfg.maxShadowDistance = settings.maxDistance;
        fixedCfg.splitLambda = settings.splitLambda;
        fixedCfg.cascadeBlendFraction = settings.cascadeBlendFraction;
        fixedCfg.farFadeFraction = settings.farFadeFraction;
        fixedCfg.normalBiasTexels = settings.csmNormalBiasTexels;
        fixedCfg.depthBias = settings.depthBias;
        fixedCfg.pcfRadiusTexels = settings.pcfRadiusTexels;
        auto fixedRef = render::CascadeBuilder::build(cam, light, fixedCfg, bounds);
        REQUIRE(fixedRef.has_value());

        for (std::uint32_t c = 0u; c < 4u; ++c) {
            CHECK(
                adaptiveFallback.cascade.splitAndBias[c].x ==
                Catch::Approx(fixedRef->cascades[c].splitNear).margin(1e-3F));
            CHECK(
                adaptiveFallback.cascade.splitAndBias[c].y ==
                Catch::Approx(fixedRef->cascades[c].splitFar).margin(1e-3F));
            CHECK(
                adaptiveFallback.cascade.texelAndBlend[c].x ==
                Catch::Approx(fixedRef->cascades[c].worldTexelSize).margin(1e-4F));
        }

        gpu::SceneDepthRangeGpu tightDr{};
        tightDr.minDeviceZBits = std::bit_cast<std::uint32_t>(linearDepthToReverseZ(cam, 25.0F));
        tightDr.maxDeviceZBits = std::bit_cast<std::uint32_t>(linearDepthToReverseZ(cam, 5.0F));
        tightDr.validPixelCount = 1000u;

        const auto tightRes =
            render::prepareAdaptiveCascadesCpu(*params, tightDr, gpu::ShadowRangeHistoryGpu{});
        CHECK((tightRes.stats.meta.y & gpu::kSdsmFlagFallbackToFixed) == 0u);
        CHECK(tightRes.stats.rawAndEffectiveRange.z == Catch::Approx(5.0F).margin(0.05F));
        CHECK(tightRes.stats.rawAndEffectiveRange.w == Catch::Approx(25.0F).margin(0.05F));
        for (std::uint32_t c = 0u; c < 4u; ++c) {
            CHECK(tightRes.cascade.splitAndBias[c].y > tightRes.cascade.splitAndBias[c].x);
            if (c > 0u) {
                CHECK(
                    tightRes.cascade.splitAndBias[c].x ==
                    Catch::Approx(tightRes.cascade.splitAndBias[c - 1u].y).margin(1e-4F));
            }
        }
        // For every real receiver depth inside [5m, 25m], the active cascade selected by
        // AdaptiveRange achieves strictly finer world texel resolution than Fixed 80m CSM.
        const auto activeTexelAtDepth = [](const gpu::ShadowCascadeGpu& csm, float d) {
            for (std::uint32_t i = 0u; i < csm.meta.x; ++i) {
                if (d <= csm.splitAndBias[i].y) {
                    return csm.texelAndBlend[i].x;
                }
            }
            return csm.texelAndBlend[csm.meta.x - 1u].x;
        };
        const auto fixedTexelAtDepth = [&](float d) {
            for (std::uint32_t i = 0u; i < fixedRef->cascadeCount; ++i) {
                if (d <= fixedRef->cascades[i].splitFar) {
                    return fixedRef->cascades[i].worldTexelSize;
                }
            }
            return fixedRef->cascades[fixedRef->cascadeCount - 1u].worldTexelSize;
        };
        for (float sampleDepth : {6.0F, 12.0F, 20.0F, 24.5F}) {
            CHECK(
                activeTexelAtDepth(tightRes.cascade, sampleDepth) < fixedTexelAtDepth(sampleDepth));
        }
        CHECK(tightRes.cascade.texelAndBlend[3].x < fixedRef->cascades[3].worldTexelSize);

        const glm::vec4 upstreamCasterWorld(2.0F, 22.0F, 18.0F, 1.0F);
        const glm::vec4 clip = tightRes.cascade.lightViewProj[0] * upstreamCasterWorld;
        const float ndcZ = clip.z / clip.w;
        CHECK(ndcZ >= 0.0F);
        CHECK(ndcZ <= 1.0F);

        auto jitteredCam = cam;
        jitteredCam.proj[2][0] += 0.002F;
        jitteredCam.proj[2][1] -= 0.0015F;
        jitteredCam.viewProj = jitteredCam.proj * jitteredCam.view;
        auto jitterParams = render::buildCascadePrepareParamsGpu(
            render::CascadePrepareCpuInput{
                .camera = jitteredCam,
                .light = light,
                .settings = settings,
                .sceneBounds = bounds,
            });
        REQUIRE(jitterParams.has_value());
        const auto jitterRes = render::prepareAdaptiveCascadesCpu(
            *jitterParams, tightDr, gpu::ShadowRangeHistoryGpu{});
        for (std::uint32_t c = 0u; c < 4u; ++c) {
            CHECK(
                std::memcmp(
                    &tightRes.cascade.lightViewProj[c],
                    &jitterRes.cascade.lightViewProj[c],
                    sizeof(glm::mat4)) == 0);
        }
    }

    SECTION("Hysteresis, immediate expansion, rate-limited shrink, transparent union, and freeze") {
        const auto cam = makeReverseZCamera({0.0F, 2.0F, 0.0F}, {0.0F, 2.0F, -20.0F});
        const auto light = render::defaultDirectionalLight();
        render::DirectionalShadowSettings settings{};
        settings.mode = render::DirectionalShadowMode::Csm;
        settings.splitMode = render::ShadowSplitMode::AdaptiveRange;
        settings.maxDistance = 80.0F;
        settings.adaptiveRangePadding = 0.0F;
        settings.adaptiveShrinkRate = 0.25F;
        settings.adaptiveHysteresisFrames = 2u;

        auto makeRange = [&](float nearM, float farM) {
            gpu::SceneDepthRangeGpu dr{};
            dr.minDeviceZBits = std::bit_cast<std::uint32_t>(linearDepthToReverseZ(cam, farM));
            dr.maxDeviceZBits = std::bit_cast<std::uint32_t>(linearDepthToReverseZ(cam, nearM));
            dr.validPixelCount = 500u;
            return dr;
        };

        auto p0 = render::buildCascadePrepareParamsGpu(
            {.camera = cam,
             .light = light,
             .settings = settings,
             .hasValidPrevHistory = false,
             .resetHistory = true});
        REQUIRE(p0.has_value());
        const auto f0 = render::prepareAdaptiveCascadesCpu(*p0, makeRange(5.0F, 40.0F), {});
        CHECK(f0.nextHistory.effectiveRange.x == Catch::Approx(5.0F).margin(0.05F));
        CHECK(f0.nextHistory.effectiveRange.y == Catch::Approx(40.0F).margin(0.05F));
        CHECK(f0.nextHistory.meta.y == 2u);

        auto p1 = render::buildCascadePrepareParamsGpu(
            {.camera = cam,
             .light = light,
             .settings = settings,
             .hasValidPrevHistory = true,
             .resetHistory = false});
        REQUIRE(p1.has_value());
        const auto f1 =
            render::prepareAdaptiveCascadesCpu(*p1, makeRange(10.0F, 20.0F), f0.nextHistory);
        CHECK((f1.stats.meta.y & gpu::kSdsmFlagHeldByHysteresis) != 0u);
        CHECK(f1.nextHistory.effectiveRange.x == Catch::Approx(5.0F).margin(0.05F));
        CHECK(f1.nextHistory.effectiveRange.y == Catch::Approx(40.0F).margin(0.05F));
        CHECK(f1.nextHistory.meta.y == 1u);

        const auto f2 =
            render::prepareAdaptiveCascadesCpu(*p1, makeRange(10.0F, 20.0F), f1.nextHistory);
        CHECK((f2.stats.meta.y & gpu::kSdsmFlagHeldByHysteresis) != 0u);
        CHECK(f2.nextHistory.meta.y == 0u);

        const auto f3 =
            render::prepareAdaptiveCascadesCpu(*p1, makeRange(10.0F, 20.0F), f2.nextHistory);
        CHECK((f3.stats.meta.y & gpu::kSdsmFlagShrunk) != 0u);
        CHECK(f3.nextHistory.effectiveRange.x == Catch::Approx(6.25F).margin(0.1F));
        CHECK(f3.nextHistory.effectiveRange.y == Catch::Approx(35.0F).margin(0.1F));

        const auto f4 =
            render::prepareAdaptiveCascadesCpu(*p1, makeRange(2.0F, 60.0F), f3.nextHistory);
        CHECK((f4.stats.meta.y & gpu::kSdsmFlagExpanded) != 0u);
        CHECK(f4.nextHistory.effectiveRange.x == Catch::Approx(2.0F).margin(0.05F));
        CHECK(f4.nextHistory.effectiveRange.y == Catch::Approx(60.0F).margin(0.05F));
        CHECK(f4.nextHistory.meta.y == 2u);

        gpu::SceneDepthRangeGpu allSky{};
        allSky.minDeviceZBits = gpu::kSdsmInvalidMinDeviceZBits;
        allSky.maxDeviceZBits = gpu::kSdsmInvalidMaxDeviceZBits;
        allSky.validPixelCount = 0u;
        auto pTrans = render::buildCascadePrepareParamsGpu(
            {.camera = cam,
             .light = light,
             .settings = settings,
             .transparentLinearDepthBounds = std::pair<float, float>{3.0F, 12.0F},
             .hasValidPrevHistory = false,
             .resetHistory = true});
        REQUIRE(pTrans.has_value());
        const auto fTrans = render::prepareAdaptiveCascadesCpu(*pTrans, allSky, {});
        CHECK((fTrans.stats.meta.y & gpu::kSdsmFlagUsedTransparentBounds) != 0u);
        CHECK((fTrans.stats.meta.y & gpu::kSdsmFlagFallbackToFixed) == 0u);
        CHECK(fTrans.nextHistory.effectiveRange.x == Catch::Approx(3.0F).margin(0.05F));
        CHECK(fTrans.nextHistory.effectiveRange.y == Catch::Approx(12.0F).margin(0.05F));

        auto frozenSettings = settings;
        frozenSettings.freezeAdaptiveRange = true;
        auto pFreeze = render::buildCascadePrepareParamsGpu(
            {.camera = cam,
             .light = light,
             .settings = frozenSettings,
             .hasValidPrevHistory = true,
             .resetHistory = false});
        REQUIRE(pFreeze.has_value());
        const auto fFreeze = render::prepareAdaptiveCascadesCpu(
            *pFreeze, makeRange(1.0F, 75.0F), fTrans.nextHistory);
        CHECK((fFreeze.stats.meta.y & gpu::kSdsmFlagFrozen) != 0u);
        CHECK(fFreeze.nextHistory.effectiveRange.x == Catch::Approx(3.0F).margin(0.05F));
        CHECK(fFreeze.nextHistory.effectiveRange.y == Catch::Approx(12.0F).margin(0.05F));
    }
}

// ============================================================================
// GPU T145.1: SceneDepthRangePass Bit-Exact Dual-Backend Parity
// ============================================================================

TEST_CASE(
    "T145.1 GPU SceneDepthRangePass bit-exact parity across odd extents, all-sky, extremes, and "
    "invalid depth values (Heap 1.4 + Set 1.3)",
    "[render-sdsm-depth-range-gpu]") {
    for (auto backend :
         {rhi::BindingBackendPreference::Auto, rhi::BindingBackendPreference::DescriptorSet13}) {
        auto h = RgGpuHarness::open(
            backend == rhi::BindingBackendPreference::Auto ? "sdsm-range-heap" : "sdsm-range-set",
            backend);
        auto& dev = *h.device;

        {
            render::SceneDepthRangePass rangePass{};
            render::PassPrepareContext pctx(dev);
            REQUIRE(pctx.shaders().loadManifest(fs::path(AR_TEST_SHADER_DIR)).has_value());
            REQUIRE(rangePass.prepare(pctx).has_value());

            auto cmd = dev.createCommandContext(rhi::QueueType::Graphics);
            REQUIRE(cmd.has_value());
            render::TransientBindingCache cache{};
            core::FrameLinearArena arena(1024u * 1024u, core::MemoryTag::RenderWorld);
            render::RenderGraph graph{};

            struct CaseSpec {
                const char* name;
                rhi::Extent2D extent;
                std::vector<float> pixels;
            };
            std::vector<CaseSpec> cases;
            cases.push_back({"1x1-valid", {1u, 1u}, {0.375F}});
            cases.push_back({"5x3-all-sky", {5u, 3u}, std::vector<float>(15u, 0.0F)});
            {
                std::vector<float> px(17u * 9u, 0.0F);
                px[0] = std::numeric_limits<float>::quiet_NaN();
                px[1] = std::numeric_limits<float>::infinity();
                px[2] = -std::numeric_limits<float>::infinity();
                px[3] = -0.25F;
                px[4] = 1.25F;
                px[17u * 4u + 8u] = 0.000015F;
                px[17u * 8u + 16u] = 0.99995F;
                px[17u * 2u + 5u] = 0.5F;
                cases.push_back({"17x9-mixed-invalid", {17u, 9u}, std::move(px)});
            }
            {
                std::vector<float> px(161u * 91u, 0.0F);
                for (std::uint32_t y = 0u; y < 91u; ++y) {
                    for (std::uint32_t x = 0u; x < 161u; ++x) {
                        if ((x + y) % 5u == 0u) {
                            px[y * 161u + x] = 0.02F + 0.95F * (float(x + y) / float(161u + 91u));
                        }
                    }
                }
                px[91u * 161u - 1u] = 0.00123F;
                cases.push_back({"161x91-odd-grid", {161u, 91u}, std::move(px)});
            }

            const render::RgBufferSyncState hostWrite{
                rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite};
            const render::RgBufferSyncState hostRead{
                rhi::PipelineStage::Host, rhi::AccessFlags::HostRead};

            for (const auto& tc : cases) {
                INFO(
                    "Backend=" << (backend == rhi::BindingBackendPreference::Auto ? "Heap" : "Set")
                               << " Case=" << tc.name);
                const auto cpuRef = render::computeSceneDepthRangeCpu(tc.pixels, tc.extent);
                const std::uint64_t byteSize = tc.pixels.size() * sizeof(float);

                auto staging = dev.buffers().create(
                    {byteSize, rhi::BufferUsage::TransferSrc, rhi::MemoryDomain::CpuToGpu});
                REQUIRE(staging.has_value());
                REQUIRE(dev.buffers().write(*staging, 0u, std::as_bytes(std::span{tc.pixels})));

                auto readback = dev.buffers().create(
                    {sizeof(gpu::SceneDepthRangeGpu),
                     rhi::BufferUsage::TransferDst,
                     rhi::MemoryDomain::GpuToCpu});
                REQUIRE(readback.has_value());

                REQUIRE(dev.beginFrame().has_value());
                arena.reset();
                graph.reset(arena);
                auto rgDepth = graph.createTexture(
                    "TestDepth", makeDepth2D(tc.extent.width, tc.extent.height));
                const auto rgStaging =
                    graph.importBuffer("DepthStage", dev.buffers(), *staging, hostWrite);
                const auto rgReadback =
                    graph.importBuffer("RangeReadback", dev.buffers(), *readback, {}, hostRead);

                struct UploadData {
                    render::RgTransferBuffer src{};
                    render::RgTransferTexture dst{};
                };
                graph.addTransferPass<UploadData>(
                    "UploadDepth",
                    [&](render::TransferPassBuilder& b, UploadData& d) {
                        auto out = b.writeTexture(
                            rgDepth, render::RgSubresourceRange::all(rhi::ImageAspect::Depth));
                        d.dst = out.token;
                        rgDepth = out.texture;
                        d.src = b.readBuffer(rgStaging);
                    },
                    [ext = tc.extent](render::TransferContext& ctx, const UploadData& d) {
                        const rhi::BufferImageCopyRegion region{
                            0u,
                            0u,
                            0u,
                            rhi::ImageAspect::Depth,
                            0u,
                            0u,
                            1u,
                            {0, 0, 0},
                            {ext.width, ext.height, 1u}};
                        ctx.copyBufferToImage(d.src, d.dst, std::span{&region, 1u});
                    });

                auto rgRange = rangePass.addToGraph(graph, rgDepth);
                REQUIRE(rgRange.has_value());

                struct ReadData {
                    render::RgTransferBuffer src{};
                    render::RgTransferBuffer dst{};
                };
                graph.addTransferPass<ReadData>(
                    "ReadbackRange",
                    [&](render::TransferPassBuilder& b, ReadData& d) {
                        d.src = b.readBuffer(*rgRange);
                        d.dst = b.writeBuffer(rgReadback).token;
                    },
                    [](render::TransferContext& ctx, const ReadData& d) {
                        const rhi::BufferCopyRegion reg{0u, 0u, sizeof(gpu::SceneDepthRangeGpu)};
                        ctx.copyBuffer(d.src, d.dst, std::span{&reg, 1u});
                    },
                    render::RgPassFlags::SideEffect);

                REQUIRE(graph.compile().has_value());
                auto sp = graph.executeAndSubmit(dev, **cmd, cache);
                REQUIRE(sp.has_value());
                dev.endFrame(*sp);
                REQUIRE(dev.queues().wait(*sp).has_value());

                gpu::SceneDepthRangeGpu gpuOut{};
                REQUIRE(dev.buffers().invalidate(*readback).has_value());
                REQUIRE(dev.buffers().read(
                    *readback, 0u, std::as_writable_bytes(std::span{&gpuOut, 1u})));

                CHECK(gpuOut.validPixelCount == cpuRef.validPixelCount);
                CHECK(gpuOut.minDeviceZBits == cpuRef.minDeviceZBits);
                CHECK(gpuOut.maxDeviceZBits == cpuRef.maxDeviceZBits);

                static_cast<void>(dev.buffers().destroy(*readback));
                static_cast<void>(dev.buffers().destroy(*staging));
            }

            graph.clear();
            cache.clear(dev.binding());
            rangePass.release(dev.binding());
        }

        h.closeAndVerifyClean();
    }
}

// ============================================================================
// GPU T145.2: CascadePreparePass Numerical Parity vs CPU Reference
// ============================================================================

TEST_CASE(
    "T145.2 GPU CascadePreparePass numerical parity vs CPU reference (1 & 4 cascades, fallback, "
    "transparent union, hysteresis, Heap 1.4 + Set 1.3)",
    "[render-sdsm-cascade-prepare-gpu]") {
    for (auto backend :
         {rhi::BindingBackendPreference::Auto, rhi::BindingBackendPreference::DescriptorSet13}) {
        auto h = RgGpuHarness::open(
            backend == rhi::BindingBackendPreference::Auto ? "sdsm-prep-heap" : "sdsm-prep-set",
            backend);
        auto& dev = *h.device;

        {
            render::CascadePreparePass prepPass{};
            render::PassPrepareContext pctx(dev);
            REQUIRE(pctx.shaders().loadManifest(fs::path(AR_TEST_SHADER_DIR)).has_value());
            REQUIRE(prepPass.prepare(pctx).has_value());

            auto cmd = dev.createCommandContext(rhi::QueueType::Graphics);
            REQUIRE(cmd.has_value());
            render::TransientBindingCache cache{};
            core::FrameLinearArena arena(1024u * 1024u, core::MemoryTag::RenderWorld);
            render::RenderGraph graph{};

            const auto cam = makeReverseZCamera({2.0F, 4.0F, 6.0F}, {-1.0F, 1.0F, -18.0F});
            const auto light = render::defaultDirectionalLight();
            const render::SceneWorldBounds bounds{{-50.0F, -2.0F, -60.0F}, {50.0F, 35.0F, 40.0F}};

            const render::RgBufferSyncState hostWrite{
                rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite};
            const render::RgBufferSyncState hostRead{
                rhi::PipelineStage::Host, rhi::AccessFlags::HostRead};

            const auto runCase = [&](std::uint32_t cascadeCount,
                                     const gpu::SceneDepthRangeGpu& dr,
                                     const gpu::ShadowRangeHistoryGpu& prevHist,
                                     bool hasPrevHist,
                                     std::optional<std::pair<float, float>> transBounds) {
                render::DirectionalShadowSettings settings{};
                settings.mode = render::DirectionalShadowMode::Csm;
                settings.splitMode = render::ShadowSplitMode::AdaptiveRange;
                settings.cascadeCount = cascadeCount;
                settings.resolution = 1024u;
                settings.maxDistance = 80.0F;
                settings.splitLambda = 0.72F;
                settings.adaptiveRangePadding = 0.05F;
                settings.adaptiveShrinkRate = 0.2F;
                settings.adaptiveHysteresisFrames = 3u;

                auto params = render::buildCascadePrepareParamsGpu(
                    render::CascadePrepareCpuInput{
                        .camera = cam,
                        .light = light,
                        .settings = settings,
                        .sceneBounds = bounds,
                        .transparentLinearDepthBounds = transBounds,
                        .hasValidPrevHistory = hasPrevHist,
                        .resetHistory = !hasPrevHist,
                    });
                REQUIRE(params.has_value());
                const auto cpuRef = render::prepareAdaptiveCascadesCpu(*params, dr, prevHist);

                auto bParams = dev.buffers().create(
                    {sizeof(gpu::CascadePrepareParamsGpu),
                     rhi::BufferUsage::StorageBuffer,
                     rhi::MemoryDomain::CpuToGpu});
                auto bRange = dev.buffers().create(
                    {sizeof(gpu::SceneDepthRangeGpu),
                     rhi::BufferUsage::StorageBuffer,
                     rhi::MemoryDomain::CpuToGpu});
                auto bPrev = dev.buffers().create(
                    {sizeof(gpu::ShadowRangeHistoryGpu),
                     rhi::BufferUsage::StorageBuffer,
                     rhi::MemoryDomain::CpuToGpu});
                auto rbCascade = dev.buffers().create(
                    {sizeof(gpu::ShadowCascadeGpu),
                     rhi::BufferUsage::TransferDst,
                     rhi::MemoryDomain::GpuToCpu});
                auto rbFrame0 = dev.buffers().create(
                    {sizeof(gpu::FrameGpu),
                     rhi::BufferUsage::TransferDst,
                     rhi::MemoryDomain::GpuToCpu});
                auto rbStats = dev.buffers().create(
                    {sizeof(gpu::SdsmReadbackStatsGpu),
                     rhi::BufferUsage::TransferDst,
                     rhi::MemoryDomain::GpuToCpu});
                auto rbNextHist = dev.buffers().create(
                    {sizeof(gpu::ShadowRangeHistoryGpu),
                     rhi::BufferUsage::TransferDst,
                     rhi::MemoryDomain::GpuToCpu});
                REQUIRE(bParams.has_value());
                REQUIRE(bRange.has_value());
                REQUIRE(bPrev.has_value());
                REQUIRE(rbCascade.has_value());
                REQUIRE(rbFrame0.has_value());
                REQUIRE(rbStats.has_value());
                REQUIRE(rbNextHist.has_value());

                REQUIRE(
                    dev.buffers().write(*bParams, 0u, std::as_bytes(std::span{&(*params), 1u})));
                REQUIRE(dev.buffers().write(*bRange, 0u, std::as_bytes(std::span{&dr, 1u})));
                REQUIRE(dev.buffers().write(*bPrev, 0u, std::as_bytes(std::span{&prevHist, 1u})));

                REQUIRE(dev.beginFrame().has_value());
                arena.reset();
                graph.reset(arena);
                const auto rgParams =
                    graph.importBuffer("Params", dev.buffers(), *bParams, hostWrite);
                const auto rgRange = graph.importBuffer("Range", dev.buffers(), *bRange, hostWrite);
                const auto rgPrev =
                    graph.importBuffer("PrevHist", dev.buffers(), *bPrev, hostWrite);

                auto prepOut = prepPass.addToGraph(
                    graph,
                    render::CascadePrepareGraphInput{
                        .params = rgParams,
                        .depthRange = rgRange,
                        .prevHistory = rgPrev,
                    });
                REQUIRE(prepOut.has_value());

                const auto copyOut = [&](const char* passName,
                                         render::RgBuffer src,
                                         rhi::BufferHandle dstHandle,
                                         std::uint64_t bytes) {
                    const auto rgDst =
                        graph.importBuffer(passName, dev.buffers(), dstHandle, {}, hostRead);
                    struct CopyData {
                        render::RgTransferBuffer s{};
                        render::RgTransferBuffer d{};
                    };
                    graph.addTransferPass<CopyData>(
                        passName,
                        [&](render::TransferPassBuilder& b, CopyData& d) {
                            d.s = b.readBuffer(src);
                            d.d = b.writeBuffer(rgDst).token;
                        },
                        [bytes](render::TransferContext& ctx, const CopyData& d) {
                            const rhi::BufferCopyRegion r{0u, 0u, bytes};
                            ctx.copyBuffer(d.s, d.d, std::span{&r, 1u});
                        },
                        render::RgPassFlags::SideEffect);
                };
                copyOut(
                    "CopyCsm", prepOut->shadowCascade, *rbCascade, sizeof(gpu::ShadowCascadeGpu));
                copyOut("CopyFrame0", prepOut->cascadeFrames[0], *rbFrame0, sizeof(gpu::FrameGpu));
                copyOut("CopyStats", prepOut->stats, *rbStats, sizeof(gpu::SdsmReadbackStatsGpu));
                copyOut(
                    "CopyHist",
                    prepOut->nextHistory,
                    *rbNextHist,
                    sizeof(gpu::ShadowRangeHistoryGpu));

                REQUIRE(graph.compile().has_value());
                auto sp = graph.executeAndSubmit(dev, **cmd, cache);
                REQUIRE(sp.has_value());
                dev.endFrame(*sp);
                REQUIRE(dev.queues().wait(*sp).has_value());

                gpu::ShadowCascadeGpu gpuCsm{};
                gpu::FrameGpu gpuFrame0{};
                gpu::SdsmReadbackStatsGpu gpuStats{};
                gpu::ShadowRangeHistoryGpu gpuHist{};
                REQUIRE(dev.buffers().invalidate(*rbCascade).has_value());
                REQUIRE(dev.buffers().invalidate(*rbFrame0).has_value());
                REQUIRE(dev.buffers().invalidate(*rbStats).has_value());
                REQUIRE(dev.buffers().invalidate(*rbNextHist).has_value());
                REQUIRE(dev.buffers().read(
                    *rbCascade, 0u, std::as_writable_bytes(std::span{&gpuCsm, 1u})));
                REQUIRE(dev.buffers().read(
                    *rbFrame0, 0u, std::as_writable_bytes(std::span{&gpuFrame0, 1u})));
                REQUIRE(dev.buffers().read(
                    *rbStats, 0u, std::as_writable_bytes(std::span{&gpuStats, 1u})));
                REQUIRE(dev.buffers().read(
                    *rbNextHist, 0u, std::as_writable_bytes(std::span{&gpuHist, 1u})));

                CHECK(gpuCsm.meta.x == cpuRef.cascade.meta.x);
                CHECK(gpuCsm.meta.y == cpuRef.cascade.meta.y);
                CHECK(gpuCsm.meta.z == cpuRef.cascade.meta.z);
                CHECK(gpuCsm.meta.w == cpuRef.cascade.meta.w);
                CHECK(gpuCsm.params.x == Catch::Approx(cpuRef.cascade.params.x).margin(1e-3F));
                CHECK(gpuCsm.params.y == Catch::Approx(cpuRef.cascade.params.y).margin(1e-3F));

                for (std::uint32_t c = 0u; c < cascadeCount; ++c) {
                    CHECK(
                        gpuCsm.splitAndBias[c].x ==
                        Catch::Approx(cpuRef.cascade.splitAndBias[c].x).margin(1e-3F));
                    CHECK(
                        gpuCsm.splitAndBias[c].y ==
                        Catch::Approx(cpuRef.cascade.splitAndBias[c].y).margin(1e-3F));
                    CHECK(
                        gpuCsm.texelAndBlend[c].x ==
                        Catch::Approx(cpuRef.cascade.texelAndBlend[c].x).margin(1e-4F));
                    for (int col = 0; col < 4; ++col) {
                        for (int row = 0; row < 4; ++row) {
                            CHECK(
                                gpuCsm.lightViewProj[c][col][row] ==
                                Catch::Approx(cpuRef.cascade.lightViewProj[c][col][row])
                                    .margin(1e-3F));
                        }
                    }
                }
                for (int col = 0; col < 4; ++col) {
                    for (int row = 0; row < 4; ++row) {
                        CHECK(
                            gpuFrame0.viewProj[col][row] ==
                            Catch::Approx(cpuRef.cascadeFrames[0].viewProj[col][row])
                                .margin(1e-3F));
                    }
                }
                CHECK(gpuStats.meta.x == cpuRef.stats.meta.x);
                CHECK(gpuStats.meta.y == cpuRef.stats.meta.y);
                CHECK(gpuHist.meta.x == cpuRef.nextHistory.meta.x);
                CHECK(gpuHist.meta.y == cpuRef.nextHistory.meta.y);

                static_cast<void>(dev.buffers().destroy(*rbNextHist));
                static_cast<void>(dev.buffers().destroy(*rbStats));
                static_cast<void>(dev.buffers().destroy(*rbFrame0));
                static_cast<void>(dev.buffers().destroy(*rbCascade));
                static_cast<void>(dev.buffers().destroy(*bPrev));
                static_cast<void>(dev.buffers().destroy(*bRange));
                static_cast<void>(dev.buffers().destroy(*bParams));
            };

            gpu::SceneDepthRangeGpu drTight{};
            drTight.minDeviceZBits =
                std::bit_cast<std::uint32_t>(linearDepthToReverseZ(cam, 28.0F));
            drTight.maxDeviceZBits = std::bit_cast<std::uint32_t>(linearDepthToReverseZ(cam, 4.5F));
            drTight.validPixelCount = 2048u;

            gpu::SceneDepthRangeGpu drEmpty{};
            drEmpty.minDeviceZBits = gpu::kSdsmInvalidMinDeviceZBits;
            drEmpty.maxDeviceZBits = gpu::kSdsmInvalidMaxDeviceZBits;
            drEmpty.validPixelCount = 0u;

            gpu::ShadowRangeHistoryGpu histPrev{};
            histPrev.effectiveRange = glm::vec4(3.0F, 50.0F, 3.0F, 50.0F);
            histPrev.meta = glm::uvec4(1u, 0u, 0u, 1000u);

            runCase(4u, drTight, {}, false, std::nullopt);
            runCase(1u, drTight, {}, false, std::nullopt);
            runCase(4u, drEmpty, {}, false, std::nullopt);
            runCase(4u, drEmpty, {}, false, std::pair<float, float>{2.5F, 15.0F});
            runCase(4u, drTight, histPrev, true, std::nullopt);

            graph.clear();
            cache.clear(dev.binding());
            prepPass.release(dev.binding());
        }

        h.closeAndVerifyClean();
    }
}

// ============================================================================
// GPU T145.3: Full Pipeline Integration (Fixed zero-overhead, AdaptiveRange,
// 1/4 cascades, Opaque/AlphaMask/Blend, 4 HZB modes, TAA jitter, Resize,
// BindingTrace, DebugVis, Heap/Set parity)
// ============================================================================

TEST_CASE(
    "T145.3 GPU SDSM pipeline integration across Fixed zero-overhead, 1/4 cascades, "
    "Opaque/Mask/Blend, 4 HZB modes, TAA jitter, Resize, DebugVis, and Heap/Set parity",
    "[render-sdsm-pipeline-gpu]") {
    std::vector<std::uint8_t> heapPixels;
    std::vector<std::uint8_t> setPixels;

    for (auto backend :
         {rhi::BindingBackendPreference::Auto, rhi::BindingBackendPreference::DescriptorSet13}) {
        auto h = RgGpuHarness::open(
            backend == rhi::BindingBackendPreference::Auto ? "sdsm-pipe-heap" : "sdsm-pipe-set",
            backend);
        auto& dev = *h.device;

        {
            auto renderer = render::Renderer::create(dev, fs::path(AR_TEST_SHADER_DIR));
            REQUIRE(renderer.has_value());
            REQUIRE((*renderer)->prepareOutput(rhi::Format::Rgba8Unorm).has_value());

            const auto scene = makeShadowTestScene(true, true, true, true, true);
            auto world = render::RenderWorld::create(dev, scene);
            REQUIRE(world.has_value());
            auto bounds = render::computeSceneWorldBounds(scene);
            REQUIRE(bounds.has_value());
            const auto dirLight = render::defaultDirectionalLight();
            const auto lighting = makeDirectionalLightingState(dirLight, *bounds);

            const render::RgBufferSyncState hostRead{
                rhi::PipelineStage::Host, rhi::AccessFlags::HostRead};

            const auto runRender = [&](rhi::Extent2D extent,
                                       render::DirectionalShadowSettings sh,
                                       render::OcclusionCullingMode occMode,
                                       bool enableTaa,
                                       bool useOit,
                                       bool captureTrace,
                                       std::vector<std::uint8_t>* outRgba = nullptr,
                                       render::RenderPipelineOutputs* outPipe = nullptr) {
                rhi::ImageDesc targetDesc{};
                targetDesc.format = rhi::Format::Rgba8Unorm;
                targetDesc.width = extent.width;
                targetDesc.height = extent.height;
                targetDesc.usage = rhi::ImageUsage::ColorAttachment | rhi::ImageUsage::TransferSrc |
                                   rhi::ImageUsage::Sampled;
                auto targetImg = dev.images().create(targetDesc);
                REQUIRE(targetImg.has_value());

                auto cam = makeReverseZCamera(
                    {0.0F, 3.0F, 4.0F},
                    {0.0F, 1.0F, -12.0F},
                    60.0F,
                    float(extent.width) / float(extent.height));
                if (enableTaa) {
                    const glm::vec2 jitter = render::halton23JitterPixels(1u, 8u);
                    cam.jitterPixels = jitter;
                    cam.proj = cam.unjitteredProj;
                    cam.proj[2][0] += (2.0F * jitter.x) / float(extent.width);
                    cam.proj[2][1] += (2.0F * jitter.y) / float(extent.height);
                    cam.viewProj = cam.proj * cam.view;
                    cam.invViewProj = glm::inverse(cam.viewProj);
                }

                render::ViewWorkInput vi{};
                vi.camera = cam;
                vi.lighting = lighting;
                vi.useGpuCull = true;
                vi.shadowsPipelineEnabled = true;
                vi.shadowResolution = sh.resolution;
                vi.shadowSettings = sh;
                vi.hzb.cullingMode = occMode;
                vi.sceneBounds = *bounds;
                vi.indirectCapacity = 128u;
                vi.viewId = 1u;
                vi.historyKey = {1u, 1u};
                vi.sceneGeneration = 1u;
                vi.renderExtent = extent;
                vi.transparencyMode = useOit ? render::TransparencyMode::WeightedBlendedOIT
                                             : render::TransparencyMode::SortedAlpha;
                if (enableTaa) {
                    vi.postProcess.aaMode = render::AntiAliasingMode::Taa;
                }

                render::BindingTraceSession trace{};
                if (captureTrace) {
                    render::BindingTraceFilter filter{};
                    filter.enabled = true;
                    trace.setFilter(filter);
                }

                auto frame = render::RenderFrame::begin(**renderer);
                REQUIRE(frame.has_value());
                if (captureTrace) {
                    (*renderer)->graph().setBindingTrace(&trace);
                }
                REQUIRE(frame->prepareWorld(**world, vi).has_value());
                auto prep = frame->prepareView(vi);
                REQUIRE(prep.has_value());

                render::RenderOutputTarget outTarget{};
                outTarget.image = *targetImg;
                outTarget.format = rhi::Format::Rgba8Unorm;
                outTarget.extent = extent;
                outTarget.finalLayout = rhi::ImageLayout::TransferSrc;
                outTarget.isSrgbFormat = false;

                auto pipeOut = frame->appendSceneView(outTarget, *prep);
                REQUIRE(pipeOut.has_value());
                if (outPipe != nullptr) {
                    *outPipe = *pipeOut;
                }

                if (outRgba != nullptr) {
                    const std::uint64_t bytes = std::uint64_t(extent.width) * extent.height * 4u;
                    auto rb = dev.buffers().create(
                        {bytes, rhi::BufferUsage::TransferDst, rhi::MemoryDomain::GpuToCpu});
                    REQUIRE(rb.has_value());
                    const auto rgRb = (*renderer)->graph().importBuffer(
                        "ColorReadback", dev.buffers(), *rb, {}, hostRead);
                    struct CopyImg {
                        render::RgTransferTexture src{};
                        render::RgTransferBuffer dst{};
                    };
                    (*renderer)->graph().addTransferPass<CopyImg>(
                        "ReadColor",
                        [&](render::TransferPassBuilder& b, CopyImg& d) {
                            d.src = b.readTexture(pipeOut->color);
                            d.dst = b.writeBuffer(rgRb).token;
                        },
                        [extent](render::TransferContext& ctx, const CopyImg& d) {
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
                        },
                        render::RgPassFlags::SideEffect);
                    auto sp = frame->submit();
                    REQUIRE(sp.has_value());
                    if (captureTrace) {
                        (*renderer)->graph().setBindingTrace(nullptr);
                    }
                    REQUIRE(dev.queues().wait(*sp).has_value());
                    outRgba->resize(static_cast<std::size_t>(bytes));
                    REQUIRE(dev.buffers().invalidate(*rb).has_value());
                    REQUIRE(
                        dev.buffers().read(*rb, 0u, std::as_writable_bytes(std::span{*outRgba})));
                    static_cast<void>(dev.buffers().destroy(*rb));
                } else {
                    auto sp = frame->submit();
                    REQUIRE(sp.has_value());
                    if (captureTrace) {
                        (*renderer)->graph().setBindingTrace(nullptr);
                    }
                    REQUIRE(dev.queues().wait(*sp).has_value());
                }

                if (captureTrace) {
                    const auto snap = trace.latestSnapshot();
                    REQUIRE(snap.has_value());
                    CHECK(snap->findPass("SceneDepthRangeInit") != nullptr);
                    CHECK(snap->findPass("SceneDepthRangeReduce") != nullptr);
                    CHECK(snap->findPass("CascadePrepare") != nullptr);
                    CHECK(snap->findPass("ShadowCascade0") != nullptr);
                }

                static_cast<void>(dev.images().destroy(*targetImg));
            };

            // 1. Fixed CSM default: zero SDSM passes or memory
            render::DirectionalShadowSettings fixedSh{};
            fixedSh.mode = render::DirectionalShadowMode::Csm;
            fixedSh.splitMode = render::ShadowSplitMode::Fixed;
            fixedSh.resolution = 512u;
            render::RenderPipelineOutputs fixedOut{};
            runRender(
                {160u, 90u},
                fixedSh,
                render::OcclusionCullingMode::FrustumOnly,
                false,
                false,
                false,
                nullptr,
                &fixedOut);
            CHECK(fixedOut.ranCsm);
            CHECK_FALSE(fixedOut.ranSdsm);
            CHECK(fixedOut.additionalSdsmMemoryBytes == 0u);

            // 2. AdaptiveRange 4-cascade + SortedAlpha + BindingTrace + color parity capture
            render::DirectionalShadowSettings adaptSh = fixedSh;
            adaptSh.splitMode = render::ShadowSplitMode::AdaptiveRange;
            render::RenderPipelineOutputs adaptOut{};
            auto* dstPixels =
                (backend == rhi::BindingBackendPreference::Auto) ? &heapPixels : &setPixels;
            runRender(
                {160u, 90u},
                adaptSh,
                render::OcclusionCullingMode::FrustumOnly,
                false,
                false,
                true,
                dstPixels,
                &adaptOut);
            CHECK(adaptOut.ranCsm);
            CHECK(adaptOut.ranSdsm);
            CHECK(adaptOut.additionalSdsmMemoryBytes > 0u);

            // 3. AdaptiveRange 1-cascade + OIT
            auto adapt1 = adaptSh;
            adapt1.cascadeCount = 1u;
            runRender(
                {160u, 90u},
                adapt1,
                render::OcclusionCullingMode::FrustumOnly,
                false,
                (*renderer)->oitSupport().supported,
                false);

            // 4. All 4 HZB modes + TAA Jitter + Resize (Mode D Two-Pass reads final GBuffer depth)
            for (auto occ :
                 {render::OcclusionCullingMode::FrustumOnly,
                  render::OcclusionCullingMode::DepthPrepass,
                  render::OcclusionCullingMode::HzbCurrentFrame,
                  render::OcclusionCullingMode::HzbTwoPass}) {
                runRender({160u, 90u}, adaptSh, occ, true, false, false);
            }
            runRender(
                {193u, 111u},
                adaptSh,
                render::OcclusionCullingMode::HzbTwoPass,
                true,
                false,
                false);

            // 5. All 5 SDSM Debug Views render cleanly
            for (std::uint32_t m = 1u; m < render::kShadowDebugViewCount; ++m) {
                auto dbgSh = adaptSh;
                dbgSh.debugView = static_cast<render::ShadowDebugView>(m);
                render::RenderPipelineOutputs dbgOut{};
                runRender(
                    {128u, 72u},
                    dbgSh,
                    render::OcclusionCullingMode::FrustumOnly,
                    false,
                    false,
                    false,
                    nullptr,
                    &dbgOut);
                CHECK(dbgOut.sdsmDebugVis.valid());
            }

            REQUIRE((*renderer)->close().has_value());
            (*world).reset();
        }

        h.closeAndVerifyClean();
    }

    REQUIRE(heapPixels.size() == setPixels.size());
    REQUIRE(!heapPixels.empty());
    int maxDiff = 0;
    for (std::size_t i = 0u; i < heapPixels.size(); ++i) {
        maxDiff = std::max(maxDiff, std::abs(int(heapPixels[i]) - int(setPixels[i])));
    }
    CHECK(maxDiff <= 1);
}

// ============================================================================
// GPU T145.4: Stability, Hysteresis, Transparent Union, Off-Screen Caster,
// All-Sky Fallback, Freeze, Multi-View Isolation, CancelFrame Rollback
// ============================================================================

TEST_CASE(
    "T145.4 GPU SDSM stability, history hysteresis/expansion, cut/resize/sceneGen reset, "
    "all-sky fallback, multi-view isolation, and cancelFrame preservation",
    "[render-sdsm-stability-gpu]") {
    for (auto backend :
         {rhi::BindingBackendPreference::Auto, rhi::BindingBackendPreference::DescriptorSet13}) {
        auto h = RgGpuHarness::open(
            backend == rhi::BindingBackendPreference::Auto ? "sdsm-stab-heap" : "sdsm-stab-set",
            backend);
        auto& dev = *h.device;

        {
            auto renderer = render::Renderer::create(dev, fs::path(AR_TEST_SHADER_DIR));
            REQUIRE(renderer.has_value());
            REQUIRE((*renderer)->prepareOutput(rhi::Format::Rgba8Unorm).has_value());

            const auto wideScene = makeShadowTestScene(true, true, true, false, false);
            const auto nearScene = makeShadowTestScene(true, false, false, false, false);
            const auto emptyScene = makeShadowTestScene(false, false, false, false, false);
            const auto transOnlyScene = makeShadowTestScene(false, false, false, true, false);

            auto wideWorld = render::RenderWorld::create(dev, wideScene);
            auto nearWorld = render::RenderWorld::create(dev, nearScene);
            auto emptyWorld = render::RenderWorld::create(dev, emptyScene);
            auto transWorld = render::RenderWorld::create(dev, transOnlyScene);
            REQUIRE(wideWorld.has_value());
            REQUIRE(nearWorld.has_value());
            REQUIRE(emptyWorld.has_value());
            REQUIRE(transWorld.has_value());

            const auto dirLight = render::defaultDirectionalLight();
            render::DirectionalShadowSettings sh{};
            sh.mode = render::DirectionalShadowMode::Csm;
            sh.splitMode = render::ShadowSplitMode::AdaptiveRange;
            sh.resolution = 512u;
            sh.cascadeCount = 4u;
            sh.maxDistance = 80.0F;
            sh.adaptiveRangePadding = 0.0F;
            sh.adaptiveShrinkRate = 0.25F;
            sh.adaptiveHysteresisFrames = 2u;

            const render::RgBufferSyncState hostRead{
                rhi::PipelineStage::Host, rhi::AccessFlags::HostRead};

            const auto renderAndReadStats = [&](render::RenderWorld& worldRef,
                                                const render::StaticRenderInput& scene,
                                                render::ViewHistoryKey key,
                                                std::uint64_t sceneGen,
                                                rhi::Extent2D extent,
                                                bool cameraCut,
                                                bool freezeRange,
                                                bool cancelInsteadOfSubmit,
                                                gpu::SdsmReadbackStatsGpu* outStats) {
                auto bounds = render::computeSceneWorldBounds(scene);
                REQUIRE(bounds.has_value());
                const auto lighting = makeDirectionalLightingState(dirLight, *bounds);

                rhi::ImageDesc targetDesc{};
                targetDesc.format = rhi::Format::Rgba8Unorm;
                targetDesc.width = extent.width;
                targetDesc.height = extent.height;
                targetDesc.usage = rhi::ImageUsage::ColorAttachment | rhi::ImageUsage::TransferSrc |
                                   rhi::ImageUsage::Sampled;
                auto targetImg = dev.images().create(targetDesc);
                REQUIRE(targetImg.has_value());

                auto cam = makeReverseZCamera(
                    {0.0F, 3.0F, 4.0F},
                    {0.0F, 1.0F, -12.0F},
                    60.0F,
                    float(extent.width) / float(extent.height));
                auto curSh = sh;
                curSh.freezeAdaptiveRange = freezeRange;

                render::ViewWorkInput vi{};
                vi.camera = cam;
                vi.lighting = lighting;
                vi.useGpuCull = true;
                vi.shadowsPipelineEnabled = true;
                vi.shadowResolution = curSh.resolution;
                vi.shadowSettings = curSh;
                vi.sceneBounds = *bounds;
                vi.indirectCapacity = 128u;
                vi.viewId = key.viewId;
                vi.historyKey = key;
                vi.sceneGeneration = sceneGen;
                vi.cameraCut = cameraCut;
                vi.renderExtent = extent;

                auto frame = render::RenderFrame::begin(**renderer);
                REQUIRE(frame.has_value());
                REQUIRE(frame->prepareWorld(worldRef, vi).has_value());
                auto prep = frame->prepareView(vi);
                REQUIRE(prep.has_value());

                render::RenderOutputTarget outTarget{};
                outTarget.image = *targetImg;
                outTarget.format = rhi::Format::Rgba8Unorm;
                outTarget.extent = extent;
                outTarget.finalLayout = rhi::ImageLayout::TransferSrc;
                outTarget.isSrgbFormat = false;

                auto pipeOut = frame->appendSceneView(outTarget, *prep);
                REQUIRE(pipeOut.has_value());
                REQUIRE(pipeOut->sdsmStats.valid());

                if (cancelInsteadOfSubmit) {
                    frame->cancel();
                } else {
                    auto rb = dev.buffers().create(
                        {sizeof(gpu::SdsmReadbackStatsGpu),
                         rhi::BufferUsage::TransferDst,
                         rhi::MemoryDomain::GpuToCpu});
                    REQUIRE(rb.has_value());
                    const auto rgRb = (*renderer)->graph().importBuffer(
                        "SdsmStatsRb", dev.buffers(), *rb, {}, hostRead);
                    struct CopyS {
                        render::RgTransferBuffer s{};
                        render::RgTransferBuffer d{};
                    };
                    (*renderer)->graph().addTransferPass<CopyS>(
                        "CopySdsmStats",
                        [&](render::TransferPassBuilder& b, CopyS& d) {
                            d.s = b.readBuffer(pipeOut->sdsmStats);
                            d.d = b.writeBuffer(rgRb).token;
                        },
                        [](render::TransferContext& ctx, const CopyS& d) {
                            const rhi::BufferCopyRegion r{
                                0u, 0u, sizeof(gpu::SdsmReadbackStatsGpu)};
                            ctx.copyBuffer(d.s, d.d, std::span{&r, 1u});
                        },
                        render::RgPassFlags::SideEffect);
                    auto sp = frame->submit();
                    REQUIRE(sp.has_value());
                    REQUIRE(dev.queues().wait(*sp).has_value());
                    if (outStats != nullptr) {
                        REQUIRE(dev.buffers().invalidate(*rb).has_value());
                        REQUIRE(dev.buffers().read(
                            *rb, 0u, std::as_writable_bytes(std::span{outStats, 1u})));
                    }
                    static_cast<void>(dev.buffers().destroy(*rb));
                }

                static_cast<void>(dev.images().destroy(*targetImg));
            };

            const render::ViewHistoryKey viewA{10u, 1u};
            const render::ViewHistoryKey viewB{20u, 1u};

            // 1. Cold start on wideScene establishes history.
            gpu::SdsmReadbackStatsGpu s0{};
            renderAndReadStats(
                **wideWorld, wideScene, viewA, 1u, {160u, 90u}, false, false, false, &s0);
            CHECK(s0.meta.x > 0u);
            CHECK((s0.meta.y & gpu::kSdsmFlagFallbackToFixed) == 0u);
            CHECK((*renderer)->totalShadowRangeHistoryVramBytes() > 0u);

            // 2. Cancelled frame with cameraCut/emptyScene MUST NOT corrupt viewA's history.
            renderAndReadStats(
                **emptyWorld, emptyScene, viewA, 1u, {160u, 90u}, true, false, true, nullptr);

            // 3. ViewB runs emptyScene (all-sky fallback) independently without affecting ViewA.
            gpu::SdsmReadbackStatsGpu sB{};
            renderAndReadStats(
                **emptyWorld, emptyScene, viewB, 1u, {160u, 90u}, false, false, false, &sB);
            CHECK((sB.meta.y & gpu::kSdsmFlagFallbackToFixed) != 0u);

            // 4. ViewA with freezeAdaptiveRange=true locks s0's range even on emptyScene!
            gpu::SdsmReadbackStatsGpu sFrozen{};
            renderAndReadStats(
                **emptyWorld, emptyScene, viewA, 1u, {160u, 90u}, false, true, false, &sFrozen);
            CHECK((sFrozen.meta.y & gpu::kSdsmFlagFrozen) != 0u);
            CHECK(
                sFrozen.rawAndEffectiveRange.z ==
                Catch::Approx(s0.rawAndEffectiveRange.z).margin(1e-3F));
            CHECK(
                sFrozen.rawAndEffectiveRange.w ==
                Catch::Approx(s0.rawAndEffectiveRange.w).margin(1e-3F));

            // 5. Transparent-only scene merges transparent receiver depth bounds.
            gpu::SdsmReadbackStatsGpu sTrans{};
            renderAndReadStats(
                **transWorld, transOnlyScene, viewA, 2u, {160u, 90u}, false, false, false, &sTrans);
            CHECK((sTrans.meta.y & gpu::kSdsmFlagUsedTransparentBounds) != 0u);
            CHECK((sTrans.meta.y & gpu::kSdsmFlagFallbackToFixed) == 0u);

            // 6. CameraCut immediately resets history (no hysteresis carry-over).
            gpu::SdsmReadbackStatsGpu sCut{};
            renderAndReadStats(
                **nearWorld, nearScene, viewA, 2u, {160u, 90u}, true, false, false, &sCut);
            CHECK((sCut.meta.y & gpu::kSdsmFlagHeldByHysteresis) == 0u);
            CHECK(sCut.meta.w == sh.adaptiveHysteresisFrames);

            // 7. B-03 GPU end-to-end: FreezeAdaptiveRange + CameraCut keeps frozen range,
            //    unfreeze immediately re-initializes, FreezeFrustum locks range while camera moves,
            //    and sceneGeneration change overrides freeze.
            {
                const render::ViewHistoryKey viewFreeze{30u, 1u};
                gpu::SdsmReadbackStatsGpu sf0{};
                renderAndReadStats(
                    **wideWorld,
                    wideScene,
                    viewFreeze,
                    10u,
                    {160u, 90u},
                    false,
                    false,
                    false,
                    &sf0);
                CHECK((sf0.meta.y & gpu::kSdsmFlagFallbackToFixed) == 0u);

                // Freeze + CameraCut on same scene MUST preserve sf0 range (freeze > cameraCut).
                gpu::SdsmReadbackStatsGpu sfCut{};
                renderAndReadStats(
                    **emptyWorld,
                    emptyScene,
                    viewFreeze,
                    10u,
                    {160u, 90u},
                    true,
                    true,
                    false,
                    &sfCut);
                CHECK((sfCut.meta.y & gpu::kSdsmFlagFrozen) != 0u);
                CHECK(
                    sfCut.rawAndEffectiveRange.z ==
                    Catch::Approx(sf0.rawAndEffectiveRange.z).margin(1e-3F));
                CHECK(
                    sfCut.rawAndEffectiveRange.w ==
                    Catch::Approx(sf0.rawAndEffectiveRange.w).margin(1e-3F));

                // Unfreeze MUST immediately re-initialize on nearScene (not hysteresis-held).
                gpu::SdsmReadbackStatsGpu sfUnfrozen{};
                renderAndReadStats(
                    **nearWorld,
                    nearScene,
                    viewFreeze,
                    10u,
                    {160u, 90u},
                    false,
                    false,
                    false,
                    &sfUnfrozen);
                CHECK((sfUnfrozen.meta.y & gpu::kSdsmFlagFrozen) == 0u);
                CHECK((sfUnfrozen.meta.y & gpu::kSdsmFlagHeldByHysteresis) == 0u);
                CHECK(sfUnfrozen.meta.w == sh.adaptiveHysteresisFrames);

                // FreezeFrustum alone (freezeAdaptiveRange == false) with a moved live camera
                // MUST lock the frozen range instead of mixing live camera depth with frozen proj.
                auto bounds = render::computeSceneWorldBounds(emptyScene);
                REQUIRE(bounds.has_value());
                const auto lighting = makeDirectionalLightingState(dirLight, *bounds);
                rhi::ImageDesc targetDesc{};
                targetDesc.format = rhi::Format::Rgba8Unorm;
                targetDesc.width = 160u;
                targetDesc.height = 90u;
                targetDesc.usage = rhi::ImageUsage::ColorAttachment | rhi::ImageUsage::TransferSrc |
                                   rhi::ImageUsage::Sampled;
                auto targetImg = dev.images().create(targetDesc);
                REQUIRE(targetImg.has_value());

                const auto frozenCam = makeReverseZCamera(
                    {0.0F, 3.0F, 4.0F}, {0.0F, 1.0F, -12.0F}, 60.0F, 160.0F / 90.0F);
                const auto movedCam = makeReverseZCamera(
                    {12.0F, 8.0F, 18.0F}, {0.0F, 0.0F, -30.0F}, 60.0F, 160.0F / 90.0F);
                auto curSh = sh;
                curSh.freezeFrustum = true;
                curSh.freezeAdaptiveRange = false;

                render::ViewWorkInput vi{};
                vi.camera = movedCam;
                vi.frozenShadowCamera = frozenCam;
                vi.lighting = lighting;
                vi.useGpuCull = true;
                vi.shadowsPipelineEnabled = true;
                vi.shadowResolution = curSh.resolution;
                vi.shadowSettings = curSh;
                vi.sceneBounds = *bounds;
                vi.indirectCapacity = 128u;
                vi.viewId = viewFreeze.viewId;
                vi.historyKey = viewFreeze;
                vi.sceneGeneration = 10u;
                vi.renderExtent = {160u, 90u};

                auto frame = render::RenderFrame::begin(**renderer);
                REQUIRE(frame.has_value());
                REQUIRE(frame->prepareWorld(**emptyWorld, vi).has_value());
                auto prep = frame->prepareView(vi);
                REQUIRE(prep.has_value());
                render::RenderOutputTarget outTarget{};
                outTarget.image = *targetImg;
                outTarget.format = rhi::Format::Rgba8Unorm;
                outTarget.extent = {160u, 90u};
                outTarget.finalLayout = rhi::ImageLayout::TransferSrc;
                auto pipeOut = frame->appendSceneView(outTarget, *prep);
                REQUIRE(pipeOut.has_value());
                REQUIRE(pipeOut->sdsmStats.valid());

                auto rb = dev.buffers().create(
                    {sizeof(gpu::SdsmReadbackStatsGpu),
                     rhi::BufferUsage::TransferDst,
                     rhi::MemoryDomain::GpuToCpu});
                REQUIRE(rb.has_value());
                const auto rgRb = (*renderer)->graph().importBuffer(
                    "SdsmStatsFreezeFrustumRb", dev.buffers(), *rb, {}, hostRead);
                struct CopyS {
                    render::RgTransferBuffer s{};
                    render::RgTransferBuffer d{};
                };
                (*renderer)->graph().addTransferPass<CopyS>(
                    "CopySdsmFreezeFrustumStats",
                    [&](render::TransferPassBuilder& b, CopyS& d) {
                        d.s = b.readBuffer(pipeOut->sdsmStats);
                        d.d = b.writeBuffer(rgRb).token;
                    },
                    [](render::TransferContext& ctx, const CopyS& d) {
                        const rhi::BufferCopyRegion r{0u, 0u, sizeof(gpu::SdsmReadbackStatsGpu)};
                        ctx.copyBuffer(d.s, d.d, std::span{&r, 1u});
                    },
                    render::RgPassFlags::SideEffect);
                auto sp = frame->submit();
                REQUIRE(sp.has_value());
                REQUIRE(dev.queues().wait(*sp).has_value());
                gpu::SdsmReadbackStatsGpu sfFrustum{};
                REQUIRE(dev.buffers().invalidate(*rb).has_value());
                REQUIRE(
                    dev.buffers().read(*rb, 0u, std::as_writable_bytes(std::span{&sfFrustum, 1u})));
                static_cast<void>(dev.buffers().destroy(*rb));
                static_cast<void>(dev.images().destroy(*targetImg));

                CHECK((sfFrustum.meta.y & gpu::kSdsmFlagFrozen) != 0u);
                CHECK(
                    sfFrustum.rawAndEffectiveRange.z ==
                    Catch::Approx(sfUnfrozen.rawAndEffectiveRange.z).margin(1e-3F));
                CHECK(
                    sfFrustum.rawAndEffectiveRange.w ==
                    Catch::Approx(sfUnfrozen.rawAndEffectiveRange.w).margin(1e-3F));

                // Scene generation change MUST override freezeAdaptiveRange and reset history.
                gpu::SdsmReadbackStatsGpu sfNewScene{};
                renderAndReadStats(
                    **wideWorld,
                    wideScene,
                    viewFreeze,
                    11u,
                    {160u, 90u},
                    false,
                    true,
                    false,
                    &sfNewScene);
                CHECK((sfNewScene.meta.y & gpu::kSdsmFlagFallbackToFixed) == 0u);
                CHECK(
                    sfNewScene.rawAndEffectiveRange.w ==
                    Catch::Approx(sf0.rawAndEffectiveRange.w).margin(0.05F));

                (*renderer)->destroyViewHistory(viewFreeze);
            }

            (*renderer)->destroyViewHistory(viewA);
            (*renderer)->destroyViewHistory(viewB);
            CHECK((*renderer)->totalShadowRangeHistoryVramBytes() == 0u);

            REQUIRE((*renderer)->close().has_value());
            (*transWorld).reset();
            (*emptyWorld).reset();
            (*nearWorld).reset();
            (*wideWorld).reset();
        }

        h.closeAndVerifyClean();
    }
}

TEST_CASE(
    "B-03/B-04 ShadowRangeHistoryStore freeze/projection precedence, non-blocking 4-slot "
    "exhaustion fallback, and zero-wait async retirement",
    "[render-sdsm-stability-gpu]") {
    auto h = RgGpuHarness::open("sdsm-history-store-b03-b04", rhi::BindingBackendPreference::Auto);
    auto& dev = *h.device;

    {
        render::ShadowRangeHistoryStore store(dev);
        const render::ViewHistoryKey key{77u, 1u};
        const auto camBase = makeReverseZCamera(
            {0.0F, 3.0F, 4.0F}, {0.0F, 1.0F, -12.0F}, 60.0F, 16.0F / 9.0F, 0.1F, 200.0F);
        const auto camFov = makeReverseZCamera(
            {0.0F, 3.0F, 4.0F}, {0.0F, 1.0F, -12.0F}, 75.0F, 16.0F / 9.0F, 0.1F, 200.0F);
        const auto camNearFar = makeReverseZCamera(
            {0.0F, 3.0F, 4.0F}, {0.0F, 1.0F, -12.0F}, 60.0F, 16.0F / 9.0F, 0.5F, 500.0F);

        const auto makeReq = [&](const render::CameraData& cam,
                                 std::uint64_t sceneGen = 1u,
                                 rhi::Extent2D extent = {160u, 90u},
                                 bool cameraCut = false,
                                 bool freezeRange = false,
                                 bool freezeFrustum = false) {
            return render::ShadowRangeHistoryBeginRequest{
                .key = key,
                .sceneGeneration = sceneGen,
                .extent = extent,
                .unjitteredProj = cam.effectiveUnjitteredProj(),
                .nearPlane = cam.nearPlane,
                .farPlane = cam.farPlane,
                .cameraCut = cameraCut,
                .freezeAdaptiveRange = freezeRange,
                .freezeFrustum = freezeFrustum,
            };
        };

        // Cold start -> establishes history.
        auto l0 = store.beginView(makeReq(camBase));
        REQUIRE(l0.has_value());
        CHECK_FALSE(l0->hasValidPrevHistory);
        CHECK(l0->resetHistory);
        CHECK_FALSE(l0->slotExhausted);
        REQUIRE(l0->nextHistoryBuffer.valid());
        store.commitPendingFrame(rhi::SyncPoint{});

        // Routine TAA jitter (proj changes, unjitteredProj unchanged) MUST NOT reset history.
        auto camJittered = camBase;
        camJittered.proj[2][0] += 0.005F;
        camJittered.proj[2][1] -= 0.003F;
        auto lJitter = store.beginView(makeReq(camJittered));
        REQUIRE(lJitter.has_value());
        CHECK(lJitter->hasValidPrevHistory);
        CHECK_FALSE(lJitter->resetHistory);
        store.commitPendingFrame(rhi::SyncPoint{});

        // FOV / projection change MUST reset history.
        auto lFov = store.beginView(makeReq(camFov));
        REQUIRE(lFov.has_value());
        CHECK_FALSE(lFov->hasValidPrevHistory);
        CHECK(lFov->resetHistory);
        store.commitPendingFrame(rhi::SyncPoint{});

        // Near/far clip change MUST reset history.
        auto lClip = store.beginView(makeReq(camNearFar));
        REQUIRE(lClip.has_value());
        CHECK_FALSE(lClip->hasValidPrevHistory);
        CHECK(lClip->resetHistory);
        store.commitPendingFrame(rhi::SyncPoint{});

        // Freeze + CameraCut on same scene/projection preserves history (freeze > cameraCut).
        auto lFreezeCut = store.beginView(makeReq(camNearFar, 1u, {160u, 90u}, true, true, false));
        REQUIRE(lFreezeCut.has_value());
        CHECK(lFreezeCut->hasValidPrevHistory);
        CHECK_FALSE(lFreezeCut->resetHistory);
        store.commitPendingFrame(rhi::SyncPoint{});

        // Both freeze flags active -> turning off only one keeps frozen history.
        auto lBothFreeze = store.beginView(makeReq(camNearFar, 1u, {160u, 90u}, false, true, true));
        REQUIRE(lBothFreeze.has_value());
        CHECK(lBothFreeze->hasValidPrevHistory);
        store.commitPendingFrame(rhi::SyncPoint{});

        auto lOnlyFrustum =
            store.beginView(makeReq(camNearFar, 1u, {320u, 180u}, true, false, true));
        REQUIRE(lOnlyFrustum.has_value());
        CHECK(lOnlyFrustum->hasValidPrevHistory);
        CHECK_FALSE(lOnlyFrustum->resetHistory);
        store.commitPendingFrame(rhi::SyncPoint{});

        // Unfreezing both MUST immediately reset history to re-initialize from live depth.
        auto lUnfroze = store.beginView(makeReq(camNearFar, 1u, {320u, 180u}, false, false, false));
        REQUIRE(lUnfroze.has_value());
        CHECK_FALSE(lUnfroze->hasValidPrevHistory);
        CHECK(lUnfroze->resetHistory);
        store.commitPendingFrame(rhi::SyncPoint{});

        // Scene generation change MUST reset even when both freeze flags are true.
        auto lSceneChange =
            store.beginView(makeReq(camNearFar, 2u, {320u, 180u}, false, true, true));
        REQUIRE(lSceneChange.has_value());
        CHECK_FALSE(lSceneChange->hasValidPrevHistory);
        CHECK(lSceneChange->resetHistory);
        store.commitPendingFrame(rhi::SyncPoint{});

        // Cold-start freeze on fresh view: frame 0 initializes, frame 1 locks.
        const render::ViewHistoryKey coldKey{78u, 1u};
        auto coldReq = makeReq(camBase, 1u, {160u, 90u}, false, true, false);
        coldReq.key = coldKey;
        auto lCold0 = store.beginView(coldReq);
        REQUIRE(lCold0.has_value());
        CHECK_FALSE(lCold0->hasValidPrevHistory);
        CHECK(lCold0->resetHistory);
        store.commitPendingFrame(rhi::SyncPoint{});

        auto lCold1 = store.beginView(coldReq);
        REQUIRE(lCold1.has_value());
        CHECK(lCold1->hasValidPrevHistory);
        CHECK_FALSE(lCold1->resetHistory);
        store.commitPendingFrame(rhi::SyncPoint{});
        store.destroyView(coldKey);

        // B-04: 4-slot exhaustion with uncompleted GPU SyncPoints MUST NOT call queues().wait().
        // Use a far-future SyncPoint on the graphics queue that will never complete during this
        // test; any blocking wait would hang or fail.
        const rhi::QueueInfo gfxInfo = dev.queues().queueInfo(rhi::QueueType::Graphics);
        const rhi::SyncPoint neverComplete{gfxInfo.physicalId, 0x0000FFFFFFFF0000ull};
        CHECK_FALSE(dev.queues().isComplete(neverComplete).value_or(true));

        const render::ViewHistoryKey stressKey{79u, 1u};
        auto stressReq = makeReq(camBase);
        stressReq.key = stressKey;
        rhi::BufferHandle lastPublishedBuf{};
        for (std::uint32_t i = 0u; i < render::ShadowRangeHistoryStore::kMaxHistorySlots; ++i) {
            auto lease = store.beginView(stressReq);
            REQUIRE(lease.has_value());
            CHECK_FALSE(lease->slotExhausted);
            REQUIRE(lease->nextHistoryBuffer.valid());
            lastPublishedBuf = lease->nextHistoryBuffer;
            store.commitPendingFrame(neverComplete);
        }
        CHECK(store.slotExhaustionCount() == 0u);

        // 5th concurrent in-flight frame: all 4 slots are busy -> non-blocking transient fallback,
        // preserving published read history without waiting or corrupting slots.
        auto lExhausted = store.beginView(stressReq);
        REQUIRE(lExhausted.has_value());
        CHECK(lExhausted->slotExhausted);
        CHECK(lExhausted->hasValidPrevHistory);
        CHECK_FALSE(lExhausted->resetHistory);
        CHECK(lExhausted->prevHistoryBuffer == lastPublishedBuf);
        CHECK_FALSE(lExhausted->nextHistoryBuffer.valid());
        CHECK(store.slotExhaustionCount() == 1u);
        store.commitPendingFrame(neverComplete);

        // Zero-wait async retirement: destroyView with uncompleted SyncPoints MUST return
        // immediately via RHI deferred retirement without calling queues().wait().
        store.destroyView(stressKey);
        store.destroyView(key);
        CHECK(store.activeViewCount() == 0u);
        CHECK(store.totalEstimatedVramBytes() == 0u);
    }

    h.closeAndVerifyClean();
}
