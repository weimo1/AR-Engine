#include <type_traits>
#include <cmath>
#include <cstdint>
#include <limits>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "render/frame/DebugViewResolver.h"
#include "render/frame/FrameTelemetry.h"
#include "passes/geometry/CpuCullReference.h"
#include "passes/transparency/TransparentSorting.h"
#include "render/frame/ViewPreparation.h"
#include "render/frame/RenderFrame.h"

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
    ar::rhi::GpuPassTiming passBloom0{};
    passBloom0.debugName = "BloomDown.0";
    passBloom0.durationMs = 0.08;
    ar::rhi::GpuPassTiming passBloomUp{};
    passBloomUp.debugName = "BloomUp.0";
    passBloomUp.durationMs = 0.05;
    ar::rhi::GpuPassTiming passFxaa{};
    passFxaa.debugName = "FxaaPass";
    passFxaa.durationMs = 0.12;
    gpu11.passes.push_back(std::move(passGb));
    gpu11.passes.push_back(std::move(passLit));
    gpu11.passes.push_back(std::move(passBloom0));
    gpu11.passes.push_back(std::move(passBloomUp));
    gpu11.passes.push_back(std::move(passFxaa));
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
    REQUIRE(completed[0].bloomMs.has_value());
    CHECK(std::abs(*completed[0].bloomMs - 0.13) < 1e-6);
    REQUIRE(completed[0].fxaaMs.has_value());
    CHECK(std::abs(*completed[0].fxaaMs - 0.12) < 1e-6);
    CHECK(completed[0].totalGpuMs == 4.5);

    // Raw dynamic GPU timing frame is preserved intact.
    CHECK(telemetry.latestRawGpuTimings().submittedFrame == 11u);
    CHECK(telemetry.latestRawGpuTimings().passes.size() == 5u);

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
    ar::render::DirectionalLightingState light{};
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

TEST_CASE(
    "buildViewDrawLists matches CPU cull and transparent sorting contracts across modes",
    "[render-frame-telemetry-and-view-prep]") {
    using ar::gpu::InstanceGpu;
    using ar::gpu::MaterialGpu;
    using ar::render::buildCameraData;
    using ar::render::buildViewDrawLists;
    using ar::render::cpuCullReference;
    using ar::render::cullAndSortTransparentDraws;
    using ar::render::StaticCamera;
    using ar::render::TransparencyMode;
    using ar::render::ViewCpuStats;
    using ar::render::ViewDrawLists;
    using ar::render::ViewDrawListSources;
    using ar::render::ViewWorkInput;

    StaticCamera cam{};
    cam.position = {0.F, 0.F, 5.F};
    cam.orientation = {0.F, 0.F, 0.F, 1.F};
    cam.verticalFovRadians = 1.0F;
    cam.nearPlane = 0.1F;
    cam.farPlane = 100.F;
    const auto camData = buildCameraData(cam, {640u, 360u});
    REQUIRE(camData.has_value());

    auto makeInst = [](float x, float z, std::uint32_t matIdx, float scaleX = 1.F) {
        InstanceGpu inst{};
        inst.modelMatrix = glm::mat4{1.F};
        inst.modelMatrix[0][0] = scaleX;
        inst.modelMatrix[3] = {x, 0.F, z, 1.F};
        inst.boundsMin = {-0.5F, -0.5F, -0.5F, 0.F};
        inst.boundsMax = {0.5F, 0.5F, 0.5F, 0.F};
        inst.indexCount = 36u;
        inst.materialIndex = matIdx;
        return inst;
    };

    MaterialGpu singleMat{};
    singleMat.flagsAndMeta.x = 0u;
    MaterialGpu doubleMat{};
    doubleMat.flagsAndMeta.x = 1u;
    const std::array<MaterialGpu, 2> materials{singleMat, doubleMat};

    const std::array<InstanceGpu, 3> mainInsts{
        makeInst(0.F, 0.F, 0u), makeInst(1.F, -1.F, 0u), makeInst(500.F, 0.F, 0u)};
    const std::array<std::uint64_t, 3> mainIds{30u, 10u, 20u};
    const std::array<InstanceGpu, 2> shadowInsts{makeInst(0.F, 0.F, 0u), makeInst(0.5F, 0.F, 0u)};
    const std::array<InstanceGpu, 1> maskShadowInsts{makeInst(-0.5F, 0.F, 1u)};
    const std::array<InstanceGpu, 3> transInsts{
        makeInst(0.F, 2.F, 0u, 1.F),   // near, SingleSidedCcw
        makeInst(0.F, -3.F, 0u, -1.F), // far, mirrored -> SingleSidedCw
        makeInst(0.F, 0.F, 1u, 1.F)};  // mid, DoubleSided
    const std::array<std::uint64_t, 3> transIds{101u, 102u, 103u};

    ViewDrawListSources sources{};
    sources.mainInstances = mainInsts;
    sources.mainObjectIds = mainIds;
    sources.shadowCasters = shadowInsts;
    sources.shadowMaskCasters = maskShadowInsts;
    sources.transparentInstances = transInsts;
    sources.transparentObjectIds = transIds;
    sources.materials = materials;

    ViewWorkInput input{};
    input.camera = *camData;
    input.lighting.shadowEnabled = true;
    input.lighting.legacyViewSpace = false;
    input.lighting.lightViewProj = {
        1.F, 0.F, 0.F, 0.F, 0.F, 1.F, 0.F, 0.F, 0.F, 0.F, 0.5F, 0.F, 0.F, 0.F, 0.5F, 1.F};
    input.transparencyMode = TransparencyMode::SortedAlpha;
    input.useGpuCull = false;
    input.shadowsPipelineEnabled = true;
    input.indirectCapacity = 16u;
    input.sortMainDrawsByObjectId = true;

    // 1. CPU Direct + Shadows + SortedAlpha matches reference order, objectId sort, and timings.
    ViewDrawLists draws{};
    ViewCpuStats stats{};
    buildViewDrawLists(sources, input, draws, stats);

    REQUIRE(stats.cpuCullMs.has_value());
    REQUIRE(stats.visibleCount.has_value());
    CHECK(*stats.visibleCount == 2u);
    CHECK(draws.mainCpuDraws.size() == 2u);
    // sortMainDrawsByObjectId orders ID 10 (instance 1) before ID 30 (instance 0).
    CHECK(draws.mainCpuDraws[0].firstInstance == 1u);
    CHECK(draws.mainCpuDraws[1].firstInstance == 0u);
    CHECK(draws.shadowCpuDraws.size() == 2u);
    CHECK(draws.shadowMaskCpuDraws.size() == 1u);

    const auto refSorted = cullAndSortTransparentDraws(
        transInsts, transIds, materials, camData->view, camData->viewProj, true);
    REQUIRE(draws.transparentDraws.size() == refSorted.draws.size());
    REQUIRE(stats.transparentCullMs.has_value());
    REQUIRE(stats.transparentSortMs.has_value());
    CHECK(stats.transparentTotalCount == 3u);
    CHECK(stats.transparentVisibleCount == 3u);
    for (std::size_t i = 0u; i < draws.transparentDraws.size(); ++i) {
        CHECK(draws.transparentDraws[i].objectId == refSorted.draws[i].objectId);
        CHECK(
            draws.transparentDraws[i].command.firstInstance ==
            refSorted.draws[i].command.firstInstance);
        CHECK(draws.transparentDraws[i].pipeline == refSorted.draws[i].pipeline);
    }

    // 2. GPU Cull + WeightedBlendedOIT skips CPU main/shadow culling AND skips transparent sorting.
    input.useGpuCull = true;
    input.transparencyMode = TransparencyMode::WeightedBlendedOIT;
    buildViewDrawLists(sources, input, draws, stats);
    CHECK_FALSE(stats.cpuCullMs.has_value());
    CHECK(draws.mainCpuDraws.empty());
    CHECK(draws.shadowCpuDraws.empty());
    CHECK(draws.shadowMaskCpuDraws.empty());
    REQUIRE(stats.transparentCullMs.has_value());
    CHECK_FALSE(stats.transparentSortMs.has_value());
    REQUIRE(draws.transparentDraws.size() == 3u);
    CHECK(draws.transparentDraws[0].objectId == 101u);
    CHECK(draws.transparentDraws[1].objectId == 102u);
    CHECK(draws.transparentDraws[2].objectId == 103u);

    // 3. Empty scene / zero transparent / disabled shadows produces empty lists cleanly.
    ViewDrawListSources emptySources{};
    input.useGpuCull = false;
    input.shadowsPipelineEnabled = false;
    buildViewDrawLists(emptySources, input, draws, stats);
    CHECK(draws.mainCpuDraws.empty());
    CHECK(draws.shadowCpuDraws.empty());
    CHECK(draws.shadowMaskCpuDraws.empty());
    CHECK(draws.transparentDraws.empty());
    CHECK_FALSE(stats.transparentCullMs.has_value());
    CHECK_FALSE(stats.transparentSortMs.has_value());
    CHECK(stats.transparentTotalCount == 0u);
    CHECK(stats.transparentVisibleCount == 0u);
}

TEST_CASE(
    "FrameTelemetry builds dynamic FrameProfile for unknown passes, repeated occurrences, "
    "missing samples, out-of-order arrival, unpresented frames, and bounded cache eviction",
    "[render-frame-telemetry-and-view-prep]") {
    ar::render::FrameTelemetry telemetry{};

    // 1. Unavailable frame preserves explicit reason without spoofing zero.
    {
        ar::rhi::GpuTimingFrame unavail{};
        unavail.available = false;
        unavail.unavailableReason = "timestamps disabled";
        telemetry.ingestGpuTiming(unavail);
        CHECK_FALSE(telemetry.latestFrameProfile().available);
        CHECK(telemetry.latestFrameProfile().unavailableReason == "timestamps disabled");
        CHECK_FALSE(telemetry.latestFrameProfile().gpuTotalMs.has_value());
    }

    // 2. Unknown pass + duplicate pass names + partial missing timestamp (NaN).
    ar::render::CpuFrameTimingInput cpu{};
    cpu.recordSubmitMs = 1.0;
    cpu.totalCpuMs = 2.0;
    telemetry.recordPresentedFrame(100u, 0u, cpu);
    telemetry.recordPresentedFrame(101u, 1u, cpu);

    // Out-of-order: frame 101 arrives before frame 100.
    ar::rhi::GpuTimingFrame gpu101{};
    gpu101.available = true;
    gpu101.submittedFrame = 101u;
    gpu101.totalGpuMs = 5.25;
    gpu101.passes = {
        {ar::core::NameId{}, "GBuffer", 1.1},
        {ar::core::NameId{}, "BloomDownsample", 0.3},
        {ar::core::NameId{}, "BloomDownsample", 0.2},
        {ar::core::NameId{}, "BloomDownsample", 0.1},
        {ar::core::NameId{}, "FutureGTAO", 0.9},
        {ar::core::NameId{}, "PartialMissing", std::numeric_limits<double>::quiet_NaN()},
    };
    telemetry.ingestGpuTiming(gpu101);

    const auto& p101 = telemetry.latestFrameProfile();
    REQUIRE(p101.available);
    CHECK(p101.submittedFrame == 101u);
    REQUIRE(p101.presentedFrame.has_value());
    CHECK(*p101.presentedFrame == 2u);
    REQUIRE(p101.gpuTotalMs.has_value());
    CHECK(*p101.gpuTotalMs == Catch::Approx(5.25));
    REQUIRE(p101.passes.size() == 6u);
    CHECK(p101.passes[1].label == "BloomDownsample");
    CHECK(p101.passes[1].occurrence == 0u);
    CHECK(p101.passes[2].label == "BloomDownsample");
    CHECK(p101.passes[2].occurrence == 1u);
    CHECK(p101.passes[3].label == "BloomDownsample");
    CHECK(p101.passes[3].occurrence == 2u);
    CHECK(p101.passes[4].label == "FutureGTAO");
    REQUIRE(p101.passes[4].gpuMs.has_value());
    CHECK(*p101.passes[4].gpuMs == Catch::Approx(0.9));
    CHECK(p101.passes[5].label == "PartialMissing");
    CHECK_FALSE(p101.passes[5].gpuMs.has_value()); // NaN never spoofs 0.0

    // Legacy fixed GpuFrameTimings remains compatible from the same profile.
    CHECK(telemetry.latestGpuTimings().frameNumber == 2u);
    CHECK(telemetry.latestGpuTimings().geometryMs == Catch::Approx(1.1));
    CHECK(telemetry.latestGpuTimings().totalGpuMs == Catch::Approx(5.25));

    // Frame 100 arrives next and correlates to presentedFrame #1; duplicate 101 is ignored.
    ar::rhi::GpuTimingFrame gpu100{};
    gpu100.available = true;
    gpu100.submittedFrame = 100u;
    gpu100.totalGpuMs = 3.0;
    telemetry.ingestGpuTiming(gpu100);
    telemetry.ingestGpuTiming(gpu101); // duplicate after interleaved frame 100 must be ignored

    auto profiles = telemetry.takeCompletedFrameProfiles();
    REQUIRE(profiles.size() == 2u);
    CHECK(profiles[0].submittedFrame == 101u);
    CHECK(profiles[0].presentedFrame == 2u);
    CHECK(profiles[1].submittedFrame == 100u);
    CHECK(profiles[1].presentedFrame == 1u);

    // 3. Unpresented frame (no recordPresentedFrame) keeps presentedFrame == std::nullopt.
    ar::rhi::GpuTimingFrame unpresented{};
    unpresented.available = true;
    unpresented.submittedFrame = 500u;
    unpresented.totalGpuMs = 1.75;
    unpresented.passes = {{ar::core::NameId{}, "OffscreenPass", 1.75}};
    telemetry.ingestGpuTiming(unpresented);
    CHECK(telemetry.latestFrameProfile().submittedFrame == 500u);
    CHECK_FALSE(telemetry.latestFrameProfile().presentedFrame.has_value());
    REQUIRE(telemetry.latestFrameProfile().passes.size() == 1u);
    CHECK(telemetry.latestFrameProfile().passes[0].label == "OffscreenPass");

    // 4. Bounded cache eviction (> 64 pending frames) increments droppedFrameCount cleanly.
    const std::uint64_t droppedBefore = telemetry.droppedFrameCount();
    for (std::uint64_t f = 1000u; f < 1070u; ++f) {
        telemetry.recordPresentedFrame(f, 0u, cpu);
    }
    CHECK(telemetry.droppedFrameCount() >= droppedBefore + 6u);

    // Latest frame (1069) still correlates cleanly after earlier frames were evicted.
    ar::rhi::GpuTimingFrame gpu1069{};
    gpu1069.available = true;
    gpu1069.submittedFrame = 1069u;
    gpu1069.totalGpuMs = 2.25;
    telemetry.ingestGpuTiming(gpu1069);
    CHECK(telemetry.latestFrameProfile().submittedFrame == 1069u);
    CHECK(telemetry.latestFrameProfile().presentedFrame.has_value());
    CHECK(telemetry.latestFrameProfile().droppedFrameCount == telemetry.droppedFrameCount());

    // 5. Late GPU frame evicted beyond the 64-frame bounded cache must be rejected without
    // overwriting latestFrameProfile/latestGpuTimings or re-enqueuing stale entries.
    (void)telemetry.takeCompletedFrameProfiles();
    (void)telemetry.takeCompletedGpuTimings();
    const std::uint64_t droppedBeforeLate = telemetry.droppedFrameCount();
    const std::uint64_t latestPresentedBefore = *telemetry.latestFrameProfile().presentedFrame;
    ar::rhi::GpuTimingFrame lateEvicted{};
    lateEvicted.available = true;
    lateEvicted.submittedFrame = 1000u; // evicted when 1000..1069 exceeded 64-frame window
    lateEvicted.totalGpuMs = 9.99;
    telemetry.ingestGpuTiming(lateEvicted);
    CHECK(telemetry.droppedFrameCount() == droppedBeforeLate + 1u);
    CHECK_FALSE(telemetry.lastLateDropReason().empty());
    CHECK(telemetry.latestFrameProfile().submittedFrame == 1069u);
    CHECK(telemetry.latestFrameProfile().presentedFrame == latestPresentedBefore);
    CHECK(telemetry.latestGpuTimings().totalGpuMs == Catch::Approx(2.25));
    CHECK(telemetry.takeCompletedFrameProfiles().empty());
    CHECK(telemetry.takeCompletedGpuTimings().empty());

    // 6. After 65+ further ingestions evict earlier IDs from m_ingestedFrames, re-ingesting an
    // evicted older frame (e.g. 101) is still rejected by the eviction watermark.
    for (std::uint64_t f = 2000u; f < 2070u; ++f) {
        ar::rhi::GpuTimingFrame g{};
        g.available = true;
        g.submittedFrame = f;
        g.totalGpuMs = 1.5;
        telemetry.ingestGpuTiming(g);
    }
    (void)telemetry.takeCompletedFrameProfiles();
    (void)telemetry.takeCompletedGpuTimings();
    const std::uint64_t droppedBeforeReplay = telemetry.droppedFrameCount();
    telemetry.ingestGpuTiming(gpu101); // previously ingested, now evicted from 64-entry deque
    CHECK(telemetry.droppedFrameCount() == droppedBeforeReplay + 1u);
    CHECK(telemetry.latestFrameProfile().submittedFrame == 2069u);
    CHECK(telemetry.takeCompletedFrameProfiles().empty());
    CHECK(telemetry.takeCompletedGpuTimings().empty());

    // 7. When no valid GPU profile exists yet, rejecting an evicted late frame surfaces an
    // explicit unavailableReason rather than spoofing zero or accepting stale data.
    ar::render::FrameTelemetry freshTelemetry{};
    for (std::uint64_t f = 1u; f <= 70u; ++f) {
        freshTelemetry.recordPresentedFrame(f, 0u, cpu);
    }
    ar::rhi::GpuTimingFrame lateFirst{};
    lateFirst.available = true;
    lateFirst.submittedFrame = 1u;
    lateFirst.totalGpuMs = 4.0;
    freshTelemetry.ingestGpuTiming(lateFirst);
    CHECK_FALSE(freshTelemetry.latestFrameProfile().available);
    CHECK_FALSE(freshTelemetry.latestFrameProfile().unavailableReason.empty());
    CHECK_FALSE(freshTelemetry.latestGpuTimings().available);
    CHECK_FALSE(freshTelemetry.latestGpuTimings().unavailableReason.empty());
    CHECK(freshTelemetry.takeCompletedFrameProfiles().empty());

    // 8. Long-running ingestion (10,000 frames) without draining completed queues stays strictly
    // bounded, counts normal ring history overwrites separately from true drops, and never mis-
    // evicts a still-pending older frame when a newer frame arrives out of order.
    {
        ar::render::FrameTelemetry longRun{};
        for (std::uint64_t f = 1u; f <= 10000u; ++f) {
            longRun.recordPresentedFrame(f, 0u, cpu);
            ar::rhi::GpuTimingFrame g{};
            g.available = true;
            g.submittedFrame = f;
            g.totalGpuMs = 1.25;
            g.passes = {{ar::core::NameId{}, "GBuffer", 1.25}};
            longRun.ingestGpuTiming(g);
        }
        CHECK(longRun.pendingCompletedGpuCount() <= 256u);
        CHECK(longRun.pendingCompletedProfileCount() <= 256u);
        CHECK(longRun.droppedFrameCount() == 0u);
        CHECK(longRun.historyOverwrites() == 10000u - 256u);
        CHECK(longRun.latestFrameProfile().submittedFrame == 10000u);
        CHECK(longRun.latestFrameProfile().historyOverwrites == longRun.historyOverwrites());
    }

    // 9. Out-of-order arrival of a larger submittedFrame (e.g. 200) followed by 64 sequential
    // frames (100..163) evicts the smallest submittedFrames (100..) rather than 200, so frame 199
    // (still pending) is NOT falsely rejected by the eviction watermark.
    {
        ar::render::FrameTelemetry ooo{};
        ooo.recordPresentedFrame(199u, 0u, cpu);
        ooo.recordPresentedFrame(200u, 1u, cpu);
        ar::rhi::GpuTimingFrame g200{};
        g200.available = true;
        g200.submittedFrame = 200u;
        g200.totalGpuMs = 2.0;
        ooo.ingestGpuTiming(g200);
        for (std::uint64_t f = 100u; f < 164u; ++f) {
            ar::rhi::GpuTimingFrame g{};
            g.available = true;
            g.submittedFrame = f;
            g.totalGpuMs = 1.0;
            ooo.ingestGpuTiming(g);
        }
        ar::rhi::GpuTimingFrame g199{};
        g199.available = true;
        g199.submittedFrame = 199u;
        g199.totalGpuMs = 1.8;
        ooo.ingestGpuTiming(g199);
        CHECK(ooo.droppedFrameCount() == 0u);
        // Latest remains 200 (monotonic), while 199 still correlated and entered completed queue.
        CHECK(ooo.latestFrameProfile().submittedFrame == 200u);
        const auto done = ooo.takeCompletedFrameProfiles();
        REQUIRE_FALSE(done.empty());
        CHECK(done.back().submittedFrame == 199u);
        CHECK(done.back().presentedFrame == 1u);
    }
}

TEST_CASE(
    "Scene submission accepts only an output and cannot override the prepared camera or mode",
    "[render-frame-telemetry]") {
    using namespace ar::render;
    static_assert(!std::is_copy_constructible_v<RenderFrame>);
    static_assert(std::is_nothrow_move_constructible_v<RenderFrame>);
    static_assert(!std::is_invocable_v<
                  decltype(&RenderFrame::appendSceneView),
                  RenderFrame&,
                  ViewDesc,
                  const PreparedView&,
                  std::optional<OverlayPassInputs>>);
    ViewWorkInput input{};
    input.camera.view[3].x = 3.0F;
    input.transparencyMode = TransparencyMode::WeightedBlendedOIT;
    input.renderExtent = {320u, 200u};
    input.exposureEV = 1.5F;
    const PreparedView prepared(ViewDrawListSources{}, input);
    input.camera.view[3].x = 9.0F;
    input.transparencyMode = TransparencyMode::SortedAlpha;
    RenderOutputTarget target{};
    target.extent = {640u, 400u};
    const auto view = prepared.describe(target);
    CHECK(view.camera.view[3].x == 3.0F);
    CHECK(view.config.transparencyMode == TransparencyMode::WeightedBlendedOIT);
    CHECK(view.config.exposureEV == 1.5F);
    CHECK(view.renderExtent.width == 320u);
    CHECK(view.output.extent.width == 640u);
}

TEST_CASE(
    "FrameTelemetry preserves valid CPU counts when optional GPU readbacks lack indirect counts",
    "[render-frame-telemetry-and-view-prep]") {
    using namespace ar::render;
    FrameTelemetry telemetry{};

    const auto pushFrame = [&](std::uint64_t frame,
                               std::optional<std::uint32_t> cpuVis,
                               std::optional<std::uint32_t> cpuDraw,
                               bool cpuOverflow,
                               std::optional<HarvestedSlotCounts> slotCounts) {
        CpuFrameTimingInput cpu{};
        cpu.recordSubmitMs = 1.0;
        cpu.totalCpuMs = 2.0;
        cpu.visibleCount = cpuVis;
        cpu.drawCount = cpuDraw;
        cpu.overflowed = cpuOverflow;
        telemetry.recordPresentedFrame(frame, 0u, cpu);
        if (slotCounts.has_value()) {
            telemetry.recordHarvestedSlotCountsForFrame(frame, *slotCounts);
        }
        ar::rhi::GpuTimingFrame gpu{};
        gpu.available = true;
        gpu.submittedFrame = frame;
        gpu.totalGpuMs = 2.0;
        telemetry.ingestGpuTiming(gpu);
        auto out = telemetry.takeCompletedGpuTimings();
        REQUIRE(out.size() == 1u);
        return out[0];
    };

    // 1. No data at all -> counts stay nullopt (never spoof 0).
    {
        const auto g = pushFrame(1u, std::nullopt, std::nullopt, false, std::nullopt);
        CHECK_FALSE(g.visibleCount.has_value());
        CHECK_FALSE(g.drawCount.has_value());
        CHECK_FALSE(g.overflowed);
    }

    // 2. Valid CPU zero values -> preserved as 0 (distinguishable from nullopt).
    {
        const auto g = pushFrame(2u, 0u, 0u, false, std::nullopt);
        REQUIRE(g.visibleCount.has_value());
        REQUIRE(g.drawCount.has_value());
        CHECK(*g.visibleCount == 0u);
        CHECK(*g.drawCount == 0u);
    }

    // 3. HZB-only GPU stats readback -> MUST NOT clobber valid CPU counts with 0!
    {
        HarvestedSlotCounts hzbOnly{};
        ar::gpu::HzbCullStatsGpu st{};
        st.totalInstances = 514u;
        st.frustumVisible = 461u;
        st.finalVisible = 40u;
        hzbOnly.hzbStats = st;
        const auto g = pushFrame(3u, 461u, 461u, false, hzbOnly);
        REQUIRE(g.visibleCount.has_value());
        REQUIRE(g.drawCount.has_value());
        CHECK(*g.visibleCount == 461u);
        CHECK(*g.drawCount == 461u);
        REQUIRE(g.frustumVisible.has_value());
        CHECK(*g.frustumVisible == 461u);
        CHECK(*g.finalVisible == 40u);
    }

    // 4. SDSM-only GPU stats readback -> MUST NOT clobber valid CPU counts with 0!
    {
        HarvestedSlotCounts sdsmOnly{};
        ar::gpu::SdsmReadbackStatsGpu st{};
        st.rawAndEffectiveRange = {1.0F, 20.0F, 0.5F, 22.0F};
        st.meta = {1024u, sdsm_status::kExpanded, 4u, 0u};
        sdsmOnly.sdsmStats = st;
        const auto g = pushFrame(4u, 25u, 25u, false, sdsmOnly);
        REQUIRE(g.visibleCount.has_value());
        REQUIRE(g.drawCount.has_value());
        CHECK(*g.visibleCount == 25u);
        CHECK(*g.drawCount == 25u);
        REQUIRE(g.sdsmStats.has_value());
        CHECK(g.sdsmStats->validPixelCount == 1024u);
    }

    // 5. Both CPU counts AND explicit GPU indirect counts (including valid GPU 0) -> GPU overrides.
    {
        HarvestedSlotCounts gpuZero{};
        gpuZero.visibleCount = 0u;
        gpuZero.drawCount = 0u;
        gpuZero.overflowed = false;
        const auto g = pushFrame(5u, 100u, 100u, false, gpuZero);
        REQUIRE(g.visibleCount.has_value());
        REQUIRE(g.drawCount.has_value());
        CHECK(*g.visibleCount == 0u);
        CHECK(*g.drawCount == 0u);
    }
    {
        HarvestedSlotCounts gpuNonZero{};
        gpuNonZero.visibleCount = 77u;
        gpuNonZero.drawCount = 64u;
        gpuNonZero.overflowed = true;
        const auto g = pushFrame(6u, 100u, 100u, false, gpuNonZero);
        CHECK(g.visibleCount == 77u);
        CHECK(g.drawCount == 64u);
        CHECK(g.overflowed);
    }

    // 6. Late arrival for an earlier submittedFrame (frame 7 after frame 8) correlates strictly.
    {
        CpuFrameTimingInput cpu7{};
        cpu7.visibleCount = 70u;
        cpu7.drawCount = 70u;
        telemetry.recordPresentedFrame(7u, 0u, cpu7);
        CpuFrameTimingInput cpu8{};
        cpu8.visibleCount = 80u;
        cpu8.drawCount = 80u;
        telemetry.recordPresentedFrame(8u, 1u, cpu8);

        HarvestedSlotCounts hzb7{};
        ar::gpu::HzbCullStatsGpu s7{};
        s7.frustumVisible = 70u;
        hzb7.hzbStats = s7;
        telemetry.recordHarvestedSlotCountsForFrame(7u, hzb7);

        ar::rhi::GpuTimingFrame g8{};
        g8.available = true;
        g8.submittedFrame = 8u;
        g8.totalGpuMs = 1.5;
        telemetry.ingestGpuTiming(g8);
        ar::rhi::GpuTimingFrame g7{};
        g7.available = true;
        g7.submittedFrame = 7u;
        g7.totalGpuMs = 1.4;
        telemetry.ingestGpuTiming(g7);
        const auto done = telemetry.takeCompletedGpuTimings();
        REQUIRE(done.size() == 2u);
        CHECK(done[0].visibleCount == 80u);
        CHECK_FALSE(done[0].frustumVisible.has_value());
        CHECK(done[1].visibleCount == 70u);
        CHECK(done[1].frustumVisible == 70u);
    }
}

TEST_CASE(
    "DebugViewResolver enforces single authoritative precedence and capability gating",
    "[render-frame-telemetry-and-view-prep]") {
    using namespace ar::render;
    RenderPipelineConfig cfg{};
    DebugViewCapabilities caps{};

    // Default resolves to Lit with Bloom allowed only when Bloom enabled.
    CHECK(resolveDebugView(cfg, caps).output == ResolvedDebugOutput::Lit);
    CHECK(resolveDebugView(cfg, caps).isLit);
    CHECK_FALSE(resolveDebugView(cfg, caps).allowsBloom);
    cfg.postProcess.bloom.enabled = true;
    CHECK(resolveDebugView(cfg, caps).allowsBloom);

    // ShadowDepth falls back to Lit when shadows are disabled at startup or mode == Off.
    cfg.debugView = DebugViewMode::ShadowDepth;
    cfg.shadow.mode = DirectionalShadowMode::Csm;
    caps.shadowsEnabled = false;
    CHECK(resolveDebugView(cfg, caps).output == ResolvedDebugOutput::Lit);
    caps.shadowsEnabled = true;
    CHECK(resolveDebugView(cfg, caps).output == ResolvedDebugOutput::ShadowDepth);

    // Strict precedence when debugView == Final:
    // Motion > TAA > Sharpen > GTAO (encoded & raw/spatial) > HZB > SDSM > Lit.
    cfg.debugView = DebugViewMode::Final;
    cfg.shadow.mode = DirectionalShadowMode::Csm;
    cfg.shadow.splitMode = ShadowSplitMode::AdaptiveRange;
    cfg.shadow.debugView = ShadowDebugView::TexelDensity;
    CHECK(resolveDebugView(cfg, caps).output == ResolvedDebugOutput::SdsmTexelDensity);

    cfg.hzb.debugView = HzbDebugView::FurthestMip;
    CHECK(resolveDebugView(cfg, caps).output == ResolvedDebugOutput::HzbFurthest);
    caps.hzbSupported = false;
    CHECK(resolveDebugView(cfg, caps).output == ResolvedDebugOutput::SdsmTexelDensity);
    caps.hzbSupported = true;

    cfg.postProcess.gtao.enabled = true;
    cfg.postProcess.gtao.strength = 1.0F;
    cfg.postProcess.gtao.debugView = GtaoDebugView::RawAo;
    CHECK(resolveDebugView(cfg, caps).output == ResolvedDebugOutput::GtaoRaw);
    CHECK(resolveDebugView(cfg, caps).usesGtaoGrayscaleDebugVis);

    cfg.postProcess.sharpen.mode = SharpenMode::Cas;
    cfg.postProcess.sharpen.strength = 0.5F;
    cfg.postProcess.sharpen.debugView = SharpenDebugView::SharpenDelta;
    CHECK(resolveDebugView(cfg, caps).output == ResolvedDebugOutput::SharpenDelta);
    caps.sharpenSupported = false;
    CHECK(resolveDebugView(cfg, caps).output == ResolvedDebugOutput::GtaoRaw);
    caps.sharpenSupported = true;

    cfg.postProcess.aaMode = AntiAliasingMode::Taa;
    cfg.postProcess.taa.debugView = TaaDebugView::HistoryWeight;
    CHECK(resolveDebugView(cfg, caps).output == ResolvedDebugOutput::TaaHistoryWeight);

    cfg.postProcess.temporal.debugView = TemporalDebugView::MotionDirection;
    CHECK(resolveDebugView(cfg, caps).output == ResolvedDebugOutput::MotionDirection);
}

} // namespace
