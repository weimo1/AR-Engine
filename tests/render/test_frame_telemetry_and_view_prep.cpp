#include <cmath>
#include <cstdint>
#include <limits>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "render/FrameTelemetry.h"
#include "render/ViewPreparation.h"

namespace {

TEST_CASE(
    "FrameTelemetry correlates slot counts and GPU timings strictly by submittedFrame",
    "[render-frame-telemetry-and-view-prep]") {
    ar::render::FrameTelemetry telemetry{};

    // Frame 10 presented on slot 0, Frame 11 presented on slot 1.
    ar::render::CpuFrameTimingInput cpu10{};
    cpu10.recordSubmitMs = 1.2;
    cpu10.totalCpuMs = 2.5;
    cpu10.scheduledGpuCountsReadback = true;
    cpu10.indirectCapacity = 16u;
    telemetry.recordPresentedFrame(10u, 0u, cpu10);

    ar::render::CpuFrameTimingInput cpu11{};
    cpu11.recordSubmitMs = 1.4;
    cpu11.totalCpuMs = 2.8;
    cpu11.scheduledGpuCountsReadback = true;
    cpu11.indirectCapacity = 16u;
    telemetry.recordPresentedFrame(11u, 1u, cpu11);

    // Slot 0 and slot 1 harvested counts cached under their respective submittedFrame IDs.
    telemetry.recordHarvestedSlotCountsForFrame(
        10u, ar::render::HarvestedSlotCounts{12u, 12u, false});
    telemetry.recordHarvestedSlotCountsForFrame(
        11u, ar::render::HarvestedSlotCounts{20u, 16u, true});

    // GPU timing for frame 11 arrives first (out-of-slot-order test).
    ar::rhi::GpuTimingFrame gpu11{};
    gpu11.available = true;
    gpu11.submittedFrame = 11u;
    gpu11.totalGpuMs = 4.5;
    ar::rhi::GpuPassTiming passGb{};
    passGb.debugName = "GBuffer";
    passGb.durationMs = 1.5;
    ar::rhi::GpuPassTiming passLit{};
    passLit.debugName = "DeferredLighting";
    passLit.durationMs = 2.0;
    gpu11.passes.push_back(std::move(passGb));
    gpu11.passes.push_back(std::move(passLit));
    telemetry.ingestGpuTiming(gpu11);

    // Duplicate frame 11 ingestion must be ignored.
    telemetry.ingestGpuTiming(gpu11);

    auto completed = telemetry.takeCompletedGpuTimings();
    REQUIRE(completed.size() == 1u);
    CHECK(completed[0].frameNumber == 2u);
    CHECK(completed[0].visibleCount == 20u);
    CHECK(completed[0].drawCount == 16u);
    CHECK(completed[0].overflowed);
    CHECK(completed[0].geometryMs == 1.5);
    CHECK(completed[0].lightingMs == 2.0);
    CHECK(completed[0].totalGpuMs == 4.5);

    // Raw dynamic GPU timing frame is preserved intact.
    CHECK(telemetry.latestRawGpuTimings().submittedFrame == 11u);
    CHECK(telemetry.latestRawGpuTimings().passes.size() == 2u);

    // Frame 10 arrives later and gets its own counts (12/12/false), not frame 11's.
    ar::rhi::GpuTimingFrame gpu10{};
    gpu10.available = true;
    gpu10.submittedFrame = 10u;
    gpu10.totalGpuMs = 3.2;
    telemetry.ingestGpuTiming(gpu10);
    completed = telemetry.takeCompletedGpuTimings();
    REQUIRE(completed.size() == 1u);
    CHECK(completed[0].frameNumber == 1u);
    CHECK(completed[0].visibleCount == 12u);
    CHECK(completed[0].drawCount == 12u);
    CHECK_FALSE(completed[0].overflowed);
}

TEST_CASE(
    "ViewPreparation validates camera parameters and packs LightGpu deterministically",
    "[render-frame-telemetry-and-view-prep]") {
    ar::render::StaticCamera cam{};
    cam.position = {0.F, 1.F, 5.F};
    cam.orientation = {0.F, 0.F, 0.F, 1.F};
    cam.verticalFovRadians = 1.0F;
    cam.nearPlane = 0.1F;
    cam.farPlane = 100.F;

    auto built = ar::render::buildCameraData(cam, ar::rhi::Extent2D{1280u, 720u});
    REQUIRE(built.has_value());
    CHECK(built->reverseZ);
    CHECK(built->nearPlane == 0.1F);
    CHECK(built->farPlane == 100.F);

    // Non-finite position rejected.
    ar::render::StaticCamera badCam = cam;
    badCam.position[0] = std::numeric_limits<float>::quiet_NaN();
    CHECK_FALSE(ar::render::buildCameraData(badCam, ar::rhi::Extent2D{1280u, 720u}).has_value());

    // Zero quaternion rejected.
    badCam = cam;
    badCam.orientation = {0.F, 0.F, 0.F, 0.F};
    CHECK_FALSE(ar::render::buildCameraData(badCam, ar::rhi::Extent2D{1280u, 720u}).has_value());

    // Invalid clip planes rejected.
    badCam = cam;
    badCam.nearPlane = 10.F;
    badCam.farPlane = 5.F;
    CHECK_FALSE(ar::render::buildCameraData(badCam, ar::rhi::Extent2D{1280u, 720u}).has_value());

    // Pack LightGpu with degenerate zero world direction falls back cleanly to finite up vector.
    ar::rhi::DirectionalLightingState light{};
    light.legacyViewSpace = false;
    light.directionWorld = {0.F, 0.F, 0.F};
    light.intensity = 2.0F;
    const auto packed = ar::render::packLightGpu(light, *built, 1.5F, 5u);
    CHECK(packed.bytes.size() == 128u);
    auto resized = ar::render::buildCameraData(cam, ar::rhi::Extent2D{720u, 1280u});
    REQUIRE(resized);
    CHECK(built->proj[0][0] != resized->proj[0][0]);
    for (bool legacy : {false, true}) {
        light.legacyViewSpace = legacy;
        CHECK(
            ar::render::packLightGpu(light, *built, 1.5F, 5u).bytes ==
            ar::render::packLightGpu(light, *resized, 1.5F, 5u).bytes);
    }
    cam.orientation = {0.F, .70710678F, 0.F, .70710678F};
    auto rotated = ar::render::buildCameraData(cam, ar::rhi::Extent2D{720u, 1280u});
    REQUIRE(rotated);
    CHECK(
        ar::render::packLightGpu(light, *built, 1.5F, 5u).bytes !=
        ar::render::packLightGpu(light, *rotated, 1.5F, 5u).bytes);
}

TEST_CASE(
    "ViewPreparation packs LocalLightGpu and enforces KHR_lights_punctual and 64-light bounds",
    "[render-frame-telemetry-and-view-prep]") {
    using namespace ar::render;
    LocalLight pt{};
    pt.objectId = 1u;
    pt.kind = LocalLightKind::Point;
    pt.worldPosition = {1.F, 2.F, 3.F};
    pt.color = {1.F, 0.5F, 0.25F};
    pt.intensity = 40.F;
    pt.range = 10.F;
    pt.enabled = true;

    LocalLight sp{};
    sp.objectId = 2u;
    sp.kind = LocalLightKind::Spot;
    sp.worldPosition = {0.F, 3.F, 0.F};
    sp.worldDirection = {0.F, -3.F, -4.F}; // Unnormalized input must normalize cleanly.
    sp.color = {0.2F, 0.8F, 1.F};
    sp.intensity = 75.F;
    sp.range = 15.F;
    sp.innerConeRadians = 0.25F;
    sp.outerConeRadians = 0.60F;
    sp.enabled = true;

    const std::array<LocalLight, 2> validLights{pt, sp};
    auto packed = packLocalLights(validLights);
    REQUIRE(packed.has_value());
    REQUIRE(packed->size() == 2u);
    CHECK((*packed)[0].kind == ar::gpu::kLocalLightKindPoint);
    CHECK((*packed)[0].enabled == 1u);
    CHECK((*packed)[0].positionAndRange.w == Catch::Approx(10.F));
    CHECK((*packed)[0].colorAndIntensity.w == Catch::Approx(40.F));

    CHECK((*packed)[1].kind == ar::gpu::kLocalLightKindSpot);
    CHECK((*packed)[1].directionAndCosOuter.y == Catch::Approx(-0.6F));
    CHECK((*packed)[1].directionAndCosOuter.z == Catch::Approx(-0.8F));
    CHECK((*packed)[1].directionAndCosOuter.w == Catch::Approx(std::cos(0.60F)));
    CHECK((*packed)[1].cosInner == Catch::Approx(std::cos(0.25F)));

    // Empty span succeeds cleanly.
    auto emptyPacked = packLocalLights({});
    REQUIRE(emptyPacked.has_value());
    CHECK(emptyPacked->empty());

    // Reject duplicate IDs, zero ID, non-positive range, strict inner >= outer, zero spot dir,
    // NaN/Inf, and > 64 lights.
    {
        auto bad = pt;
        bad.objectId = 0u;
        CHECK_FALSE(packLocalLights(std::span{&bad, 1u}).has_value());
    }
    {
        const std::array<LocalLight, 2> dup{pt, pt};
        CHECK_FALSE(packLocalLights(dup).has_value());
    }
    {
        auto bad = pt;
        bad.range = 0.F;
        CHECK_FALSE(packLocalLights(std::span{&bad, 1u}).has_value());
        bad.range = std::numeric_limits<float>::infinity();
        CHECK_FALSE(packLocalLights(std::span{&bad, 1u}).has_value());
    }
    {
        auto bad = sp;
        bad.innerConeRadians = bad.outerConeRadians;
        CHECK_FALSE(packLocalLights(std::span{&bad, 1u}).has_value());
        bad.innerConeRadians = 0.7F;
        bad.outerConeRadians = 0.5F;
        CHECK_FALSE(packLocalLights(std::span{&bad, 1u}).has_value());
        bad.innerConeRadians = 0.2F;
        bad.outerConeRadians = 1.7F;
        CHECK_FALSE(packLocalLights(std::span{&bad, 1u}).has_value());
    }
    {
        auto bad = sp;
        bad.worldDirection = {0.F, 0.F, 0.F};
        CHECK_FALSE(packLocalLights(std::span{&bad, 1u}).has_value());
    }
    {
        std::vector<LocalLight> tooMany(kMaxLocalLights + 1u, pt);
        for (std::size_t i = 0u; i < tooMany.size(); ++i) {
            tooMany[i].objectId = i + 1u;
        }
        CHECK_FALSE(packLocalLights(tooMany).has_value());
    }
}

} // namespace
