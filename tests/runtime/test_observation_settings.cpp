#include "runtime/ObservationSettings.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>

#include "render/lighting/DirectionalShadow.h"
#include "RuntimeTestHooks.h"
#include "SceneCoordinator.h"
#include "core/JobSystem.h"

namespace {

namespace fs = std::filesystem;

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
              ("obs-preset-" +
               std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))) {
        fs::create_directories(path);
    }

    ~TempDir() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
};

ar::runtime::ObservationSettings sampleSettings() {
    ar::runtime::ObservationSettings settings{};
    settings.version = ar::runtime::kObservationSettingsVersion;
    settings.name = "pillar-shadow-check";
    settings.sceneRef = "showroom/scene.json";
    settings.camera.position = {-1.8F, 1.9F, 2.4F};
    settings.camera.orientation = {-0.0985376F, 0.F, 0.F, 0.9951333F};
    settings.camera.verticalFovRadians = 0.7853982F;
    settings.camera.nearPlane = 0.1F;
    settings.camera.farPlane = 50.F;
    settings.exposureEV = -0.75F;
    settings.directionalLight = ar::render::defaultDirectionalLight();
    settings.directionalLight.intensity = 4.25F;
    settings.directionalLight.castShadows = true;
    settings.viewMode = ar::render::DebugViewMode::ViewNormal;
    return settings;
}

} // namespace

TEST_CASE(
    "ObservationSettings round-trips all 6 view modes and rejects corrupt or mismatched presets",
    "[runtime-observation-settings]") {
    using ar::render::DebugViewMode;
    using ar::runtime::debugViewModeName;
    using ar::runtime::loadObservationSettings;
    using ar::runtime::ObservationSettings;
    using ar::runtime::parseDebugViewMode;
    using ar::runtime::saveObservationSettings;

    const TempDir temp(testOutputRoot());

    SECTION("all 8 debug view modes map bijectively to stable names") {
        constexpr DebugViewMode modes[] = {
            DebugViewMode::Final,
            DebugViewMode::BaseColor,
            DebugViewMode::ViewNormal,
            DebugViewMode::MetallicRoughness,
            DebugViewMode::MainDepth,
            DebugViewMode::ShadowDepth,
            DebugViewMode::Emissive,
            DebugViewMode::AmbientOcclusion,
        };
        for (const auto mode : modes) {
            const auto name = debugViewModeName(mode);
            REQUIRE(name != "unknown");
            const auto parsed = parseDebugViewMode(name);
            REQUIRE(parsed.has_value());
            CHECK(*parsed == mode);
        }
        CHECK_FALSE(parseDebugViewMode("bogus").has_value());
    }

    SECTION("valid preset saves atomically and loads back identically") {
        const fs::path presetPath = temp.path / "showroom_view.json";
        const ObservationSettings expected = sampleSettings();
        REQUIRE(saveObservationSettings(presetPath, expected).has_value());

        const auto loaded = loadObservationSettings(presetPath, "showroom/scene.json");
        INFO((loaded ? "" : loaded.error().message));
        REQUIRE(loaded.has_value());
        CHECK(loaded->version == expected.version);
        CHECK(loaded->name == expected.name);
        CHECK(loaded->sceneRef == expected.sceneRef);
        CHECK(loaded->exposureEV == Catch::Approx(expected.exposureEV));
        CHECK(loaded->viewMode == expected.viewMode);
        CHECK(loaded->directionalLight.castShadows == expected.directionalLight.castShadows);
        CHECK(
            loaded->directionalLight.intensity ==
            Catch::Approx(expected.directionalLight.intensity));
        for (std::size_t i = 0; i < 3u; ++i) {
            CHECK(loaded->camera.position[i] == Catch::Approx(expected.camera.position[i]));
            CHECK(
                loaded->directionalLight.direction[i] ==
                Catch::Approx(expected.directionalLight.direction[i]));
            CHECK(
                loaded->directionalLight.color[i] ==
                Catch::Approx(expected.directionalLight.color[i]));
        }
        for (std::size_t i = 0; i < 4u; ++i) {
            CHECK(loaded->camera.orientation[i] == Catch::Approx(expected.camera.orientation[i]));
        }

        // Mismatched scene_ref is rejected with clear file + reason diagnostic.
        const auto wrongScene = loadObservationSettings(presetPath, "other/scene.json");
        REQUIRE_FALSE(wrongScene.has_value());
        CHECK(wrongScene.error().category == ar::core::ErrorCategory::InvalidArguments);
        CHECK(wrongScene.error().message.find("showroom_view.json") != std::string::npos);
        CHECK(wrongScene.error().message.find("scene_ref") != std::string::npos);
    }

    SECTION("corrupt files, unsupported versions, and invalid fields fail without mutating files") {
        const fs::path validPath = temp.path / "keep_me.json";
        const ObservationSettings valid = sampleSettings();
        REQUIRE(saveObservationSettings(validPath, valid).has_value());

        // Attempting to overwrite with invalid exposure must fail before touching disk.
        ObservationSettings badExposure = valid;
        badExposure.exposureEV = 24.F;
        const auto badSave = saveObservationSettings(validPath, badExposure);
        REQUIRE_FALSE(badSave.has_value());
        const auto stillGood = loadObservationSettings(validPath, "showroom/scene.json");
        REQUIRE(stillGood.has_value());
        CHECK(stillGood->exposureEV == Catch::Approx(valid.exposureEV));

        // Attempting to save into a directory path fails cleanly without leaving temp files.
        const fs::path dirTarget = temp.path / "as_dir";
        fs::create_directories(dirTarget);
        CHECK_FALSE(saveObservationSettings(dirTarget, valid).has_value());

        // Reject invalid scene refs, non-unit quaternion, NaN exposure.
        ObservationSettings badScene = valid;
        badScene.sceneRef = "../escape/scene.json";
        CHECK_FALSE(saveObservationSettings(temp.path / "bad_scene.json", badScene).has_value());

        ObservationSettings badQuat = valid;
        badQuat.camera.orientation = {0.F, 0.F, 0.F, 0.F};
        CHECK_FALSE(saveObservationSettings(temp.path / "bad_quat.json", badQuat).has_value());

        ObservationSettings nanExp = valid;
        nanExp.exposureEV = std::numeric_limits<float>::quiet_NaN();
        CHECK_FALSE(saveObservationSettings(temp.path / "bad_nan.json", nanExp).has_value());

        // Missing file reports path.
        const auto missing = loadObservationSettings(temp.path / "does_not_exist.json");
        REQUIRE_FALSE(missing.has_value());
        CHECK(missing.error().message.find("does_not_exist.json") != std::string::npos);

        // Corrupt JSON file reports path and reason.
        const fs::path corruptPath = temp.path / "corrupt.json";
        {
            std::ofstream out(corruptPath, std::ios::binary);
            out << "{not valid json";
        }
        const auto corrupt = loadObservationSettings(corruptPath);
        REQUIRE_FALSE(corrupt.has_value());
        CHECK(corrupt.error().message.find("corrupt.json") != std::string::npos);

        // Unsupported version file is rejected.
        const fs::path wrongVerPath = temp.path / "v99.json";
        {
            std::ofstream out(wrongVerPath, std::ios::binary);
            out << R"({"version": 99, "scene_ref": "showroom/scene.json"})";
        }
        const auto wrongVer = loadObservationSettings(wrongVerPath);
        REQUIRE_FALSE(wrongVer.has_value());
        CHECK(wrongVer.error().message.find("99") != std::string::npos);
    }
}

TEST_CASE(
    "SceneCoordinator directional lighting publication enforces active scene, generation, "
    "revision, reentrancy, and atomic source-write failure rollback",
    "[runtime-observation-settings]") {
    using ar::core::ErrorCategory;
    using ar::core::ErrorStage;
    using ar::render::DirectionalLight;
    using ar::runtime::detail::LightingIntent;
    using ar::runtime::detail::PreparedLighting;
    using ar::runtime::detail::PreparedObservation;
    using ar::runtime::detail::SceneCoordinator;
    using ar::runtime::detail::ScenePublication;

    const fs::path showroomDir = fs::path(AR_SHOWROOM_DEPLOYED_DIR);
    const fs::path scenePath = showroomDir / "scene.json";
    const fs::path assetRoot = showroomDir / "assets";
    REQUIRE(fs::is_regular_file(scenePath));
    REQUIRE(fs::is_directory(assetRoot));

    auto jobs = ar::core::JobSystem::create({});
    REQUIRE(jobs.has_value());

    SceneCoordinator coordinator;
    coordinator.initialize(assetRoot, true, jobs->get());
    REQUIRE(coordinator.hasSession());
    CHECK_FALSE(coordinator.hasActiveScene());
    CHECK(coordinator.generation() == 0u);
    CHECK(coordinator.contentRevision() == 0u);

    auto makeCandidate = [&](const DirectionalLight& raw,
                             std::uint64_t expectedGen,
                             std::uint64_t expectedRev,
                             bool shadowsEnabled = true) -> PreparedLighting {
        auto eff = ar::render::resolveDirectionalLight(raw, shadowsEnabled);
        REQUIRE(eff.has_value());
        PreparedLighting cand{};
        cand.expectedGeneration = expectedGen;
        cand.expectedContentRevision = expectedRev;
        cand.source.direction = eff->directionWorld;
        cand.source.color = eff->color;
        cand.source.intensity = eff->intensity;
        cand.source.castShadows = eff->castShadows;
        cand.effective = *eff;
        cand.state.directionWorld = eff->directionWorld;
        cand.state.color = eff->color;
        cand.state.intensity = eff->intensity;
        cand.state.shadowEnabled = eff->castShadows;
        return cand;
    };

    // 1. Without an active scene: EditScene is rejected; Preview succeeds without advancing
    // contentRevision, and is superseded once a scene is opened.
    const DirectionalLight previewLight{{-1.F, -2.F, -2.F}, {0.9F, 0.8F, 0.7F}, 5.5F, false};
    {
        const auto cand = makeCandidate(previewLight, 0u, 0u, false);
        const auto editRejected = coordinator.publishLighting(cand, LightingIntent::EditScene);
        REQUIRE_FALSE(editRejected.has_value());
        CHECK(editRejected.error().category == ErrorCategory::InvalidState);
        CHECK_FALSE(coordinator.published().light.has_value());
        CHECK(coordinator.contentRevision() == 0u);

        const auto previewOk = coordinator.publishLighting(cand, LightingIntent::Preview);
        REQUIRE(previewOk.has_value());
        CHECK_FALSE(*previewOk);
        REQUIRE(coordinator.published().light.has_value());
        CHECK(coordinator.published().light->intensity == Catch::Approx(5.5F));
        CHECK(coordinator.contentRevision() == 0u);
    }

    // Helper to open showroom into SceneCoordinator synchronously.
    auto openScene = [&](const fs::path& src) {
        const auto req = coordinator.requestOpen(src, false);
        REQUIRE(req.has_value());
        bool opened = false;
        while (!opened) {
            auto polled = coordinator.pollOpen(
                [&](const ar::render::StaticRenderInput& input,
                    const ar::render::StaticSceneDelta*,
                    bool,
                    bool) -> std::expected<ScenePublication, ar::core::Error> {
                    ScenePublication pub{};
                    pub.camera = input.camera;
                    pub.bounds = ar::render::SceneWorldBounds{};
                    const DirectionalLight initLight =
                        input.directionalLight.value_or(ar::render::defaultDirectionalLight());
                    auto eff = ar::render::resolveDirectionalLight(initLight, true);
                    REQUIRE(eff.has_value());
                    pub.light = *eff;
                    pub.lighting.directionWorld = eff->directionWorld;
                    pub.lighting.color = eff->color;
                    pub.lighting.intensity = eff->intensity;
                    pub.lighting.shadowEnabled = eff->castShadows;
                    pub.instanceCount = static_cast<std::uint32_t>(input.draws.size());
                    return pub;
                });
            REQUIRE(polled.has_value());
            opened = *polled;
        }
    };

    openScene(scenePath);
    REQUIRE(coordinator.hasActiveScene());
    const std::uint64_t gen1 = coordinator.generation();
    REQUIRE(gen1 >= 1u);
    CHECK(coordinator.contentRevision() == 1u);
    const std::uint64_t outlineBefore = coordinator.outlineBuildCount();

    // 2. Persistent EditScene writes normalized direction to StaticScene, advances contentRevision
    // once, leaves outline untouched, and survives save/reopen. Repeating identical light does not
    // advance contentRevision.
    const DirectionalLight nonUnitLight{{-3.F, -4.F, 0.F}, {1.0F, 0.9F, 0.75F}, 8.25F, true};
    {
        const auto cand = makeCandidate(nonUnitLight, gen1, coordinator.contentRevision(), true);
        const auto changed = coordinator.publishLighting(cand, LightingIntent::EditScene);
        REQUIRE(changed.has_value());
        CHECK(*changed);
        CHECK(coordinator.contentRevision() == 2u);
        CHECK(coordinator.outlineBuildCount() == outlineBefore);
        REQUIRE(coordinator.published().light.has_value());
        CHECK(coordinator.published().light->directionWorld[0] == Catch::Approx(-0.6F));
        CHECK(coordinator.published().light->directionWorld[1] == Catch::Approx(-0.8F));

        // Repeat identical normalized value -> unchanged, contentRevision stays 2.
        const auto repeatCand =
            makeCandidate(nonUnitLight, gen1, coordinator.contentRevision(), true);
        const auto unchanged = coordinator.publishLighting(repeatCand, LightingIntent::EditScene);
        REQUIRE(unchanged.has_value());
        CHECK_FALSE(*unchanged);
        CHECK(coordinator.contentRevision() == 2u);
    }

    TempDir temp(testOutputRoot());
    const fs::path savedPath = temp.path / "lighting_saved.json";
    REQUIRE(coordinator.save(savedPath).has_value());

    // Editing geometry after directional light update must receive the updated directionalLight
    // in StaticRenderInput (never reverting to the pre-edit light snapshot).
    if (!coordinator.outline().nodes.empty()) {
        const auto targetId = coordinator.outline().nodes.front().id;
        const auto details = coordinator.findNode(targetId);
        REQUIRE(details.has_value());
        std::optional<ar::render::DirectionalLight> seenInputLight;
        const ar::runtime::detail::SetNodeTransform edit{
            targetId,
            ar::scene::Transform{
                {details->position[0] + 0.1F, details->position[1], details->position[2]},
                details->rotation,
                details->scale}};
        auto edited = coordinator.editGeometry(
            edit,
            [&](const ar::render::StaticRenderInput& input,
                const ar::render::StaticSceneDelta*,
                bool,
                bool) -> std::expected<ScenePublication, ar::core::Error> {
                seenInputLight = input.directionalLight;
                return coordinator.published();
            });
        REQUIRE(edited.has_value());
        REQUIRE(seenInputLight.has_value());
        CHECK(seenInputLight->direction[0] == Catch::Approx(-0.6F));
        CHECK(seenInputLight->direction[1] == Catch::Approx(-0.8F));
        CHECK(seenInputLight->intensity == Catch::Approx(8.25F));
    }
    {
        auto reloaded = ar::scene::StaticScene::load(savedPath);
        REQUIRE(reloaded.has_value());
        REQUIRE(reloaded->directionalLight().has_value());
        CHECK(reloaded->directionalLight()->direction[0] == Catch::Approx(-0.6F));
        CHECK(reloaded->directionalLight()->direction[1] == Catch::Approx(-0.8F));
        CHECK(reloaded->directionalLight()->intensity == Catch::Approx(8.25F));
        CHECK(reloaded->directionalLight()->castShadows);
    }

    // 3. Controlled source-write failure leaves published light, camera, and contentRevision
    // untouched and reports Output stage + sceneGeneration; immediate retry succeeds.
    const DirectionalLight nextLight{{0.F, -1.F, 0.F}, {0.5F, 0.7F, 1.0F}, 3.25F, false};
    {
        const auto prevPublished = coordinator.published();
        const std::uint64_t revBefore = coordinator.contentRevision();

        ar::runtime::detail::failNextDirectionalLightWriteForTesting("injected write failure");
        const auto failCand = makeCandidate(nextLight, gen1, revBefore, true);
        const auto failed = coordinator.publishLighting(failCand, LightingIntent::EditScene);
        REQUIRE_FALSE(failed.has_value());
        CHECK(failed.error().category == ErrorCategory::OutputFailed);
        CHECK(failed.error().stage == ErrorStage::Output);
        CHECK(
            failed.error().message.find("sceneGeneration=" + std::to_string(gen1)) !=
            std::string::npos);
        CHECK(coordinator.contentRevision() == revBefore);
        REQUIRE(coordinator.published().light.has_value());
        CHECK(
            coordinator.published().light->intensity ==
            Catch::Approx(prevPublished.light->intensity));
        CHECK(
            coordinator.published().lighting.shadowEnabled == prevPublished.lighting.shadowEnabled);

        // Observation batch failure also leaves published camera untouched.
        PreparedObservation obsCand{};
        obsCand.camera = *prevPublished.camera;
        obsCand.camera.position[0] += 5.0F;
        obsCand.lighting = failCand;
        ar::runtime::detail::failNextDirectionalLightWriteForTesting("injected obs write failure");
        const auto obsFailed = coordinator.publishObservation(obsCand, LightingIntent::EditScene);
        REQUIRE_FALSE(obsFailed.has_value());
        CHECK(obsFailed.error().stage == ErrorStage::Output);
        CHECK(
            coordinator.published().camera->position[0] ==
            Catch::Approx(prevPublished.camera->position[0]));
        CHECK(coordinator.contentRevision() == revBefore);

        // Immediate retry succeeds atomically for both camera and lighting.
        const auto obsOk = coordinator.publishObservation(obsCand, LightingIntent::EditScene);
        REQUIRE(obsOk.has_value());
        CHECK(*obsOk);
        CHECK(coordinator.contentRevision() == revBefore + 1u);
        CHECK(
            coordinator.published().camera->position[0] ==
            Catch::Approx(prevPublished.camera->position[0] + 5.0F));
        CHECK(coordinator.published().light->intensity == Catch::Approx(3.25F));
        CHECK_FALSE(coordinator.published().light->castShadows);
    }

    // 4. Reentrant lighting publication during PrepareRender is rejected without corrupting state.
    {
        REQUIRE_FALSE(coordinator.outline().nodes.empty());
        const std::uint64_t firstNodeId = coordinator.outline().nodes.front().id;
        const auto nodeDetails = coordinator.findNode(firstNodeId);
        REQUIRE(nodeDetails.has_value());
        const auto lightBefore = *coordinator.published().light;
        const std::uint64_t revBefore = coordinator.contentRevision();

        bool reenterEditRejected = false;
        bool reenterPreviewRejected = false;
        const ar::scene::Transform movedTransform{
            {nodeDetails->position[0] + 0.25F, nodeDetails->position[1], nodeDetails->position[2]},
            nodeDetails->rotation,
            nodeDetails->scale};
        const auto editRes = coordinator.editGeometry(
            ar::runtime::detail::SetNodeTransform{firstNodeId, movedTransform},
            [&](const ar::render::StaticRenderInput&,
                const ar::render::StaticSceneDelta*,
                bool,
                bool) -> std::expected<ScenePublication, ar::core::Error> {
                const auto reCand = makeCandidate(nonUnitLight, gen1, revBefore, true);
                const auto r1 = coordinator.publishLighting(reCand, LightingIntent::EditScene);
                const auto r2 = coordinator.publishLighting(reCand, LightingIntent::Preview);
                reenterEditRejected =
                    !r1.has_value() && r1.error().category == ErrorCategory::InvalidState;
                reenterPreviewRejected =
                    !r2.has_value() && r2.error().category == ErrorCategory::InvalidState;
                return coordinator.published();
            });
        REQUIRE(editRes.has_value());
        CHECK(reenterEditRejected);
        CHECK(reenterPreviewRejected);
        CHECK(coordinator.published().light->intensity == Catch::Approx(lightBefore.intensity));
    }

    // 5. After switching/reopening scene, stale generation edits are rejected cleanly.
    openScene(scenePath);
    const std::uint64_t gen2 = coordinator.generation();
    REQUIRE(gen2 == gen1 + 1u);
    CHECK(coordinator.contentRevision() == 1u);
    {
        const auto staleCand = makeCandidate(nextLight, gen1, 1u, true);
        const auto staleRejected =
            coordinator.publishLighting(staleCand, LightingIntent::EditScene);
        REQUIRE_FALSE(staleRejected.has_value());
        CHECK(staleRejected.error().category == ErrorCategory::InvalidState);
        CHECK(coordinator.contentRevision() == 1u);
    }

    coordinator.closeAssetRequests();
}
