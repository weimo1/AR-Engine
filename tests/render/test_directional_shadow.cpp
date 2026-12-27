#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <numbers>
#include <string>
#include <utility>

#include "assets/StaticAssetCache.h"
#include "render/frame/TemporalCamera.h"
#include "render/frame/ViewPreparation.h"
#include "render/lighting/DirectionalShadow.h"
#include "support/render/StaticSceneRenderer.h"
#include "scene/StaticScene.h"

namespace {

namespace fs = std::filesystem;

std::array<float, 4>
mulMat4Vec4(const std::array<float, 16>& matrix, const std::array<float, 4>& vector) {
    std::array<float, 4> out{};
    for (std::size_t row = 0; row < 4; ++row) {
        out[row] = matrix[row] * vector[0] + matrix[4 + row] * vector[1] +
                   matrix[8 + row] * vector[2] + matrix[12 + row] * vector[3];
    }
    return out;
}

std::array<float, 16>
mulMat4Mat4(const std::array<float, 16>& lhs, const std::array<float, 16>& rhs) {
    std::array<float, 16> out{};
    for (std::size_t col = 0; col < 4; ++col) {
        const auto column =
            mulMat4Vec4(lhs, {rhs[col * 4], rhs[col * 4 + 1], rhs[col * 4 + 2], rhs[col * 4 + 3]});
        for (std::size_t row = 0; row < 4; ++row) {
            out[col * 4 + row] = column[row];
        }
    }
    return out;
}

fs::path testOutputRoot() {
#ifdef _WIN32
    wchar_t output[4096]{};
    std::size_t length = 0;
    REQUIRE(_wgetenv_s(&length, output, std::size(output), L"AR_TEST_OUTPUT_ROOT") == 0);
    REQUIRE(length > 1);
    return output;
#else
    const auto* output = std::getenv("AR_TEST_OUTPUT_ROOT");
    REQUIRE(output != nullptr);
    return output;
#endif
}

struct TempDir {
    fs::path path;

    explicit TempDir(const fs::path& root)
        : path(
              root /
              ("shadow-scene-" +
               std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))) {
        fs::create_directories(path);
    }

    ~TempDir() {
        std::error_code error;
        fs::remove_all(path, error);
    }
};

} // namespace

TEST_CASE(
    "DirectionalShadow fits scene bounds across light directions and enforces contracts",
    "[render-directional-shadow]") {
    SECTION(
        "multi-direction light cameras map all 8 corners into NDC [-1,1]^2 x [0,1] with near < "
        "far") {
        const ar::render::SceneWorldBounds bounds{{-5.0F, -0.2F, -4.7F}, {5.0F, 4.0F, 4.5F}};
        const std::array<std::array<float, 3>, 5> directions{{
            {-0.4F, -0.85F, -0.35F},
            {0.6F, -0.7F, 0.4F},
            {-0.8F, -0.2F, 0.5F},
            {0.0F, -1.0F, 0.0F},
            {0.0F, 1.0F, 0.0F},
        }};

        for (const auto& dir : directions) {
            ar::render::DirectionalLight light{};
            light.direction = dir;
            const auto shadow = ar::render::buildDirectionalShadowView(bounds, light);
            REQUIRE(shadow.has_value());
            CHECK(shadow->zNear >= 0.1F);
            CHECK(shadow->zFar > shadow->zNear);

            const double len = std::sqrt(
                static_cast<double>(dir[0]) * dir[0] + static_cast<double>(dir[1]) * dir[1] +
                static_cast<double>(dir[2]) * dir[2]);
            const std::array<float, 3> forward{
                static_cast<float>(dir[0] / len),
                static_cast<float>(dir[1] / len),
                static_cast<float>(dir[2] / len)};

            float minDot = std::numeric_limits<float>::infinity();
            float maxDot = -std::numeric_limits<float>::infinity();
            float nearCornerDepth = 0.F;
            float farCornerDepth = 0.F;

            for (int mask = 0; mask < 8; ++mask) {
                const std::array<float, 4> corner{
                    (mask & 1) ? bounds.max[0] : bounds.min[0],
                    (mask & 2) ? bounds.max[1] : bounds.min[1],
                    (mask & 4) ? bounds.max[2] : bounds.min[2],
                    1.F};
                const auto clip = mulMat4Vec4(shadow->lightViewProj, corner);
                REQUIRE(std::abs(clip[3] - 1.F) < 1e-5F);
                const float ndcX = clip[0] / clip[3];
                const float ndcY = clip[1] / clip[3];
                const float ndcZ = clip[2] / clip[3];
                CHECK(ndcX >= -1.0F);
                CHECK(ndcX <= 1.0F);
                CHECK(ndcY >= -1.0F);
                CHECK(ndcY <= 1.0F);
                CHECK(ndcZ >= 0.0F);
                CHECK(ndcZ <= 1.0F);

                const float alongForward =
                    corner[0] * forward[0] + corner[1] * forward[1] + corner[2] * forward[2];
                if (alongForward < minDot) {
                    minDot = alongForward;
                    nearCornerDepth = ndcZ;
                }
                if (alongForward > maxDot) {
                    maxDot = alongForward;
                    farCornerDepth = ndcZ;
                }
            }
            CHECK(nearCornerDepth < farCornerDepth);
        }
    }

    SECTION("shadow matrices are invariant to main camera pose changes") {
        const ar::render::SceneWorldBounds bounds{{-4.F, 0.F, -4.F}, {4.F, 3.F, 4.F}};
        const auto light = ar::render::defaultDirectionalLight();
        const auto viewA = ar::render::buildDirectionalShadowView(bounds, light);
        REQUIRE(viewA.has_value());

        // Varying main camera pose changes FrameView but leaves buildDirectionalShadowView
        // identical.
        ar::render::StaticCamera cam1{};
        cam1.position = {0.F, 2.F, 5.F};
        ar::render::StaticCamera cam2 = cam1;
        cam2.position = {3.5F, 1.2F, -1.0F};
        cam2.orientation = {0.F, 0.3826834F, 0.F, 0.9238795F};

        const auto fv1 = ar::render::buildFrameView(cam1, true);
        const auto fv2 = ar::render::buildFrameView(cam2, true);
        REQUIRE(fv1.has_value());
        REQUIRE(fv2.has_value());
        CHECK(fv1->view != fv2->view);

        // Full 4x4 view * viewToWorld == I for rotated/translated camera.
        const auto product = mulMat4Mat4(fv2->view, fv2->viewToWorld);
        for (std::size_t col = 0; col < 4; ++col) {
            for (std::size_t row = 0; row < 4; ++row) {
                const float expected = col == row ? 1.F : 0.F;
                CHECK(product[col * 4 + row] == Catch::Approx(expected).margin(1e-5F));
            }
        }

        const auto viewB = ar::render::buildDirectionalShadowView(bounds, light);
        REQUIRE(viewB.has_value());
        CHECK(viewA->lightViewProj == viewB->lightViewProj);
        CHECK(viewA->lightView == viewB->lightView);
        CHECK(viewA->lightProj == viewB->lightProj);
    }

    SECTION("computeSceneWorldBounds handles empty scenes, transformed meshes, and invalid draws") {
        ar::render::StaticRenderInput emptyInput{};
        const auto emptyBounds = ar::render::computeSceneWorldBounds(emptyInput);
        REQUIRE(emptyBounds.has_value());
        CHECK(emptyBounds->min == std::array{-1.F, -1.F, -1.F});
        CHECK(emptyBounds->max == std::array{1.F, 1.F, 1.F});

        auto mesh = std::make_shared<ar::assets::StaticMesh>();
        mesh->vertices = {
            {{-0.5F, -0.5F, -0.5F}, {0.F, 0.F}},
            {{0.5F, 0.5F, 0.5F}, {1.F, 1.F}},
        };
        ar::render::StaticRenderInput sceneInput{};
        // Scale by (2, 4, 2) and translate by (3, 2, -1) -> world AABB [2,0,-2]..[4,4,0].
        sceneInput.draws.push_back(
            {1u,
             {2.F, 0.F, 0.F, 0.F, 0.F, 4.F, 0.F, 0.F, 0.F, 0.F, 2.F, 0.F, 3.F, 2.F, -1.F, 1.F},
             mesh});
        const auto computed = ar::render::computeSceneWorldBounds(sceneInput);
        REQUIRE(computed.has_value());
        CHECK(computed->min[0] == Catch::Approx(2.F));
        CHECK(computed->min[1] == Catch::Approx(0.F));
        CHECK(computed->min[2] == Catch::Approx(-2.F));
        CHECK(computed->max[0] == Catch::Approx(4.F));
        CHECK(computed->max[1] == Catch::Approx(4.F));
        CHECK(computed->max[2] == Catch::Approx(0.F));

        ar::render::StaticRenderInput nullMeshInput{};
        nullMeshInput.draws.push_back(
            {1u, {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}, nullptr});
        CHECK_FALSE(ar::render::computeSceneWorldBounds(nullMeshInput).has_value());
    }

    SECTION("four-quadrant directional light precedence and invalid parameter rejection") {
        // Quadrant 1: no scene light, shadow pipeline off -> legacy view-space headlamp.
        const auto q1 = ar::render::resolveDirectionalLight(std::nullopt, false);
        REQUIRE(q1.has_value());
        CHECK(q1->legacyViewSpace);
        CHECK_FALSE(q1->castShadows);
        CHECK(q1->intensity == Catch::Approx(6.0F));

        // Quadrant 2: no scene light, shadow pipeline on -> default world directional light.
        const auto q2 = ar::render::resolveDirectionalLight(std::nullopt, true);
        REQUIRE(q2.has_value());
        CHECK_FALSE(q2->legacyViewSpace);
        CHECK(q2->castShadows);
        CHECK(q2->directionWorld == ar::render::defaultDirectionalLight().direction);

        // Quadrant 3: scene light present, shadow pipeline off -> world light, castShadows forced
        // false.
        ar::render::DirectionalLight custom{{0.F, -2.F, 0.F}, {1.F, 0.9F, 0.8F}, 4.5F, true};
        const auto q3 = ar::render::resolveDirectionalLight(custom, false);
        REQUIRE(q3.has_value());
        CHECK_FALSE(q3->legacyViewSpace);
        CHECK_FALSE(q3->castShadows);
        CHECK(q3->directionWorld[1] == Catch::Approx(-1.F));
        CHECK(q3->color == custom.color);
        CHECK(q3->intensity == Catch::Approx(4.5F));

        // Quadrant 4a/4b: scene light present, shadow pipeline on -> respects light.castShadows.
        const auto q4On = ar::render::resolveDirectionalLight(custom, true);
        REQUIRE(q4On.has_value());
        CHECK_FALSE(q4On->legacyViewSpace);
        CHECK(q4On->castShadows);

        custom.castShadows = false;
        const auto q4Off = ar::render::resolveDirectionalLight(custom, true);
        REQUIRE(q4Off.has_value());
        CHECK_FALSE(q4Off->legacyViewSpace);
        CHECK_FALSE(q4Off->castShadows);

        // Invalid directional light / config / bounds rejection.
        const float nan = std::numeric_limits<float>::quiet_NaN();
        const ar::render::SceneWorldBounds validBounds{{-1.F, -1.F, -1.F}, {1.F, 1.F, 1.F}};
        const auto validLight = ar::render::defaultDirectionalLight();

        auto zeroDir = validLight;
        zeroDir.direction = {0.F, 0.F, 0.F};
        CHECK_FALSE(ar::render::buildDirectionalShadowView(validBounds, zeroDir).has_value());
        CHECK_FALSE(ar::render::resolveDirectionalLight(zeroDir, true).has_value());

        auto negIntensity = validLight;
        negIntensity.intensity = -0.1F;
        CHECK_FALSE(ar::render::buildDirectionalShadowView(validBounds, negIntensity).has_value());

        auto negColor = validLight;
        negColor.color = {1.F, -0.01F, 1.F};
        CHECK_FALSE(ar::render::buildDirectionalShadowView(validBounds, negColor).has_value());

        auto nanDir = validLight;
        nanDir.direction[0] = nan;
        CHECK_FALSE(ar::render::buildDirectionalShadowView(validBounds, nanDir).has_value());

        ar::render::DirectionalShadowConfig smallRes{};
        smallRes.resolution = 32u;
        CHECK_FALSE(
            ar::render::buildDirectionalShadowView(validBounds, validLight, smallRes).has_value());

        ar::render::DirectionalShadowConfig hugeRes{};
        hugeRes.resolution = 8192u;
        CHECK_FALSE(
            ar::render::buildDirectionalShadowView(validBounds, validLight, hugeRes).has_value());

        ar::render::DirectionalShadowConfig negBias{};
        negBias.normalBias = -0.01F;
        CHECK_FALSE(
            ar::render::buildDirectionalShadowView(validBounds, validLight, negBias).has_value());

        const ar::render::SceneWorldBounds invertedBounds{{2.F, 0.F, 0.F}, {1.F, 1.F, 1.F}};
        CHECK_FALSE(ar::render::buildDirectionalShadowView(invertedBounds, validLight).has_value());
    }

    SECTION("StaticScene optional directional_light round-trips and keeps v1 scenes compatible") {
        const TempDir temp(testOutputRoot());

        const fs::path legacyPath = temp.path / "legacy.json";
        {
            std::ofstream out(legacyPath, std::ios::binary);
            out << R"({"version":1,"camera":{"position":[0,1,4],"orientation":[0,0,0,1],"fov_y":0.7853982,"near":0.1,"far":50.0},"objects":[]})";
            REQUIRE(out.good());
        }
        const auto loadedLegacy = ar::scene::StaticScene::load(legacyPath);
        REQUIRE(loadedLegacy.has_value());
        CHECK_FALSE(loadedLegacy->directionalLight().has_value());

        const fs::path savedLegacy = temp.path / "legacy_saved.json";
        REQUIRE(loadedLegacy->save(savedLegacy).has_value());
        const auto reloadedLegacy = ar::scene::StaticScene::load(savedLegacy);
        REQUIRE(reloadedLegacy.has_value());
        CHECK_FALSE(reloadedLegacy->directionalLight().has_value());

        const fs::path litPath = temp.path / "lit.json";
        {
            std::ofstream out(litPath, std::ios::binary);
            out << R"({"version":1,"camera":{"position":[0,1,4],"orientation":[0,0,0,1],"fov_y":0.7853982,"near":0.1,"far":50.0},"directional_light":{"direction":[-0.3,-0.9,-0.2],"color":[1.0,0.95,0.9],"intensity":5.5,"cast_shadows":false},"objects":[]})";
            REQUIRE(out.good());
        }
        const auto loadedLit = ar::scene::StaticScene::load(litPath);
        REQUIRE(loadedLit.has_value());
        REQUIRE(loadedLit->directionalLight().has_value());
        CHECK(loadedLit->directionalLight()->direction == std::array{-0.3F, -0.9F, -0.2F});
        CHECK(loadedLit->directionalLight()->color == std::array{1.0F, 0.95F, 0.9F});
        CHECK(loadedLit->directionalLight()->intensity == Catch::Approx(5.5F));
        CHECK_FALSE(loadedLit->directionalLight()->castShadows);

        const fs::path savedLit = temp.path / "lit_saved.json";
        REQUIRE(loadedLit->save(savedLit).has_value());
        const auto reloadedLit = ar::scene::StaticScene::load(savedLit);
        REQUIRE(reloadedLit.has_value());
        CHECK(reloadedLit->directionalLight() == loadedLit->directionalLight());

        // Reject invalid directional_light payloads.
        const std::array<const char*, 4> invalidLights{
            R"({"direction":[0,0,0]})",
            R"({"direction":[0,-1,0],"color":[-1,1,1]})",
            R"({"direction":[0,-1,0],"intensity":-1.0})",
            R"({"direction":[0,-1,0],"cast_shadows":"yes"})",
        };
        for (std::size_t i = 0; i < invalidLights.size(); ++i) {
            const fs::path badPath = temp.path / ("bad_light_" + std::to_string(i) + ".json");
            {
                std::ofstream out(badPath, std::ios::binary);
                out << R"({"version":1,"camera":{"position":[0,1,4],"orientation":[0,0,0,1],"fov_y":0.7853982,"near":0.1,"far":50.0},"directional_light":)"
                    << invalidLights[i] << R"(,"objects":[]})";
                REQUIRE(out.good());
            }
            const auto bad = ar::scene::StaticScene::load(badPath);
            REQUIRE_FALSE(bad.has_value());
            CHECK(bad.error().stage == ar::scene::FileStage::Validate);
        }
    }
}

TEST_CASE(
    "T135 CascadeBuilder computes stable practical splits, texel-snapped cascades, and off-screen "
    "caster bounds",
    "[render-directional-shadow]") {
    using namespace ar::render;

    const auto makeCamera = [](std::array<float, 3> pos,
                               std::array<float, 4> orient,
                               float nearP = 0.1F,
                               float farP = 200.0F,
                               ar::rhi::Extent2D extent = {1920u, 1080u}) {
        StaticCamera sc{};
        sc.position = pos;
        sc.orientation = orient;
        sc.nearPlane = nearP;
        sc.farPlane = farP;
        sc.verticalFovRadians = 0.9F;
        auto cam = buildCameraData(sc, extent);
        REQUIRE(cam.has_value());
        return *cam;
    };

    SECTION("Practical split formula matches exact mix(uniform, log, lambda) and stays monotonic") {
        const float nearZ = 0.1F;
        const float farZ = 200.0F;
        const float maxDist = 80.0F;
        for (float lambda : {0.0F, 0.5F, 0.75F, 1.0F}) {
            const auto splits =
                CascadeBuilder::computePracticalSplits(nearZ, farZ, maxDist, lambda, 4u);
            REQUIRE(splits.has_value());
            float prev = nearZ;
            for (std::uint32_t i = 0u; i < 4u; ++i) {
                const double p = static_cast<double>(i + 1u) / 4.0;
                const double u = nearZ + (maxDist - nearZ) * p;
                const double l = nearZ * std::pow(maxDist / nearZ, p);
                const float expected = static_cast<float>(u + lambda * (l - u));
                CHECK((*splits)[i] == Catch::Approx(expected).margin(1e-4F));
                CHECK((*splits)[i] > prev);
                prev = (*splits)[i];
            }
            CHECK((*splits)[3] == Catch::Approx(maxDist).margin(1e-4F));
        }

        // maxShadowDistance > cameraFar clamps safely to cameraFar.
        const auto clamped = CascadeBuilder::computePracticalSplits(0.1F, 50.0F, 200.0F, 0.75F, 4u);
        REQUIRE(clamped.has_value());
        CHECK((*clamped)[3] == Catch::Approx(50.0F).margin(1e-4F));
    }

    SECTION("TAA Halton jitter produces bit-exact identical cascade matrices") {
        const auto baseCam = makeCamera({2.0F, 1.8F, 6.0F}, {0.F, 0.F, 0.F, 1.F});
        const auto light = defaultDirectionalLight();
        const SceneWorldBounds bounds{{-30.F, -5.F, -30.F}, {30.F, 25.F, 30.F}};
        const CascadeShadowConfig cfg{};

        const auto baseline = CascadeBuilder::build(baseCam, light, cfg, bounds);
        REQUIRE(baseline.has_value());
        REQUIRE(baseline->cascadeCount == 4u);

        for (std::uint32_t phase = 0u; phase < 8u; ++phase) {
            const auto jitter = halton23JitterPixels(phase, 8u);
            const CameraData jittered = applyCameraJitter(baseCam, {1920u, 1080u}, jitter);
            CHECK(jittered.proj != baseCam.proj);

            const auto result = CascadeBuilder::build(jittered, light, cfg, bounds);
            REQUIRE(result.has_value());
            CHECK(*result == *baseline);
        }
    }

    SECTION("Bounding sphere radius stays constant and texel snapping eliminates sub-texel crawl") {
        const auto light = defaultDirectionalLight();
        const SceneWorldBounds bounds{{-60.F, -10.F, -60.F}, {60.F, 40.F, 60.F}};
        CascadeShadowConfig cfg{};
        cfg.resolution = 1024u;
        cfg.maxShadowDistance = 80.0F;

        const auto cam0 = makeCamera({0.0F, 2.0F, 0.0F}, {0.F, 0.F, 0.F, 1.F});
        const auto csm0 = CascadeBuilder::build(cam0, light, cfg, bounds);
        REQUIRE(csm0.has_value());

        // Static reference world point inside cascade 0..3.
        const std::array<float, 4> staticWorldPoint{1.25F, 0.75F, -4.5F, 1.0F};
        std::array<std::array<double, 2>, 4> refTexelCoords{};
        for (std::uint32_t c = 0u; c < 4u; ++c) {
            const auto clip = mulMat4Vec4(csm0->cascades[c].lightViewProj, staticWorldPoint);
            const double u = (static_cast<double>(clip[0]) * 0.5 + 0.5) * cfg.resolution;
            const double v = (static_cast<double>(clip[1]) * 0.5 + 0.5) * cfg.resolution;
            refTexelCoords[c] = {u, v};
        }

        // Translate and rotate main camera smoothly across 12 poses.
        for (int step = 1; step <= 12; ++step) {
            const float yaw = static_cast<float>(step) * 0.13F;
            const float pitch = static_cast<float>(step % 3 - 1) * 0.08F;
            const float cy = std::cos(yaw * 0.5F);
            const float sy = std::sin(yaw * 0.5F);
            const float cp = std::cos(pitch * 0.5F);
            const float sp = std::sin(pitch * 0.5F);
            const std::array<float, 4> orient{sp * cy, cp * sy, -sp * sy, cp * cy};
            const auto cam = makeCamera(
                {static_cast<float>(step) * 0.37F,
                 2.0F + static_cast<float>(step) * 0.09F,
                 -static_cast<float>(step) * 0.23F},
                orient);
            const auto csm = CascadeBuilder::build(cam, light, cfg, bounds);
            REQUIRE(csm.has_value());

            for (std::uint32_t c = 0u; c < 4u; ++c) {
                // Rotation-invariant sphere radius & worldTexelSize remain exact.
                CHECK(csm->cascades[c].sphereRadius == csm0->cascades[c].sphereRadius);
                CHECK(csm->cascades[c].worldTexelSize == csm0->cascades[c].worldTexelSize);
                if (c > 0u) {
                    CHECK(csm->cascades[c].worldTexelSize > csm->cascades[c - 1u].worldTexelSize);
                    CHECK(csm->cascades[c].normalBiasWorld > csm->cascades[c - 1u].normalBiasWorld);
                }

                // Static world point moves strictly by INTEGER shadow texels (zero sub-texel
                // crawl).
                const auto clip = mulMat4Vec4(csm->cascades[c].lightViewProj, staticWorldPoint);
                const double u = (static_cast<double>(clip[0]) * 0.5 + 0.5) * cfg.resolution;
                const double v = (static_cast<double>(clip[1]) * 0.5 + 0.5) * cfg.resolution;
                const double du = u - refTexelCoords[c][0];
                const double dv = v - refTexelCoords[c][1];
                const double fracErrU = std::abs(du - std::round(du));
                const double fracErrV = std::abs(dv - std::round(dv));
                CHECK(fracErrU < 1e-3);
                CHECK(fracErrV < 1e-3);
            }
        }
    }

    SECTION(
        "Off-screen upstream casters outside main camera frustum stay inside Standard-Z [0, 1]") {
        // Camera looks along -Z from origin; light shines along +Z/-Y (from behind the camera!).
        const auto cam = makeCamera({0.0F, 1.5F, 0.0F}, {0.F, 0.F, 0.F, 1.F});
        DirectionalLight light{};
        light.direction = {0.0F, -0.7071068F, -0.7071068F}; // light comes from +Y/+Z behind camera
        // Off-screen tower at (0, 20, +18) is BEHIND camera (z = +18 > 0) and casts onto z = -2.
        const SceneWorldBounds bounds{{-25.F, 0.F, -40.F}, {25.F, 25.F, 25.F}};
        const auto csm = CascadeBuilder::build(cam, light, {}, bounds);
        REQUIRE(csm.has_value());

        const std::array<float, 4> offscreenCaster{0.0F, 20.0F, 18.0F, 1.0F};
        const std::array<float, 4> receiverInFront{0.0F, 0.0F, -2.0F, 1.0F};
        const auto casterClip = mulMat4Vec4(csm->cascades[0].lightViewProj, offscreenCaster);
        const auto recvClip = mulMat4Vec4(csm->cascades[0].lightViewProj, receiverInFront);
        CHECK(casterClip[2] >= 0.0F);
        CHECK(casterClip[2] <= 1.0F);
        CHECK(recvClip[2] >= 0.0F);
        CHECK(recvClip[2] <= 1.0F);
        // Upstream caster must have smaller Standard-Z depth than downstream receiver.
        CHECK(casterClip[2] < recvClip[2]);
    }

    SECTION("Edge cases: collinear up light, empty/no bounds, near/far changes, invalid configs") {
        const auto cam = makeCamera({0.F, 2.F, 5.F}, {0.F, 0.F, 0.F, 1.F}, 0.05F, 500.0F);
        // Light nearly collinear with +Y / -Y.
        for (const auto& dir : std::array<std::array<float, 3>, 3>{
                 {{0.F, -1.F, 0.F}, {0.F, 1.F, 0.F}, {1e-4F, -1.F, 0.F}}}) {
            DirectionalLight l{};
            l.direction = dir;
            const auto res = CascadeBuilder::build(cam, l, {}, std::nullopt);
            REQUIRE(res.has_value());
            CHECK(res->cascadeCount == 4u);
            CHECK(res->farFadeStart < res->maxShadowDistance);
            for (std::uint32_t c = 0u; c < 4u; ++c) {
                CHECK(res->cascades[c].zNear >= 0.1F);
                CHECK(res->cascades[c].zFar > res->cascades[c].zNear);
                CHECK(res->cascades[c].worldTexelSize > 0.F);
            }
        }

        // Zero depthBias produces exact zero cascade depthBias.
        CascadeShadowConfig zeroBiasCfg{};
        zeroBiasCfg.depthBias = 0.0F;
        const auto zeroBias = CascadeBuilder::build(cam, defaultDirectionalLight(), zeroBiasCfg);
        REQUIRE(zeroBias.has_value());
        for (std::uint32_t c = 0u; c < 4u; ++c) {
            CHECK(zeroBias->cascades[c].depthBias == 0.0F);
        }

        // Invalid config / camera / light rejections.
        const auto validLight = defaultDirectionalLight();
        CascadeShadowConfig badCount{};
        badCount.cascadeCount = 5u;
        CHECK_FALSE(CascadeBuilder::build(cam, validLight, badCount).has_value());

        CascadeShadowConfig badLambda{};
        badLambda.splitLambda = 1.2F;
        CHECK_FALSE(CascadeBuilder::build(cam, validLight, badLambda).has_value());

        CascadeShadowConfig badBlend{};
        badBlend.cascadeBlendFraction = 0.75F;
        CHECK_FALSE(CascadeBuilder::build(cam, validLight, badBlend).has_value());

        CascadeShadowConfig badDist{};
        badDist.maxShadowDistance = 0.0F;
        CHECK_FALSE(CascadeBuilder::build(cam, validLight, badDist).has_value());

        CameraData badCam = cam;
        badCam.unjitteredProj = glm::mat4(0.0F);
        badCam.proj = glm::mat4(0.0F);
        CHECK_FALSE(CascadeBuilder::build(badCam, validLight).has_value());

        CameraData nanCam = cam;
        nanCam.view[0][0] = std::numeric_limits<float>::quiet_NaN();
        CHECK_FALSE(CascadeBuilder::build(nanCam, validLight).has_value());

        DirectionalLight zeroLight = validLight;
        zeroLight.direction = {0.F, 0.F, 0.F};
        CHECK_FALSE(CascadeBuilder::build(cam, zeroLight).has_value());
    }
}
