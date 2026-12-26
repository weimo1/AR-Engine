#include <array>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <tuple>
#include <type_traits>
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include "FrameGpu.h"
#include "passes/atmosphere/SkyboxPass.h"
#include "passes/common/MipChainPass.h"
#include "passes/common/PassInputContracts.h"
#include "passes/common/RasterViewport.h"
#include "passes/common/RenderContext.h"
#include "passes/geometry/CpuCullReference.h"
#include "passes/geometry/GBufferPass.h"
#include "passes/geometry/GeometryDrawPlan.h"
#include "passes/geometry/GpuCullPass.h"
#include "passes/lighting/DeferredLightingPass.h"
#include "passes/lighting/GtaoPass.h"
#include "passes/lighting/ShadowPass.h"
#include "passes/transparency/OitPasses.h"
#include "passes/transparency/TransparentForwardPass.h"
#include "passes/transparency/TransparentSorting.h"
#include "render/frame/ViewPreparation.h"
#include "render/scene/StaticSceneDraw.h"

TEST_CASE(
    "Scene culling uses Vulkan clip volume and preserves source instance indices",
    "[render-scene-cull-reference]") {
    ar::gpu::InstanceGpu inside{};
    inside.modelMatrix = glm::mat4{1.0F};
    inside.boundsMin = {-0.25F, -0.25F, 0.25F, 0.0F};
    inside.boundsMax = {0.25F, 0.25F, 0.75F, 0.0F};
    inside.indexCount = 3u;
    auto outside = inside;
    outside.modelMatrix[3].x = 3.0F;
    const std::array instances{inside, outside};
    const auto visible = ar::render::cpuCullReference(instances, glm::mat4{1.0F}, 2u);
    REQUIRE(visible.visibleCount == 1u);
    REQUIRE(visible.commands.size() == 1u);
    CHECK(visible.commands[0].firstInstance == 0u);
    const auto truncated = ar::render::cpuCullReference(instances, glm::mat4{1.0F}, 0u);
    CHECK(truncated.visibleCount == 1u);
    CHECK(truncated.commands.empty());
}

TEST_CASE(
    "GBuffer pass rejects use before preparation and stale geometry inputs",
    "[render-gbuffer-input-validation]") {
    ar::core::FrameLinearArena arena(64u * 1024u, ar::core::MemoryTag::RenderWorld);
    ar::render::RenderGraph graph;
    graph.reset(arena);
    const auto buffer = graph.createBuffer("Metadata", ar::render::RgBufferDesc{128u});
    REQUIRE(graph.bufferSize(buffer).has_value());
    CHECK(*graph.bufferSize(buffer) == 128u);
    arena.reset();
    graph.reset(arena);
    CHECK_FALSE(graph.bufferSize(buffer).has_value());
    ar::render::GBufferPass pass;
    const auto result = pass.addToGraph(graph, ar::render::SceneGeometryInputs{}, {16u, 16u});
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().category == ar::core::ErrorCategory::InvalidState);
}

static_assert(!std::is_copy_constructible_v<ar::render::GBufferPass>);

TEST_CASE(
    "buildGeometryDrawPlan selects Direct, BatchedIndirect, and IndirectCount with strict bounds",
    "[render-gbuffer-input-validation]") {
    ar::core::FrameLinearArena arena(64u * 1024u, ar::core::MemoryTag::RenderWorld);
    ar::render::RenderGraph graph;
    graph.reset(arena);

    auto makeValidInputs = [&]() {
        ar::render::SceneGeometryInputs in{};
        in.vertices = graph.createBuffer("V", {sizeof(ar::render::PackedStaticVertex) * 4u});
        in.indices = graph.createBuffer("I", {sizeof(std::uint32_t) * 6u});
        in.instances = graph.createBuffer("Inst", {sizeof(ar::gpu::InstanceGpu) * 4u});
        in.materials = graph.createBuffer("Mat", {sizeof(ar::gpu::MaterialGpu) * 2u});
        in.frame = graph.createBuffer("Frame", {sizeof(ar::gpu::FrameGpu)});
        in.vertexCount = 4u;
        in.indexCount = 6u;
        in.instanceCount = 4u;
        in.materialCount = 2u;
        return in;
    };

    const ar::render::IndirectDrawCaps caps{true, 4u};

    // 1. Direct path: freezes commands into arena; mutating source span afterwards does not affect
    //    frozen FrameArray; out-of-range index/instance draws are rejected.
    {
        auto in = makeValidInputs();
        std::array<ar::render::SceneDrawCommand, 2> mutableDraws{
            ar::render::SceneDrawCommand{3u, 1u, 0u, 0, 0u},
            ar::render::SceneDrawCommand{3u, 1u, 3u, 0, 1u},
        };
        in.directDraws = mutableDraws;
        auto plan = ar::render::buildGeometryDrawPlan(
            graph,
            "TestDirect",
            in,
            caps,
            ar::render::GeometryDrawOptions{.requireMaterials = false});
        REQUIRE(plan.has_value());
        CHECK(plan->mode == ar::render::GeometryDrawMode::Direct);
        // Mutate caller span after freezing; frozen copy remains bound to graph arena.
        mutableDraws[0].indexCount = 999u;
        CHECK(plan->frozenDirectDraws.size() == 2u);
        CHECK(plan->frozenDirectDraws.owner() == graph.identity());
        CHECK(graph.frameCopiedBytes() >= 2u * sizeof(ar::render::SceneDrawCommand));

        // Out-of-bounds direct draw rejected (subtraction overflow safe).
        const std::array<ar::render::SceneDrawCommand, 1> badDraw{
            ar::render::SceneDrawCommand{4u, 1u, 3u, 0, 0u}};
        in.directDraws = badDraw;
        const auto badRes = ar::render::buildGeometryDrawPlan(
            graph,
            "TestDirect",
            in,
            caps,
            ar::render::GeometryDrawOptions{.requireMaterials = false});
        REQUIRE_FALSE(badRes);
        CHECK(badRes.error().category == ar::core::ErrorCategory::InvalidArguments);
    }

    // 2. BatchedIndirect: known drawCount > maxDrawIndirectCount OR omitted counts handle.
    {
        auto in = makeValidInputs();
        in.capacity = 7u;
        in.indirectDrawCount = 7u; // Exceeds caps.maxDrawIndirectCount (4) -> 4 + 3 tail batch.
        const auto cmds = graph.createBuffer("Cmds7", {sizeof(ar::render::SceneDrawCommand) * 7u});
        const auto cnts = graph.createBuffer("Cnts", {8u});
        in.indirect = ar::render::GpuCullOutputs{cmds, cnts};

        auto plan = ar::render::buildGeometryDrawPlan(
            graph,
            "TestBatched",
            in,
            caps,
            ar::render::GeometryDrawOptions{.requireMaterials = false});
        REQUIRE(plan.has_value());
        CHECK(plan->mode == ar::render::GeometryDrawMode::BatchedIndirect);
        CHECK(plan->drawCount == 7u);
        CHECK(plan->maxBatchSize == 4u);

        // Known count within limit but omitted counts handle -> BatchedIndirect.
        in.indirectDrawCount = 3u;
        in.indirect = ar::render::GpuCullOutputs{cmds, ar::render::RgBuffer{}};
        auto planNoCounts = ar::render::buildGeometryDrawPlan(
            graph,
            "TestBatchedNoCounts",
            in,
            caps,
            ar::render::GeometryDrawOptions{.requireMaterials = false});
        REQUIRE(planNoCounts.has_value());
        CHECK(planNoCounts->mode == ar::render::GeometryDrawMode::BatchedIndirect);
        CHECK(planNoCounts->drawCount == 3u);

        // drawCount > capacity rejected.
        in.indirectDrawCount = 8u;
        const auto overCap = ar::render::buildGeometryDrawPlan(
            graph,
            "TestOverCap",
            in,
            caps,
            ar::render::GeometryDrawOptions{.requireMaterials = false});
        REQUIRE_FALSE(overCap);
        CHECK(overCap.error().category == ar::core::ErrorCategory::InvalidArguments);

        // Unsupported indirect caps rejected with InvalidState/Capability.
        in.indirectDrawCount = 3u;
        const auto noCaps = ar::render::buildGeometryDrawPlan(
            graph,
            "TestNoCaps",
            in,
            ar::render::IndirectDrawCaps{false, 0u},
            ar::render::GeometryDrawOptions{.requireMaterials = false});
        REQUIRE_FALSE(noCaps);
        CHECK(noCaps.error().category == ar::core::ErrorCategory::InvalidState);
        CHECK(noCaps.error().stage == ar::core::ErrorStage::Capability);
    }

    // 3. IndirectCount: known count <= maxDrawIndirectCount with valid counts, or unknown count.
    //    Stale/foreign counts handle must be rejected, NEVER silently degraded to BatchedIndirect.
    {
        auto in = makeValidInputs();
        in.capacity = 4u;
        in.indirectDrawCount = 3u;
        const auto cmds = graph.createBuffer("Cmds4", {sizeof(ar::render::SceneDrawCommand) * 4u});
        const auto cnts = graph.createBuffer("Cnts4", {8u});
        in.indirect = ar::render::GpuCullOutputs{cmds, cnts};

        auto plan = ar::render::buildGeometryDrawPlan(
            graph,
            "TestIndirectCount",
            in,
            caps,
            ar::render::GeometryDrawOptions{.requireMaterials = false});
        REQUIRE(plan.has_value());
        CHECK(plan->mode == ar::render::GeometryDrawMode::IndirectCount);
        CHECK(plan->capacity == 4u);

        // Stale/foreign counts handle (valid()==true, wrong graph) MUST fail, not degrade.
        ar::core::FrameLinearArena otherArena(64u * 1024u, ar::core::MemoryTag::RenderWorld);
        ar::render::RenderGraph otherGraph;
        otherGraph.reset(otherArena);
        const auto foreignCounts = otherGraph.createBuffer("ForeignCounts", {8u});
        REQUIRE(foreignCounts.valid());
        in.indirect = ar::render::GpuCullOutputs{cmds, foreignCounts};
        const auto foreignErr = ar::render::buildGeometryDrawPlan(
            graph,
            "TestForeignCounts",
            in,
            caps,
            ar::render::GeometryDrawOptions{.requireMaterials = false});
        REQUIRE_FALSE(foreignErr);
        CHECK(foreignErr.error().category == ar::core::ErrorCategory::InvalidArguments);
        CHECK(
            foreignErr.error().message.find("TestForeignCounts.indirect.counts") !=
            std::string::npos);

        // Short counts buffer (< 8 bytes) rejected.
        const auto shortCounts = graph.createBuffer("ShortCounts", {4u});
        in.indirect = ar::render::GpuCullOutputs{cmds, shortCounts};
        const auto shortCountsErr = ar::render::buildGeometryDrawPlan(
            graph,
            "TestShortCounts",
            in,
            caps,
            ar::render::GeometryDrawOptions{.requireMaterials = false});
        REQUIRE_FALSE(shortCountsErr);
        CHECK(shortCountsErr.error().category == ar::core::ErrorCategory::InvalidArguments);

        // Capacity exceeding maxDrawIndirectCount in IndirectCount mode rejected.
        in.indirectDrawCount.reset();
        in.capacity = 5u;
        in.indirect = ar::render::GpuCullOutputs{
            graph.createBuffer("Cmds5", {sizeof(ar::render::SceneDrawCommand) * 5u}), cnts};
        const auto capErr = ar::render::buildGeometryDrawPlan(
            graph,
            "TestOverMax",
            in,
            caps,
            ar::render::GeometryDrawOptions{.requireMaterials = false});
        REQUIRE_FALSE(capErr);
        CHECK(capErr.error().category == ar::core::ErrorCategory::InvalidArguments);
        CHECK(capErr.error().stage == ar::core::ErrorStage::Capability);
    }
}

TEST_CASE("Shadow depth rejects use before preparation", "[render-shadow-input-validation]") {
    ar::core::FrameLinearArena arena;
    ar::render::RenderGraph graph;
    graph.reset(arena);
    ar::render::ShadowPass shadow;
    const auto result = shadow.addToGraph(graph, {}, {});
    REQUIRE_FALSE(result);
    CHECK(result.error().category == ar::core::ErrorCategory::InvalidState);
}

TEST_CASE("Deferred lighting requires prepared state", "[render-deferred-input-validation]") {
    ar::core::FrameLinearArena arena;
    ar::render::RenderGraph graph;
    graph.reset(arena);
    ar::render::RgTextureDesc desc{};
    desc.width = 16;
    desc.height = 8;
    const auto texture = graph.createTexture("Metadata", desc);
    REQUIRE(graph.textureDesc(texture));
    CHECK(graph.textureDesc(texture)->height == 8);
    arena.reset();
    graph.reset(arena);
    CHECK_FALSE(graph.textureDesc(texture));
    const auto live = graph.createTexture("Live", desc);
    auto moved = std::move(graph);
    REQUIRE(moved.textureDesc(live));
    CHECK_FALSE(graph.textureDesc(live));
    ar::render::DeferredLightingPass pass;
    const auto result = pass.addToGraph(moved, {}, {16, 16});
    REQUIRE_FALSE(result);
    CHECK(result.error().category == ar::core::ErrorCategory::InvalidState);
}

static_assert(!std::is_copy_constructible_v<ar::render::DeferredLightingPass>);

TEST_CASE("Skybox rejects use before preparation", "[render-skybox-input-validation]") {
    ar::core::FrameLinearArena arena;
    ar::render::RenderGraph graph;
    graph.reset(arena);
    ar::render::SkyboxPass pass;
    const auto result = pass.addToGraph(graph, {});
    REQUIRE_FALSE(result);
    CHECK(result.error().category == ar::core::ErrorCategory::InvalidState);
}
static_assert(!std::is_copy_constructible_v<ar::render::SkyboxPass>);

TEST_CASE(
    "PassInputContracts validates textures, multi-mip cubes, buffer overflow, and field names",
    "[render-skybox-input-validation]") {
    ar::core::FrameLinearArena arena;
    ar::render::RenderGraph graph;
    graph.reset(arena);

    ar::render::RgTextureDesc hdrDesc{};
    hdrDesc.format = ar::rhi::Format::Rgba16Float;
    hdrDesc.width = 32u;
    hdrDesc.height = 16u;
    const auto hdr = graph.createTexture("HDR", hdrDesc);

    ar::render::RgTextureDesc depthDesc = hdrDesc;
    depthDesc.format = ar::rhi::Format::D32Sfloat;
    const auto depth = graph.createTexture("Depth", depthDesc);

    ar::render::RgTextureDesc wrongExtentDesc = depthDesc;
    wrongExtentDesc.width = 16u;
    const auto wrongExtentDepth = graph.createTexture("DepthSmall", wrongExtentDesc);

    ar::render::RgTextureDesc multiMipHdrDesc = hdrDesc;
    multiMipHdrDesc.mipLevels = 3u;
    const auto multiMipHdr = graph.createTexture("MultiMipHDR", multiMipHdrDesc);

    ar::render::RgTextureDesc cubeDesc{};
    cubeDesc.type = ar::rhi::ImageType::ImageCube;
    cubeDesc.format = ar::rhi::Format::Rgba16Float;
    cubeDesc.width = 16u;
    cubeDesc.height = 16u;
    cubeDesc.mipLevels = 4u;
    cubeDesc.arrayLayers = 6u;
    const auto multiMipCube = graph.createTexture("EnvCube", cubeDesc);

    ar::render::RgTextureDesc depthCubeDesc = cubeDesc;
    depthCubeDesc.format = ar::rhi::Format::D32Sfloat;
    const auto depthCube = graph.createTexture("DepthCube", depthCubeDesc);

    ar::render::RgTextureDesc badLayersCubeDesc = cubeDesc;
    badLayersCubeDesc.arrayLayers = 2u;
    const auto badLayersCube = graph.createTexture("BadLayersCube", badLayersCubeDesc);

    const auto shortBuf = graph.createBuffer("Short", ar::render::RgBufferDesc{16u});
    const auto okBuf = graph.createBuffer("Ok", ar::render::RgBufferDesc{256u});

    // Valid contracts pass without error.
    REQUIRE(
        ar::render::requireImage2D(graph, "SkyboxPass", "hdr", hdr, ar::rhi::Format::Rgba16Float));
    REQUIRE(
        ar::render::requireImage2D(
            graph,
            "SkyboxPass",
            "depth",
            depth,
            ar::rhi::Format::D32Sfloat,
            ar::rhi::Extent2D{32u, 16u}));
    REQUIRE(ar::render::requireColorCube(graph, "SkyboxPass", "environment", multiMipCube));
    REQUIRE(
        ar::render::requireImage2D(
            graph,
            "TestPass",
            "multiMip",
            multiMipHdr,
            ar::rhi::Format::Rgba16Float,
            std::nullopt,
            false));
    REQUIRE(
        ar::render::requireBufferElements<std::uint64_t>(
            graph, "TestPass", "zeroElemsValidHandle", okBuf, 0u));

    // Invalid handles, wrong format, mismatched extent, multi-mip 2D rejected by default.
    const auto invalidHandleErr = ar::render::requireImage2D(
        graph, "SkyboxPass", "hdr", ar::render::RgTexture{}, ar::rhi::Format::Rgba16Float);
    REQUIRE_FALSE(invalidHandleErr);
    CHECK(invalidHandleErr.error().category == ar::core::ErrorCategory::InvalidArguments);
    CHECK(invalidHandleErr.error().stage == ar::core::ErrorStage::Validation);
    CHECK(invalidHandleErr.error().message.find("SkyboxPass.hdr") != std::string::npos);

    const auto wrongFormatErr =
        ar::render::requireImage2D(graph, "SkyboxPass", "hdr", depth, ar::rhi::Format::Rgba16Float);
    REQUIRE_FALSE(wrongFormatErr);
    CHECK(wrongFormatErr.error().category == ar::core::ErrorCategory::InvalidArguments);
    CHECK(wrongFormatErr.error().message.find("SkyboxPass.hdr") != std::string::npos);
    CHECK(wrongFormatErr.error().message.find("Rgba16Float") != std::string::npos);

    const auto wrongExtentErr = ar::render::requireImage2D(
        graph,
        "SkyboxPass",
        "depth",
        wrongExtentDepth,
        ar::rhi::Format::D32Sfloat,
        ar::rhi::Extent2D{32u, 16u});
    REQUIRE_FALSE(wrongExtentErr);
    CHECK(wrongExtentErr.error().message.find("SkyboxPass.depth") != std::string::npos);
    CHECK(wrongExtentErr.error().message.find("32x16") != std::string::npos);

    const auto multiMip2DErr = ar::render::requireImage2D(
        graph, "SkyboxPass", "hdr", multiMipHdr, ar::rhi::Format::Rgba16Float);
    REQUIRE_FALSE(multiMip2DErr);
    CHECK(multiMip2DErr.error().message.find("SkyboxPass.hdr") != std::string::npos);

    // Cube rejections: 2D instead of cube, depth format, non-6 layers.
    const auto cubeTypeErr = ar::render::requireColorCube(graph, "SkyboxPass", "environment", hdr);
    REQUIRE_FALSE(cubeTypeErr);
    CHECK(cubeTypeErr.error().message.find("SkyboxPass.environment") != std::string::npos);

    const auto cubeDepthErr =
        ar::render::requireColorCube(graph, "SkyboxPass", "environment", depthCube);
    REQUIRE_FALSE(cubeDepthErr);
    CHECK(cubeDepthErr.error().message.find("SkyboxPass.environment") != std::string::npos);

    const auto cubeLayersErr =
        ar::render::requireColorCube(graph, "SkyboxPass", "environment", badLayersCube);
    REQUIRE_FALSE(cubeLayersErr);
    CHECK(cubeLayersErr.error().message.find("SkyboxPass.environment") != std::string::npos);

    // Buffer contracts: short buffer, overflow, and zero-count with invalid handle must all fail.
    const auto shortBufErr =
        ar::render::requireBufferBytes(graph, "SkyboxPass", "frame", shortBuf, 128u);
    REQUIRE_FALSE(shortBufErr);
    CHECK(shortBufErr.error().message.find("SkyboxPass.frame") != std::string::npos);

    const auto overflowErr = ar::render::requireBufferElements<std::uint64_t>(
        graph,
        "DeferredLightingPass",
        "localLights",
        okBuf,
        (std::numeric_limits<std::uint64_t>::max)() / 2u);
    REQUIRE_FALSE(overflowErr);
    CHECK(overflowErr.error().category == ar::core::ErrorCategory::InvalidArguments);
    CHECK(
        overflowErr.error().message.find("DeferredLightingPass.localLights") != std::string::npos);

    const auto zeroInvalidErr = ar::render::requireBufferElements<std::uint64_t>(
        graph, "TestPass", "buf", ar::render::RgBuffer{}, 0u);
    REQUIRE_FALSE(zeroInvalidErr);
    CHECK(zeroInvalidErr.error().message.find("TestPass.buf") != std::string::npos);

    // Non-finite and negative scalar parameters.
    const auto nanErr = ar::render::requireNonNegativeFinite(
        "SkyboxPass", "intensity", std::numeric_limits<float>::quiet_NaN());
    REQUIRE_FALSE(nanErr);
    CHECK(nanErr.error().message.find("SkyboxPass.intensity") != std::string::npos);

    const auto negErr = ar::render::requireNonNegativeFinite("SkyboxPass", "intensity", -0.1F);
    REQUIRE_FALSE(negErr);
    CHECK(negErr.error().message.find("SkyboxPass.intensity") != std::string::npos);

    const auto infErr = ar::render::requireFinite(
        "SkyboxPass", "rotationRadians", std::numeric_limits<float>::infinity());
    REQUIRE_FALSE(infErr);
    CHECK(infErr.error().message.find("SkyboxPass.rotationRadians") != std::string::npos);

    // Stale handle from prior graph generation is rejected.
    arena.reset();
    graph.reset(arena);
    const auto staleErr =
        ar::render::requireImage2D(graph, "SkyboxPass", "hdr", hdr, ar::rhi::Format::Rgba16Float);
    REQUIRE_FALSE(staleErr);
    CHECK(staleErr.error().message.find("SkyboxPass.hdr") != std::string::npos);
}

TEST_CASE("Mip postprocess requires preparation", "[render-mip-chain-input-validation]") {
    ar::core::FrameLinearArena arena;
    ar::render::RenderGraph graph;
    graph.reset(arena);
    ar::render::MipChainPass pass;
    auto result = pass.addToGraph(graph, {});
    REQUIRE_FALSE(result);
    CHECK(result.error().category == ar::core::ErrorCategory::InvalidState);
}

TEST_CASE(
    "RasterViewport preserves renderArea offsets for both flipped-Y and positive-Y conventions",
    "[render-gbuffer-input-validation]") {
    const ar::rhi::Rect2D area{{16, 24}, {640u, 360u}};

    const auto flipped = ar::render::makeFlippedYViewport(area);
    CHECK(flipped.x == 16.F);
    CHECK(flipped.y == 384.F);
    CHECK(flipped.width == 640.F);
    CHECK(flipped.height == -360.F);
    CHECK(flipped.minDepth == 0.F);
    CHECK(flipped.maxDepth == 1.F);

    const auto positive = ar::render::makePositiveYViewport(area);
    CHECK(positive.x == 16.F);
    CHECK(positive.y == 24.F);
    CHECK(positive.width == 640.F);
    CHECK(positive.height == 360.F);
    CHECK(positive.minDepth == 0.F);
    CHECK(positive.maxDepth == 1.F);
}

TEST_CASE(
    "TransparentForwardPass rejects unprepared use and cullAndSortTransparentDraws keeps unified "
    "far-to-near order across interleaved PSO variants",
    "[render-deferred-input-validation]") {
    ar::core::FrameLinearArena arena;
    ar::render::RenderGraph graph;
    graph.reset(arena);
    ar::render::TransparentForwardPass pass;
    const auto err = pass.addToGraph(graph, {});
    REQUIRE_FALSE(err);
    CHECK(err.error().category == ar::core::ErrorCategory::InvalidState);

    // Materials: 0 = single-sided, 1 = double-sided.
    ar::gpu::MaterialGpu singleMat{};
    singleMat.flagsAndMeta.x = 0u;
    ar::gpu::MaterialGpu doubleMat{};
    doubleMat.flagsAndMeta.x = ar::render::kMaterialFlagDoubleSided;
    const std::array materials{singleMat, doubleMat};

    auto makeInst = [](float z, float sx, std::uint32_t matIdx) {
        ar::gpu::InstanceGpu inst{};
        inst.modelMatrix = glm::mat4{1.F};
        inst.modelMatrix[0][0] = sx;
        inst.modelMatrix[3].z = z;
        inst.boundsMin = {-0.5F, -0.5F, -0.1F, 0.F};
        inst.boundsMax = {0.5F, 0.5F, 0.1F, 0.F};
        inst.indexCount = 6u;
        inst.materialIndex = matIdx;
        return inst;
    };

    // A=100m Ccw, B=80m DoubleSided, C=60m Ccw, D=40m Mirrored Cw (intentionally unsorted input).
    const std::array instances{
        makeInst(-60.F, 1.F, 0u),  // id 30 (C, Ccw)
        makeInst(-40.F, -1.F, 0u), // id 40 (D, Cw)
        makeInst(-100.F, 1.F, 0u), // id 10 (A, Ccw)
        makeInst(-80.F, 1.F, 1u),  // id 20 (B, DoubleSided)
    };
    const std::array<std::uint64_t, 4> ids{30u, 40u, 10u, 20u};

    ar::render::StaticCamera camFwd{};
    camFwd.position = {0.F, 0.F, 0.F};
    camFwd.orientation = {0.F, 0.F, 0.F, 1.F}; // Looking -Z
    camFwd.verticalFovRadians = 1.0F;
    camFwd.nearPlane = 0.5F;
    camFwd.farPlane = 200.F;
    const auto fwdCam = ar::render::buildCameraData(camFwd, {128u, 128u});
    REQUIRE(fwdCam);

    const auto fwd = ar::render::cullAndSortTransparentDraws(
        instances, ids, materials, fwdCam->view, fwdCam->viewProj, true);
    CHECK(fwd.totalCount == 4u);
    CHECK(fwd.visibleCount == 4u);
    CHECK(fwd.drawCount == 4u);
    CHECK(fwd.cullAndClassifyMs >= 0.0);
    REQUIRE(fwd.sortMs.has_value());
    CHECK(*fwd.sortMs >= 0.0);
    REQUIRE(fwd.draws.size() == 4u);
    // Must stay strictly A -> B -> C -> D (NOT bucketed by PSO!).
    CHECK(fwd.draws[0].objectId == 10u);
    CHECK(fwd.draws[0].pipeline == ar::render::TransparentPipelineKind::SingleSidedCcw);
    CHECK(fwd.draws[1].objectId == 20u);
    CHECK(fwd.draws[1].pipeline == ar::render::TransparentPipelineKind::DoubleSided);
    CHECK(fwd.draws[2].objectId == 30u);
    CHECK(fwd.draws[2].pipeline == ar::render::TransparentPipelineKind::SingleSidedCcw);
    CHECK(fwd.draws[3].objectId == 40u);
    CHECK(fwd.draws[3].pipeline == ar::render::TransparentPipelineKind::SingleSidedCw);

    // Flip camera to z=-140 looking +Z: order must reverse strictly to D -> C -> B -> A!
    ar::render::StaticCamera camRev = camFwd;
    camRev.position = {0.F, 0.F, -140.F};
    camRev.orientation = {0.F, 1.F, 0.F, 0.F}; // 180 deg around Y -> looking +Z
    const auto revCam = ar::render::buildCameraData(camRev, {128u, 128u});
    REQUIRE(revCam);
    const auto rev = ar::render::cullAndSortTransparentDraws(
        instances, ids, materials, revCam->view, revCam->viewProj, true);
    REQUIRE(rev.draws.size() == 4u);
    CHECK(rev.draws[0].objectId == 40u);
    CHECK(rev.draws[1].objectId == 30u);
    CHECK(rev.draws[2].objectId == 20u);
    CHECK(rev.draws[3].objectId == 10u);

    // Looking away from all 4 instances -> totalCount=4, visibleCount=0, drawCount=0.
    ar::render::StaticCamera camAway = camFwd;
    camAway.position = {0.F, 0.F, 10.F};
    camAway.orientation = {0.F, 1.F, 0.F, 0.F}; // Looking +Z away from negative-Z objects
    const auto awayCam = ar::render::buildCameraData(camAway, {128u, 128u});
    REQUIRE(awayCam);
    const auto away = ar::render::cullAndSortTransparentDraws(
        instances, ids, materials, awayCam->view, awayCam->viewProj, true);
    CHECK(away.totalCount == 4u);
    CHECK(away.visibleCount == 0u);
    CHECK(away.drawCount == 0u);
    CHECK(away.draws.empty());

    // Tie-breaking on equal viewDepth is deterministic by objectId ascending.
    const std::array tied{makeInst(-50.F, 1.F, 0u), makeInst(-50.F, 1.F, 0u)};
    const std::array<std::uint64_t, 2> tiedIds{99u, 12u};
    const auto tiedRes = ar::render::cullAndSortTransparentDraws(
        tied, tiedIds, materials, fwdCam->view, fwdCam->viewProj, true);
    REQUIRE(tiedRes.draws.size() == 2u);
    CHECK(tiedRes.draws[0].objectId == 12u);
    CHECK(tiedRes.draws[1].objectId == 99u);

    // Unsorted mode (used by Weighted Blended OIT) skips CPU depth sort while keeping frustum
    // culling and PSO variant classification intact.
    const auto unsorted = ar::render::cullAndSortTransparentDraws(
        instances, ids, materials, fwdCam->view, fwdCam->viewProj, false);
    CHECK(unsorted.cullAndClassifyMs >= 0.0);
    CHECK_FALSE(unsorted.sortMs.has_value());
    REQUIRE(unsorted.draws.size() == 4u);
    CHECK(unsorted.draws[0].objectId == 30u);
    CHECK(unsorted.draws[1].objectId == 40u);
    CHECK(unsorted.draws[2].objectId == 10u);
    CHECK(unsorted.draws[3].objectId == 20u);
    CHECK(unsorted.draws[1].pipeline == ar::render::TransparentPipelineKind::SingleSidedCw);
    CHECK(unsorted.draws[3].pipeline == ar::render::TransparentPipelineKind::DoubleSided);
}

TEST_CASE(
    "evaluateOitSupport validates independentBlend and RGBA16F/R16F blendable sampled formats",
    "[render-scene-passes]") {
    using ar::rhi::Format;
    using ar::rhi::FormatFeatures;
    const auto fullFormatFeatures = FormatFeatures::ColorAttachment |
                                    FormatFeatures::ColorAttachmentBlend | FormatFeatures::Sampled;

    ar::rhi::DeviceCaps caps{};
    caps.supportsIndependentBlend = true;
    caps.formatFeatures[static_cast<std::size_t>(Format::Rgba16Float)] = fullFormatFeatures;
    caps.formatFeatures[static_cast<std::size_t>(Format::R16Float)] = fullFormatFeatures;

    const auto ok = ar::render::evaluateOitSupport(caps);
    CHECK(ok.supported);
    CHECK(ok.reason.empty());

    {
        auto missingIndep = caps;
        missingIndep.supportsIndependentBlend = false;
        const auto res = ar::render::evaluateOitSupport(missingIndep);
        CHECK_FALSE(res.supported);
        CHECK(res.reason.find("independentBlend") != std::string::npos);
    }
    {
        auto missingRgbaBlend = caps;
        missingRgbaBlend.formatFeatures[static_cast<std::size_t>(Format::Rgba16Float)] =
            FormatFeatures::ColorAttachment | FormatFeatures::Sampled;
        const auto res = ar::render::evaluateOitSupport(missingRgbaBlend);
        CHECK_FALSE(res.supported);
        CHECK(res.reason.find("RGBA16F") != std::string::npos);
    }
    {
        auto missingR16Sampled = caps;
        missingR16Sampled.formatFeatures[static_cast<std::size_t>(Format::R16Float)] =
            FormatFeatures::ColorAttachment | FormatFeatures::ColorAttachmentBlend;
        const auto res = ar::render::evaluateOitSupport(missingR16Sampled);
        CHECK_FALSE(res.supported);
        CHECK(res.reason.find("R16F") != std::string::npos);
    }
}

static_assert(!std::is_copy_constructible_v<ar::render::TransparentForwardPass>);
static_assert(!std::is_copy_constructible_v<ar::render::OitAccumulationPass>);
static_assert(!std::is_copy_constructible_v<ar::render::OitCompositePass>);

static_assert(ar::render::kIsFrameCopyable<ar::render::SceneDrawCommand>);
static_assert(ar::render::kIsFrameCopyable<ar::render::TransparentDraw>);
static_assert(!ar::render::kIsFrameCopyable<int*>);
static_assert(!ar::render::kIsFrameCopyable<std::span<const ar::render::SceneDrawCommand>>);
static_assert(!ar::render::kIsFrameCopyable<std::string_view>);
static_assert(!ar::render::kIsFrameCopyable<ar::render::SceneGeometryInputs>);

TEST_CASE(
    "RenderGraph FrameArray enforces identity, overflow, arena budget, and clean recovery",
    "[render-gbuffer-input-validation]") {
    using ar::render::FrameArray;
    using ar::render::RenderGraph;
    using ar::render::SceneDrawCommand;

    // Arenas must outlive any RenderGraph bound to them.
    ar::core::FrameLinearArena arenaA(64u * 1024u, ar::core::MemoryTag::RenderWorld);
    ar::core::FrameLinearArena arenaB(64u * 1024u, ar::core::MemoryTag::RenderWorld);
    ar::core::FrameLinearArena tinyArena(64u, ar::core::MemoryTag::RenderWorld, 4096u);

    // 1. Default-constructed FrameArray is invalid; unreset / cleared graphs reject copyToFrame.
    const FrameArray<SceneDrawCommand> uninitialized{};
    CHECK_FALSE(uninitialized.valid());
    CHECK(uninitialized.empty());

    RenderGraph graphA;
    RenderGraph graphB;
    CHECK_FALSE(graphA.identity().valid());
    const std::array<SceneDrawCommand, 2> sampleDraws{
        SceneDrawCommand{3u, 1u, 0u, 0, 0u}, SceneDrawCommand{6u, 2u, 3u, 1, 1u}};
    {
        const auto notReset = graphA.copyToFrame<SceneDrawCommand>(sampleDraws, "UnresetPass");
        REQUIRE_FALSE(notReset);
        CHECK(notReset.error().category == ar::core::ErrorCategory::InvalidState);
    }

    // 2. Two independent graphs get distinct monotonic global generations AND distinct instanceIds.
    graphA.reset(arenaA);
    graphB.reset(arenaB);
    REQUIRE(graphA.generation() != graphB.generation());
    REQUIRE(graphA.identity().valid());
    REQUIRE(graphB.identity().valid());
    CHECK(graphA.identity().instanceId != graphB.identity().instanceId);
    CHECK(graphA.identity() != graphB.identity());

    // 3. Legal empty slice allocates zero bytes yet binds to the owning graph identity.
    const std::size_t bytesBeforeEmpty = arenaA.usedBytes();
    const auto emptyFrozen =
        graphA.copyToFrame<SceneDrawCommand>(std::span<const SceneDrawCommand>{}, "EmptyPass");
    REQUIRE(emptyFrozen);
    CHECK(emptyFrozen->valid());
    CHECK(emptyFrozen->empty());
    CHECK(emptyFrozen->owner() == graphA.identity());
    CHECK(arenaA.usedBytes() == bytesBeforeEmpty);
    CHECK(graphA.frameCopiedBytes() == 0u);

    // 4. Normal copy updates frameCopiedBytes and survives clear/reset generation invalidation.
    const auto copied = graphA.copyToFrame<SceneDrawCommand>(sampleDraws, "CopyPass");
    REQUIRE(copied);
    CHECK(copied->valid());
    CHECK(copied->size() == sampleDraws.size());
    CHECK(copied->owner() == graphA.identity());
    CHECK(graphA.frameCopiedBytes() == sampleDraws.size() * sizeof(SceneDrawCommand));

    const auto stats = graphA.compile();
    REQUIRE(stats);
    CHECK(stats->frameCopiedBytes == sampleDraws.size() * sizeof(SceneDrawCommand));
    CHECK(stats->arenaBytesUsed >= stats->frameCopiedBytes);

    graphA.clear();
    CHECK_FALSE(graphA.identity().valid());
    CHECK(graphA.frameCopiedBytes() == 0u);
    {
        const auto afterClear = graphA.copyToFrame<SceneDrawCommand>(sampleDraws, "AfterClear");
        REQUIRE_FALSE(afterClear);
        CHECK(afterClear.error().category == ar::core::ErrorCategory::InvalidState);
    }

    // 5. Multiplication overflow guard rejects count * sizeof(T) wraparound without UB.
    {
        const std::size_t maxSafeCount =
            (std::numeric_limits<std::size_t>::max)() / sizeof(SceneDrawCommand);
        const auto safeBytes =
            RenderGraph::checkedCopyByteCount(maxSafeCount, sizeof(SceneDrawCommand));
        REQUIRE(safeBytes.has_value());
        CHECK(*safeBytes == maxSafeCount * sizeof(SceneDrawCommand));
        CHECK_FALSE(
            RenderGraph::checkedCopyByteCount(maxSafeCount + 1u, sizeof(SceneDrawCommand))
                .has_value());
        CHECK_FALSE(
            RenderGraph::checkedCopyByteCount(
                (std::numeric_limits<std::size_t>::max)(), sizeof(SceneDrawCommand))
                .has_value());
        const auto zeroBytes = RenderGraph::checkedCopyByteCount(0u, sizeof(SceneDrawCommand));
        REQUIRE(zeroBytes.has_value());
        CHECK(*zeroBytes == 0u);
    }

    // 6. Tiny arena budget exhaustion reports OutputFailed with pass name + requested bytes,
    // prevents compilation/submission, and recovers cleanly after clear + reset.
    graphA.reset(tinyArena);
    tinyArena.setMaxBytes(tinyArena.usedBytes() + sizeof(SceneDrawCommand));
    {
        const auto oom = graphA.copyToFrame<SceneDrawCommand>(sampleDraws, "TinyBudgetPass");
        REQUIRE_FALSE(oom);
        CHECK(oom.error().category == ar::core::ErrorCategory::OutputFailed);
        CHECK(oom.error().message.find("TinyBudgetPass") != std::string::npos);
        CHECK(
            oom.error().message.find(
                std::to_string(sampleDraws.size() * sizeof(SceneDrawCommand))) !=
            std::string::npos);
        CHECK(graphA.hasSetupError());
        CHECK_FALSE(graphA.compile().has_value());
    }

    graphA.clear();
    tinyArena.reset();
    tinyArena.setMaxBytes(0u);
    graphA.reset(tinyArena);
    const auto recovered = graphA.copyToFrame<SceneDrawCommand>(sampleDraws, "RecoveredPass");
    REQUIRE(recovered);
    CHECK(recovered->size() == sampleDraws.size());
    CHECK(graphA.compile().has_value());
    graphA.clear();
    graphB.clear();
}

TEST_CASE(
    "Source include boundaries keep RHI and Render strictly unidirectional",
    "[render-gbuffer-input-validation]") {
    namespace fs = std::filesystem;
    const fs::path repoRoot = fs::path(__FILE__).parent_path().parent_path().parent_path();
    const fs::path rhiDir = repoRoot / "engine" / "rhi";
    const fs::path renderDir = repoRoot / "engine" / "render";
    REQUIRE(fs::is_directory(rhiDir));
    REQUIRE(fs::is_directory(renderDir));

    auto scanForbiddenIncludes = [](const fs::path& root,
                                    const std::vector<std::string_view>& forbiddenPrefixes) {
        std::vector<std::string> violations;
        for (const auto& entry : fs::recursive_directory_iterator(root)) {
            if (!entry.is_regular_file()) {
                continue;
            }
            const auto ext = entry.path().extension().string();
            if (ext != ".h" && ext != ".hpp" && ext != ".cpp") {
                continue;
            }
            std::ifstream in(entry.path());
            REQUIRE(in.is_open());
            std::string line;
            std::size_t lineNo = 0u;
            while (std::getline(in, line)) {
                ++lineNo;
                const std::size_t first = line.find_first_not_of(" \t");
                if (first == std::string::npos || line.compare(first, 8u, "#include") != 0) {
                    continue;
                }
                const std::size_t openPos = line.find_first_of("\"<", first + 8u);
                if (openPos == std::string::npos) {
                    continue;
                }
                const char closeCh = (line[openPos] == '"') ? '"' : '>';
                const std::size_t closePos = line.find(closeCh, openPos + 1u);
                if (closePos == std::string::npos) {
                    continue;
                }
                const std::string_view target(line.data() + openPos + 1u, closePos - openPos - 1u);
                for (const auto prefix : forbiddenPrefixes) {
                    if (target.starts_with(prefix) || target == prefix) {
                        violations.push_back(
                            entry.path().generic_string() + ":" + std::to_string(lineNo) +
                            " includes forbidden '" + std::string(target) + "'");
                    }
                }
            }
        }
        return violations;
    };

    // RHI must never include render, scene, runtime, editor, or ImGui headers.
    const auto rhiViolations = scanForbiddenIncludes(
        rhiDir, {"render/", "scene/", "runtime/", "editor/", "imgui", "ImGuizmo"});
    INFO((rhiViolations.empty() ? std::string("clean") : rhiViolations.front()));
    CHECK(rhiViolations.empty());

    // Render must never include Vulkan/volk headers or upper layers (scene/runtime/editor/ImGui).
    const auto renderViolations = scanForbiddenIncludes(
        renderDir,
        {"vulkan/", "volk", "vk_mem_alloc", "scene/", "runtime/", "editor/", "imgui", "ImGuizmo"});
    INFO((renderViolations.empty() ? std::string("clean") : renderViolations.front()));
    CHECK(renderViolations.empty());
}

namespace render_context_test {

struct TestFilterPush {
    std::uint32_t sourceSlot = 0u;
    std::uint32_t width = 0u;
    std::uint32_t height = 0u;
    std::uint32_t pad = 0u;
};

struct ExplicitFullscreenPush {
    std::uint32_t sourceSlot = 0u;
    std::uint32_t extraSlot = 0u;
    std::uint32_t bufferSlot = 0u;
    std::uint32_t samplerSlot = 0u;
    std::uint32_t outputWidth = 0u;
    std::uint32_t outputHeight = 0u;
    float weight = 0.0F;
    std::uint32_t pad = 0u;
};

struct ExplicitComputePush {
    std::uint32_t inSlot = 0u;
    std::uint32_t outSlot = 0u;
    std::uint32_t countSlot = 0u;
    std::uint32_t count = 0u;
};

struct OverflowSamplerPush {
    std::uint32_t s0 = 0u;
    std::uint32_t s1 = 0u;
    std::uint32_t s2 = 0u;
    std::uint32_t s3 = 0u;
    std::uint32_t s4 = 0u;
    std::uint32_t pad = 0u;
};

} // namespace render_context_test

namespace ar::render {

template <> struct ShaderPushContract<render_context_test::TestFilterPush> {
    using P = render_context_test::TestFilterPush;
    static constexpr std::string_view kDefaultLabel = "TestDown";
    static constexpr std::uint32_t P::* kExtentWidth = &P::width;
    static constexpr std::uint32_t P::* kExtentHeight = &P::height;
    static constexpr std::array<ShaderSlotSpec<P>, 1> kSlots = {{
        colorSlot(&P::sourceSlot, "source", rhi::Format::Rgba16Float, true),
    }};
};

template <> struct ShaderPushContract<render_context_test::ExplicitFullscreenPush> {
    using P = render_context_test::ExplicitFullscreenPush;
    static constexpr std::string_view kDefaultLabel = "ExplicitFs";
    static constexpr std::array<ShaderSlotSpec<P>, 4> kSlots = {{
        colorSlot(&P::sourceSlot, "sourceSlot", rhi::Format::Undefined, false),
        optionalDepthSlot(&P::extraSlot, "extraSlot", true),
        bufferSlot<gpu::FrameGpu>(&P::bufferSlot, "bufferSlot"),
        samplerSlot(&P::samplerSlot, "samplerSlot", false),
    }};
};

template <> struct ShaderPushContract<render_context_test::ExplicitComputePush> {
    using P = render_context_test::ExplicitComputePush;
    static constexpr std::string_view kDefaultLabel = "ExplicitCs";
    static constexpr std::array<std::uint32_t, 3> kDefaultWorkgroupSize{64u, 1u, 1u};
    static constexpr std::array<ShaderSlotSpec<P>, 3> kSlots = {{
        bufferSlot<gpu::FrameGpu>(&P::inSlot, "inSlot"),
        writeBufferSlot<gpu::FrameGpu>(&P::outSlot, "outSlot"),
        readWriteBufferSlot<CullCounts>(&P::countSlot, "countSlot"),
    }};
};

template <> struct ShaderPushContract<render_context_test::OverflowSamplerPush> {
    using P = render_context_test::OverflowSamplerPush;
    static constexpr std::string_view kDefaultLabel = "OverflowSampler";
    static constexpr std::array<ShaderSlotSpec<P>, 5> kSlots = {{
        samplerSlot(&P::s0, "s0", false),
        samplerSlot(&P::s1, "s1", false),
        samplerSlot(&P::s2, "s2", false),
        samplerSlot(&P::s3, "s3", false),
        samplerSlot(&P::s4, "s4", false),
    }};
};

} // namespace ar::render

TEST_CASE(
    "RenderContext enforces write-intent compatibility, overlap guards, and first-error "
    "short-circuit",
    "[render-gbuffer-input-validation]") {
    using namespace ar::render;
    using render_context_test::TestFilterPush;
    static_assert(!std::is_copy_constructible_v<TextureTarget>);
    static_assert(!std::is_copy_constructible_v<MipChain>);
    static_assert(!std::is_copy_constructible_v<BufferTarget>);
    static_assert(!std::is_copy_constructible_v<TextureWriteIntent>);
    static_assert(sizeof(CullCounts) == 8u);
    static_assert(offsetof(CullCounts, emittedCommandCount) == 4u);

    CHECK(halfResolution({1u, 1u}) == ar::rhi::Extent2D{1u, 1u});
    CHECK(halfResolution({1920u, 1080u}) == ar::rhi::Extent2D{960u, 540u});
    CHECK(halfResolution({0u, 1080u}) == ar::rhi::Extent2D{0u, 0u});
    CHECK(mipChainLevels({960u, 540u}, 3u) == 3u);
    CHECK(mipChainLevels({1u, 1u}, 8u) == 1u);

    FullscreenProgram<TestFilterPush> overwriteProg{};
    auto stageDown = overwriteProg.stage("test_down.frag", ar::rhi::Format::Rgba16Float);
    REQUIRE_FALSE(stageDown.setupError.has_value());
    overwriteProg.pipeline = ar::rhi::PipelineHandle::make(1u, 1u);

    FullscreenProgram<TestFilterPush> addProg{};
    auto stageUp = addProg.stage(
        "test_up.frag",
        ar::rhi::Format::Rgba16Float,
        {.writeMode = FullscreenWriteMode::PreserveAdd, .label = "TestUp"});
    REQUIRE_FALSE(stageUp.setupError.has_value());
    addProg.pipeline = ar::rhi::PipelineHandle::make(1u, 1u);

    ar::core::FrameLinearArena arena(256u * 1024u);
    RenderGraph graph;

    // 1. Valid distinct-mip chain advances version only on commit; constructing intent does not
    //    mutate cursor version.
    graph.reset(arena);
    {
        RenderContext ctx(graph, "TestEffect");
        auto src = ctx.createTexture({"SrcHdr", ar::rhi::Format::Rgba16Float, {16u, 16u}});
        auto chain = ctx.createMipChain({
            .name = "Chain",
            .format = ar::rhi::Format::Rgba16Float,
            .extent = {8u, 8u},
            .maxLevels = 3u,
        });
        REQUIRE(chain.levels() == 3u);
        const auto versionBeforeIntent = chain.current().rg().version;
        auto intent0 = chain.overwriteMip(0u);
        CHECK(chain.current().rg().version == versionBeforeIntent);

        {
            auto step = ctx.fullscreen(overwriteProg);
            step.bindTexture(&TestFilterPush::sourceSlot, src.current());
            step.drawTo(std::move(intent0));
        }
        REQUIRE_FALSE(ctx.failed());
        CHECK(chain.current().rg().version > versionBeforeIntent);

        {
            auto step = ctx.fullscreen(overwriteProg);
            step.bindTexture(&TestFilterPush::sourceSlot, chain.readMip(0u));
            step.drawTo(chain.overwriteMip(1u));
        }
        REQUIRE_FALSE(ctx.failed());

        {
            auto step = ctx.fullscreen(addProg);
            step.bindTexture(&TestFilterPush::sourceSlot, chain.readMip(1u));
            step.drawTo(chain.addToMip(0u));
        }
        REQUIRE_FALSE(ctx.failed());
    }
    graph.clear();
    arena.reset();

    // 2. Self-overlap on the same mip MUST be rejected without leaving a setupError on the graph.
    graph.reset(arena);
    {
        RenderContext ctx(graph, "OverlapTest");
        auto chain = ctx.createMipChain({
            .name = "Chain",
            .format = ar::rhi::Format::Rgba16Float,
            .extent = {8u, 8u},
            .maxLevels = 2u,
        });
        const auto verBefore = chain.current().rg().version;
        {
            auto step = ctx.fullscreen(overwriteProg);
            step.bindTexture(&TestFilterPush::sourceSlot, chain.readMip(0u));
            step.drawTo(chain.overwriteMip(0u));
        }
        CHECK(ctx.failed());
        CHECK(ctx.error()->category == ar::core::ErrorCategory::InvalidArguments);
        CHECK(chain.current().rg().version == verBefore);
        CHECK_FALSE(graph.hasSetupError());

        // Short-circuit after first error: subsequent resource creation returns safe empty cursors.
        auto skipped = ctx.createMipChain({
            .name = "AfterError",
            .format = ar::rhi::Format::Rgba16Float,
            .extent = {8u, 8u},
            .maxLevels = 3u,
        });
        CHECK_FALSE(skipped.valid());
        CHECK(skipped.levels() == 0u);
    }
    graph.clear();
    arena.reset();

    // 3. Incompatible write mode (addToMip on Overwrite PSO, or overwriteMip on PreserveAdd PSO).
    graph.reset(arena);
    {
        RenderContext ctx(graph, "ModeMismatch");
        auto src = ctx.createTexture({"SrcHdr", ar::rhi::Format::Rgba16Float, {8u, 8u}});
        auto chain = ctx.createMipChain({
            .name = "Chain",
            .format = ar::rhi::Format::Rgba16Float,
            .extent = {8u, 8u},
            .maxLevels = 2u,
        });
        {
            auto step = ctx.fullscreen(overwriteProg);
            step.bindTexture(&TestFilterPush::sourceSlot, src.current());
            step.drawTo(chain.addToMip(0u));
        }
        CHECK(ctx.failed());
        CHECK(ctx.error()->category == ar::core::ErrorCategory::InvalidArguments);
    }
    graph.clear();
    arena.reset();

    // 4. Reusing an already consumed one-shot write intent is rejected.
    graph.reset(arena);
    {
        RenderContext ctx(graph, "IntentReuse");
        auto src = ctx.createTexture({"SrcHdr", ar::rhi::Format::Rgba16Float, {8u, 8u}});
        auto dst = ctx.createTexture({"DstHdr", ar::rhi::Format::Rgba16Float, {8u, 8u}});
        const auto intent = dst.overwrite();
        {
            auto step = ctx.fullscreen(overwriteProg);
            step.bindTexture(&TestFilterPush::sourceSlot, src.current());
            step.drawTo(intent);
        }
        REQUIRE_FALSE(ctx.failed());
        CHECK_FALSE(intent.valid());
        {
            auto step = ctx.fullscreen(overwriteProg);
            step.bindTexture(&TestFilterPush::sourceSlot, src.current());
            step.drawTo(intent);
        }
        CHECK(ctx.failed());
        CHECK(ctx.error()->category == ar::core::ErrorCategory::InvalidArguments);
    }
    graph.clear();
}

TEST_CASE(
    "Explicit FullscreenDraw and ComputeDispatch reject duplicate, missing, stale, and "
    "conflicting bindings",
    "[render-gbuffer-input-validation]") {
    using namespace ar::render;
    using FsPush = render_context_test::ExplicitFullscreenPush;
    using CsPush = render_context_test::ExplicitComputePush;

    FullscreenProgram<FsPush> fsProg{};
    auto fsStage = fsProg.stage("test.frag", ar::rhi::Format::R8Unorm);
    REQUIRE_FALSE(fsStage.setupError.has_value());
    fsProg.pipeline = ar::rhi::PipelineHandle::make(1u, 1u);

    ComputeProgram<CsPush> csProg{};
    auto csStage = csProg.stage("test.comp");
    REQUIRE_FALSE(csStage.setupError.has_value());
    csProg.pipeline = ar::rhi::PipelineHandle::make(2u, 1u);

    ar::core::FrameLinearArena arenaA(256u * 1024u);
    ar::core::FrameLinearArena arenaB(256u * 1024u);
    RenderGraph graphA;
    RenderGraph graphB;

    // 1. Destructor of unfinalized FullscreenDraw / ComputeDispatch never registers a pass or
    //    advances versions.
    graphA.reset(arenaA);
    {
        RenderContext ctx(graphA, "Unfinalized");
        auto src = ctx.createTexture({"Src", ar::rhi::Format::Rgba16Float, {8u, 8u}});
        auto buf = ctx.createBuffer<ar::gpu::FrameGpu>("Cam", 1u);
        {
            auto draw = ctx.fullscreen(fsProg);
            draw.bindTexture(&FsPush::sourceSlot, src.current());
            draw.bindBuffer(&FsPush::bufferSlot, buf.current());
            // Intentionally abandoned without drawTo / drawToNew.
        }
        CHECK_FALSE(ctx.failed());
        const auto stats = graphA.compile();
        REQUIRE(stats.has_value());
        CHECK(stats->totalPasses == 0u);
    }
    graphA.clear();
    arenaA.reset();

    // 2. Duplicate slot binding and conflict with system extent field are rejected with field
    // names.
    graphA.reset(arenaA);
    {
        RenderContext ctx(graphA, "DuplicateSlot");
        auto src = ctx.createTexture({"Src", ar::rhi::Format::Rgba16Float, {8u, 8u}});
        auto buf = ctx.createBuffer<ar::gpu::FrameGpu>("Cam", 1u);
        auto draw = ctx.fullscreen(fsProg);
        draw.bindTexture(&FsPush::sourceSlot, src.current());
        draw.bindTexture(&FsPush::sourceSlot, src.current());
        draw.bindBuffer(&FsPush::bufferSlot, buf.current());
        const auto out = draw.drawToNew("Out", ar::rhi::Format::R8Unorm, {8u, 8u});
        CHECK_FALSE(out.valid());
        REQUIRE(ctx.failed());
        CHECK(ctx.error()->message.find("sourceSlot") != std::string::npos);
        CHECK(ctx.error()->message.find("duplicate") != std::string::npos);
        CHECK_FALSE(graphA.hasSetupError());
        const auto stats = graphA.compile();
        REQUIRE(stats.has_value());
        CHECK(stats->totalPasses == 0u);
        CHECK(stats->totalTextures == 1u);
    }
    graphA.clear();
    arenaA.reset();

    graphA.reset(arenaA);
    {
        RenderContext ctx(graphA, "ExtentConflict");
        auto src = ctx.createTexture({"Src", ar::rhi::Format::Rgba16Float, {8u, 8u}});
        auto buf = ctx.createBuffer<ar::gpu::FrameGpu>("Cam", 1u);
        auto draw = ctx.fullscreen(fsProg);
        draw.bindTexture(&FsPush::outputWidth, src.current());
        draw.bindBuffer(&FsPush::bufferSlot, buf.current());
        const auto out = draw.drawToNew("Out", ar::rhi::Format::R8Unorm, {8u, 8u});
        CHECK_FALSE(out.valid());
        REQUIRE(ctx.failed());
        CHECK(ctx.error()->message.find("extent") != std::string::npos);
        const auto stats = graphA.compile();
        REQUIRE(stats.has_value());
        CHECK(stats->totalPasses == 0u);
        CHECK(stats->totalTextures == 1u);
    }
    graphA.clear();
    arenaA.reset();

    // 3. Missing required slot is rejected with the missing slot name without creating transient
    //    textures or passes.
    graphA.reset(arenaA);
    {
        RenderContext ctx(graphA, "MissingSlot");
        auto src = ctx.createTexture({"Src", ar::rhi::Format::Rgba16Float, {8u, 8u}});
        auto draw = ctx.fullscreen(fsProg);
        draw.bindTexture(&FsPush::sourceSlot, src.current());
        // Intentionally omit required bufferSlot.
        const auto out = draw.drawToNew("Out", ar::rhi::Format::R8Unorm, {8u, 8u});
        CHECK_FALSE(out.valid());
        REQUIRE(ctx.failed());
        CHECK(ctx.error()->message.find("bufferSlot") != std::string::npos);
        CHECK(ctx.error()->message.find("unbound") != std::string::npos);
        const auto stats = graphA.compile();
        REQUIRE(stats.has_value());
        CHECK(stats->totalPasses == 0u);
        CHECK(stats->totalTextures == 1u);
    }
    graphA.clear();
    arenaA.reset();

    // 4. Cross-graph handle rejection and SurfaceInput invalidation on field swap or graph reset.
    graphA.reset(arenaA);
    graphB.reset(arenaB);
    {
        RenderContext ctxA(graphA, "CrossGraphA");
        RenderContext ctxB(graphB, "CrossGraphB");
        auto depthA = ctxA.createTexture({"DepthA", ar::rhi::Format::D32Sfloat, {8u, 8u}});
        auto normalA = ctxA.createTexture({"NormalA", ar::rhi::Format::Rgba16Float, {8u, 8u}});
        auto camA = ctxA.createBuffer<ar::gpu::FrameGpu>("CamA", 1u);
        auto foreignSrc = ctxB.createTexture({"Foreign", ar::rhi::Format::Rgba16Float, {8u, 8u}});

        auto validSurface = validateSurfaceInput(
            graphA,
            "SurfaceCheck",
            SurfaceInput::fromHandles(
                depthA.current().rg(), normalA.current().rg(), camA.current().rg()));
        REQUIRE(validSurface.has_value());
        CHECK(validSurface->validatedFor(graphA));
        CHECK_FALSE(validSurface->validatedFor(graphB));

        // Replacing normal with an invalid format (depth) invalidates cached validation.
        auto mutated = *validSurface;
        mutated.normal = validSurface->depth;
        CHECK_FALSE(mutated.validatedFor(graphA));
        CHECK_FALSE(validateSurfaceInput(graphA, "SurfaceCheck", mutated).has_value());

        // Cross-graph texture binding must fail cleanly without advancing target version.
        auto dst = ctxA.createTexture({"Dst", ar::rhi::Format::R8Unorm, {8u, 8u}});
        const auto verBefore = dst.current().rg().version;
        auto draw = ctxA.fullscreen(fsProg);
        draw.bindTexture(&FsPush::sourceSlot, foreignSrc.current());
        draw.bindBuffer(&FsPush::bufferSlot, camA.current());
        draw.drawTo(dst.overwrite());
        REQUIRE(ctxA.failed());
        CHECK(dst.current().rg().version == verBefore);
        CHECK_FALSE(graphA.hasSetupError());
        const auto stats = graphA.compile();
        REQUIRE(stats.has_value());
        CHECK(stats->totalPasses == 0u);
    }
    graphA.clear();
    graphB.clear();
    arenaA.reset();
    arenaB.reset();

    // 5. ComputeDispatch rejects read/write buffer aliasing and mismatched write policy.
    graphA.reset(arenaA);
    {
        RenderContext ctx(graphA, "ComputeAlias");
        auto buf = ctx.createBuffer<ar::gpu::FrameGpu>("Shared", 1u);
        auto cnt = ctx.createBuffer<CullCounts>("Counts", 1u);
        const auto verBefore = buf.current().rg().version;
        auto cs = ctx.compute(csProg);
        cs.bindBuffer(&CsPush::inSlot, buf.current());
        cs.writeBuffer(&CsPush::outSlot, buf.overwrite());
        cs.readWriteBuffer(&CsPush::countSlot, cnt.readWrite());
        cs.dispatchThreads(1u, 1u, 1u);
        REQUIRE(ctx.failed());
        CHECK(buf.current().rg().version == verBefore);
        const auto stats = graphA.compile();
        REQUIRE(stats.has_value());
        CHECK(stats->totalPasses == 0u);
    }
    graphA.clear();
    arenaA.reset();

    // 5b. Multiple separate-statement temporary BufferWriteIntent arguments stay owned inside
    //     ComputeDispatch (no dangling pointer / stack-slot reuse) and advance both versions.
    graphA.reset(arenaA);
    {
        RenderContext ctx(graphA, "ComputeDistinctWrites");
        auto inBuf = ctx.createBuffer<ar::gpu::FrameGpu>("In", 1u);
        auto outBuf = ctx.createBuffer<ar::gpu::FrameGpu>("Out", 1u);
        auto cnt = ctx.createBuffer<CullCounts>("Counts", 1u);
        const auto outVerBefore = outBuf.current().rg().version;
        const auto cntVerBefore = cnt.current().rg().version;
        auto cs = ctx.compute(csProg);
        cs.bindBuffer(&CsPush::inSlot, inBuf.current());
        cs.writeBuffer(&CsPush::outSlot, outBuf.overwrite());
        cs.readWriteBuffer(&CsPush::countSlot, cnt.readWrite());
        cs.dispatchThreads(1u, 1u, 1u);
        REQUIRE_FALSE(ctx.failed());
        CHECK(outBuf.current().rg().version > outVerBefore);
        CHECK(cnt.current().rg().version > cntVerBefore);
    }
    graphA.clear();
    arenaA.reset();

    graphA.reset(arenaA);
    {
        RenderContext ctx(graphA, "ComputePolicyMismatch");
        auto inBuf = ctx.createBuffer<ar::gpu::FrameGpu>("In", 1u);
        auto outBuf = ctx.createBuffer<ar::gpu::FrameGpu>("Out", 1u);
        auto cnt = ctx.createBuffer<CullCounts>("Counts", 1u);
        auto cs = ctx.compute(csProg);
        cs.bindBuffer(&CsPush::inSlot, inBuf.current());
        cs.writeBuffer(&CsPush::outSlot, outBuf.readWrite()); // wrong policy!
        cs.readWriteBuffer(&CsPush::countSlot, cnt.readWrite());
        cs.dispatchThreads(1u, 1u, 1u);
        REQUIRE(ctx.failed());
        const auto stats = graphA.compile();
        REQUIRE(stats.has_value());
        CHECK(stats->totalPasses == 0u);
    }
    graphA.clear();
}

TEST_CASE(
    "ShaderPushContract rejects kind mismatch, scalar fields, capacity overflow, short FrameGpu, "
    "wrong format/mip, stale graph reset, and disabled BindingTrace allocates nothing",
    "[render-gbuffer-input-validation]") {
    using namespace ar::render;
    using Eval = ar::gpu::RenderGtaoPushParams;

    FullscreenProgram<Eval> evalProg{};
    auto baseStage = evalProg.stage("render_gtao.frag", ar::rhi::Format::R8Unorm);
    REQUIRE_FALSE(baseStage.setupError.has_value());
    evalProg.pipeline = ar::rhi::PipelineHandle::make(11u, 1u);

    FullscreenProgram<Eval> evalMipsProg{};
    auto mipsStage = evalMipsProg.stage(
        "render_gtao_mips.frag",
        ar::rhi::Format::R8Unorm,
        {.variantLabel = "AR_GTAO_DEPTH_MIPS", .extraRequired = {&Eval::mipDepthSlot}});
    REQUIRE_FALSE(mipsStage.setupError.has_value());
    evalMipsProg.pipeline = ar::rhi::PipelineHandle::make(12u, 1u);

    // 1. Stage setup rejects > kMaxContractSlots extraRequired, scalar extraRequired, and
    //    duplicate extraRequired without silently ignoring entries.
    {
        FullscreenProgram<Eval> badOverflow{};
        auto st = badOverflow.stage(
            "render_gtao.frag",
            ar::rhi::Format::R8Unorm,
            {.extraRequired = {
                 &Eval::mipDepthSlot,
                 &Eval::mipDepthSlot,
                 &Eval::mipDepthSlot,
                 &Eval::mipDepthSlot,
                 &Eval::mipDepthSlot,
                 &Eval::mipDepthSlot,
                 &Eval::mipDepthSlot,
                 &Eval::mipDepthSlot,
                 &Eval::mipDepthSlot,
                 &Eval::mipDepthSlot,
                 &Eval::mipDepthSlot,
                 &Eval::mipDepthSlot,
                 &Eval::mipDepthSlot,
                 &Eval::mipDepthSlot,
                 &Eval::mipDepthSlot,
                 &Eval::mipDepthSlot,
                 &Eval::mipDepthSlot}});
        REQUIRE(st.setupError.has_value());
        CHECK(st.setupError->message.find("capacity overflow") != std::string::npos);

        FullscreenProgram<Eval> badScalar{};
        auto stScalar = badScalar.stage(
            "render_gtao.frag", ar::rhi::Format::R8Unorm, {.extraRequired = {&Eval::sliceCount}});
        REQUIRE(stScalar.setupError.has_value());
        CHECK(stScalar.setupError->message.find("undeclared") != std::string::npos);

        FullscreenProgram<Eval> badDup{};
        auto stDup = badDup.stage(
            "render_gtao.frag",
            ar::rhi::Format::R8Unorm,
            {.extraRequired = {&Eval::mipDepthSlot, &Eval::mipDepthSlot}});
        REQUIRE(stDup.setupError.has_value());
        CHECK(stDup.setupError->message.find("duplicate") != std::string::npos);

        ComputeProgram<render_context_test::ExplicitComputePush> badCs{};
        auto csOv = badCs.stage(
            "test.comp",
            {.extraRequired = {
                 &render_context_test::ExplicitComputePush::inSlot,
                 &render_context_test::ExplicitComputePush::inSlot,
                 &render_context_test::ExplicitComputePush::inSlot,
                 &render_context_test::ExplicitComputePush::inSlot,
                 &render_context_test::ExplicitComputePush::inSlot,
                 &render_context_test::ExplicitComputePush::inSlot,
                 &render_context_test::ExplicitComputePush::inSlot,
                 &render_context_test::ExplicitComputePush::inSlot,
                 &render_context_test::ExplicitComputePush::inSlot,
                 &render_context_test::ExplicitComputePush::inSlot,
                 &render_context_test::ExplicitComputePush::inSlot,
                 &render_context_test::ExplicitComputePush::inSlot,
                 &render_context_test::ExplicitComputePush::inSlot,
                 &render_context_test::ExplicitComputePush::inSlot,
                 &render_context_test::ExplicitComputePush::inSlot,
                 &render_context_test::ExplicitComputePush::inSlot,
                 &render_context_test::ExplicitComputePush::inSlot}});
        REQUIRE(csOv.setupError.has_value());
        CHECK(csOv.setupError->message.find("capacity overflow") != std::string::npos);
    }

    ar::core::FrameLinearArena arena(256u * 1024u);
    RenderGraph graph;

    // 2. Semantic kind mismatches (Color -> Depth2D, Depth -> Color2D, Buffer -> Color2D,
    //    Sampler -> ReadBuffer) and scalar fields (sliceCount / maxDepthMip) are rejected.
    graph.reset(arena);
    {
        RenderContext ctx(graph, "KindMismatch");
        auto depth = ctx.createTexture({"GBuffer.Depth", ar::rhi::Format::D32Sfloat, {16u, 16u}});
        auto normal =
            ctx.createTexture({"GBuffer.Normal", ar::rhi::Format::Rgba16Float, {16u, 16u}});
        auto cam = ctx.createBuffer<ar::gpu::FrameGpu>("Frame", 1u);

        {
            RenderContext c1(graph, "ColorIntoDepth");
            auto d = c1.fullscreen(evalProg);
            d.bindTexture(&Eval::depthSlot, normal.current());
            d.bindTexture(&Eval::normalSlot, normal.current());
            d.bindBuffer(&Eval::frameSlot, cam.current());
            CHECK_FALSE(d.drawToNew("Ao", ar::rhi::Format::R8Unorm, {16u, 16u}).valid());
            REQUIRE(c1.failed());
            CHECK(c1.error()->message.find("Depth2D") != std::string::npos);
            CHECK(c1.error()->message.find("Color2D") != std::string::npos);
        }
        {
            RenderContext c2(graph, "DepthIntoColor");
            auto d = c2.fullscreen(evalProg);
            d.bindDepth(&Eval::depthSlot, depth.current());
            d.bindDepth(&Eval::normalSlot, depth.current());
            d.bindBuffer(&Eval::frameSlot, cam.current());
            CHECK_FALSE(d.drawToNew("Ao", ar::rhi::Format::R8Unorm, {16u, 16u}).valid());
            REQUIRE(c2.failed());
            CHECK(c2.error()->message.find("Color2D") != std::string::npos);
            CHECK(c2.error()->message.find("Depth2D") != std::string::npos);
        }
        {
            RenderContext c3(graph, "BufferIntoColor");
            auto d = c3.fullscreen(evalProg);
            d.bindDepth(&Eval::depthSlot, depth.current());
            d.bindBuffer(&Eval::normalSlot, cam.current());
            d.bindBuffer(&Eval::frameSlot, cam.current());
            CHECK_FALSE(d.drawToNew("Ao", ar::rhi::Format::R8Unorm, {16u, 16u}).valid());
            REQUIRE(c3.failed());
            CHECK(c3.error()->message.find("ReadBuffer") != std::string::npos);
        }
        {
            RenderContext c4(graph, "SamplerIntoBuffer");
            auto d = c4.fullscreen(evalProg);
            d.bindDepth(&Eval::depthSlot, depth.current());
            d.bindTexture(&Eval::normalSlot, normal.current());
            d.bindSampler(&Eval::frameSlot, 1u);
            CHECK_FALSE(d.drawToNew("Ao", ar::rhi::Format::R8Unorm, {16u, 16u}).valid());
            REQUIRE(c4.failed());
            CHECK(c4.error()->message.find("Sampler") != std::string::npos);
        }
        {
            RenderContext c5(graph, "ScalarAsResource");
            auto d = c5.fullscreen(evalProg);
            d.bindDepth(&Eval::depthSlot, depth.current());
            d.bindTexture(&Eval::normalSlot, normal.current());
            d.bindBuffer(&Eval::frameSlot, cam.current());
            d.bindBuffer(&Eval::sliceCount, cam.current());
            CHECK_FALSE(d.drawToNew("Ao", ar::rhi::Format::R8Unorm, {16u, 16u}).valid());
            REQUIRE(c5.failed());
            CHECK(c5.error()->message.find("scalar") != std::string::npos);
        }
        const auto stats = graph.compile();
        REQUIRE(stats.has_value());
        CHECK(stats->totalPasses == 0u);
    }
    graph.clear();
    arena.reset();

    // 3. Untyped bindBuffer automatically enforces sizeof(gpu::FrameGpu) from ShaderPushContract.
    graph.reset(arena);
    {
        RenderContext ctx(graph, "ShortFrameGpu");
        auto depth = ctx.createTexture({"GBuffer.Depth", ar::rhi::Format::D32Sfloat, {16u, 16u}});
        auto normal =
            ctx.createTexture({"GBuffer.Normal", ar::rhi::Format::Rgba16Float, {16u, 16u}});
        const RgBuffer shortRg =
            graph.createBuffer("ShortFrame", RgBufferDesc{sizeof(ar::gpu::FrameGpu) - 16u});
        auto d = ctx.fullscreen(evalProg);
        d.bindDepth(&Eval::depthSlot, depth.current());
        d.bindTexture(&Eval::normalSlot, normal.current());
        d.bindBuffer(&Eval::frameSlot, ctx.buffer(shortRg)); // Untyped bindBuffer!
        CHECK_FALSE(d.drawToNew("Ao", ar::rhi::Format::R8Unorm, {16u, 16u}).valid());
        REQUIRE(ctx.failed());
        CHECK(ctx.error()->message.find("frameSlot") != std::string::npos);
        CHECK(
            ctx.error()->message.find(std::to_string(sizeof(ar::gpu::FrameGpu))) !=
            std::string::npos);
        const auto stats = graph.compile();
        REQUIRE(stats.has_value());
        CHECK(stats->totalPasses == 0u);
    }
    graph.clear();
    arena.reset();

    // 4. Variant extraRequired, wrong texture format, out-of-range mip, and sampler capacity
    //    overflow are all rejected cleanly.
    graph.reset(arena);
    {
        RenderContext setupCtx(graph, "FormatAndMip");
        auto depth =
            setupCtx.createTexture({"GBuffer.Depth", ar::rhi::Format::D32Sfloat, {16u, 16u}});
        auto normal =
            setupCtx.createTexture({"GBuffer.Normal", ar::rhi::Format::Rgba16Float, {16u, 16u}});
        auto wrongNormal =
            setupCtx.createTexture({"WrongNormal", ar::rhi::Format::Rgba8Unorm, {16u, 16u}});
        auto mipChain = setupCtx.createMipChain(
            {.name = "ViewDepth",
             .format = ar::rhi::Format::R32Float,
             .extent = {16u, 16u},
             .maxLevels = 2u});
        auto multiMipNormal = setupCtx.createMipChain(
            {.name = "MultiMipNormal",
             .format = ar::rhi::Format::Rgba16Float,
             .extent = {16u, 16u},
             .maxLevels = 3u});
        auto cam = setupCtx.createBuffer<ar::gpu::FrameGpu>("Frame", 1u);

        // 4a. AR_GTAO_DEPTH_MIPS variant requires mipDepthSlot.
        {
            RenderContext c(graph, "MissingVariantSlot");
            auto d = c.fullscreen(evalMipsProg);
            d.bindDepth(&Eval::depthSlot, depth.current());
            d.bindTexture(&Eval::normalSlot, normal.current());
            d.bindBuffer(&Eval::frameSlot, cam.current());
            CHECK_FALSE(d.drawToNew("Ao", ar::rhi::Format::R8Unorm, {16u, 16u}).valid());
            REQUIRE(c.failed());
            CHECK(c.error()->message.find("mipDepthSlot") != std::string::npos);
        }
        // 4b. Wrong normal format (Rgba8Unorm instead of contract Rgba16Float).
        {
            RenderContext c(graph, "WrongNormalFormat");
            auto d = c.fullscreen(evalProg);
            d.bindDepth(&Eval::depthSlot, depth.current());
            d.bindTexture(&Eval::normalSlot, wrongNormal.current());
            d.bindBuffer(&Eval::frameSlot, cam.current());
            CHECK_FALSE(d.drawToNew("Ao", ar::rhi::Format::R8Unorm, {16u, 16u}).valid());
            REQUIRE(c.failed());
            CHECK(c.error()->message.find("normalSlot") != std::string::npos);
        }
        // 4c. Out-of-bounds single mip slice (level 2 on 2-level chain).
        {
            RenderContext c(graph, "OutOfRangeMip");
            auto d = c.fullscreen(evalMipsProg);
            d.bindDepth(&Eval::depthSlot, depth.current());
            d.bindTexture(&Eval::normalSlot, normal.current());
            d.bindBuffer(&Eval::frameSlot, cam.current());
            d.bindTexture(&Eval::mipDepthSlot, TextureMip{mipChain.current(), 2u, true});
            CHECK_FALSE(d.drawToNew("Ao", ar::rhi::Format::R8Unorm, {16u, 16u}).valid());
            REQUIRE(c.failed());
            CHECK(c.error()->message.find("mip") != std::string::npos);
        }
        // 4d. Multi-mip texture bound to single-mip normalSlot.
        {
            RenderContext c(graph, "MultiMipNormal");
            auto d = c.fullscreen(evalProg);
            d.bindDepth(&Eval::depthSlot, depth.current());
            d.bindTexture(&Eval::normalSlot, multiMipNormal.current());
            d.bindBuffer(&Eval::frameSlot, cam.current());
            CHECK_FALSE(d.drawToNew("Ao", ar::rhi::Format::R8Unorm, {16u, 16u}).valid());
            REQUIRE(c.failed());
            CHECK(c.error()->message.find("normalSlot") != std::string::npos);
        }
        // 4e. Runtime sampler binding capacity overflow (> kMaxSamplerBindings == 4).
        {
            using OvPush = render_context_test::OverflowSamplerPush;
            FullscreenProgram<OvPush> ovProg{};
            REQUIRE_FALSE(ovProg.stage("ov.frag", ar::rhi::Format::R8Unorm).setupError.has_value());
            ovProg.pipeline = ar::rhi::PipelineHandle::make(13u, 1u);
            RenderContext c(graph, "SamplerCapOverflow");
            auto d = c.fullscreen(ovProg);
            d.bindSampler(&OvPush::s0, 1u);
            d.bindSampler(&OvPush::s1, 2u);
            d.bindSampler(&OvPush::s2, 3u);
            d.bindSampler(&OvPush::s3, 4u);
            d.bindSampler(&OvPush::s4, 5u);
            CHECK_FALSE(d.drawToNew("Ao", ar::rhi::Format::R8Unorm, {16u, 16u}).valid());
            REQUIRE(c.failed());
            CHECK(c.error()->message.find("capacity overflow") != std::string::npos);
        }
        const auto stats = graph.compile();
        REQUIRE(stats.has_value());
        CHECK(stats->totalPasses == 0u);
    }

    // 5. Stale handle from a previous graph generation is rejected after RenderGraph::reset().
    Texture staleDepth{};
    {
        RenderContext ctx(graph, "Gen1");
        staleDepth =
            ctx.createTexture({"StaleDepth", ar::rhi::Format::D32Sfloat, {16u, 16u}}).current();
    }
    graph.clear();
    arena.reset();
    graph.reset(arena);
    {
        RenderContext ctx(graph, "Gen2");
        auto normal =
            ctx.createTexture({"GBuffer.Normal", ar::rhi::Format::Rgba16Float, {16u, 16u}});
        auto cam = ctx.createBuffer<ar::gpu::FrameGpu>("Frame", 1u);
        auto d = ctx.fullscreen(evalProg);
        d.bindDepth(&Eval::depthSlot, staleDepth);
        d.bindTexture(&Eval::normalSlot, normal.current());
        d.bindBuffer(&Eval::frameSlot, cam.current());
        CHECK_FALSE(d.drawToNew("Ao", ar::rhi::Format::R8Unorm, {16u, 16u}).valid());
        REQUIRE(ctx.failed());
        const auto stats = graph.compile();
        REQUIRE(stats.has_value());
        CHECK(stats->totalPasses == 0u);
    }
    graph.clear();
    arena.reset();

    // 6. Disabled BindingTraceSession never captures or allocates a snapshot, and
    //    BindingTraceFrameSnapshot disambiguates same-name passes by variantLabel or occurrence.
    {
        BindingTraceSession trace{};
        CHECK_FALSE(trace.isEnabled());
        CHECK_FALSE(trace.isCapturingActiveFrame());
        trace.setNextFrameContext(42u, 0u);
        const auto tok = trace.beginExecution(ar::rhi::BindingBackend::DescriptorHeap14);
        CHECK(tok == 0u);
        CHECK_FALSE(trace.isCapturingActiveFrame());
        CHECK_FALSE(trace.latestSnapshot().has_value());

        BindingTraceFrameSnapshot multi{};
        BindingTracePassSnapshot p0{};
        p0.passName = "Shadow";
        p0.variantLabel = "SHADOW_OPAQUE";
        p0.bindings.push_back(
            BindingTraceEntry{.fieldName = "instancesSlot", .rgResourceName = "OpaqueInstances"});
        BindingTracePassSnapshot p1{};
        p1.passName = "Shadow";
        p1.variantLabel = "SHADOW_MASK";
        p1.bindings.push_back(
            BindingTraceEntry{.fieldName = "instancesSlot", .rgResourceName = "MaskInstances"});
        p1.bindings.push_back(
            BindingTraceEntry{.fieldName = "materialsSlot", .rgResourceName = "MaskMaterials"});
        multi.passes.push_back(std::move(p0));
        multi.passes.push_back(std::move(p1));

        CHECK(multi.countPasses("Shadow") == 2u);
        CHECK(multi.countPasses("Missing") == 0u);
        REQUIRE(multi.findPassAt("Shadow", 0u) != nullptr);
        CHECK(multi.findPassAt("Shadow", 0u)->variantLabel == "SHADOW_OPAQUE");
        REQUIRE(multi.findPassAt("Shadow", 1u) != nullptr);
        CHECK(multi.findPassAt("Shadow", 1u)->variantLabel == "SHADOW_MASK");
        CHECK(multi.findPassAt("Shadow", 2u) == nullptr);
        REQUIRE(multi.findPassByVariant("Shadow", "SHADOW_MASK") != nullptr);
        CHECK(multi.findPassByVariant("Shadow", "UNKNOWN") == nullptr);
        CHECK(multi.findBinding("Shadow", "materialsSlot") == nullptr);
        REQUIRE(multi.findBindingAt("Shadow", 1u, "materialsSlot") != nullptr);
        CHECK(
            multi.findBindingAt("Shadow", 1u, "materialsSlot")->rgResourceName == "MaskMaterials");
        REQUIRE(multi.findBindingByVariant("Shadow", "SHADOW_MASK", "materialsSlot") != nullptr);
        CHECK(
            multi.findBindingByVariant("Shadow", "SHADOW_MASK", "materialsSlot")->rgResourceName ==
            "MaskMaterials");
    }

    // 7. Compute writeBuffer / readWriteBuffer enforce contract elementBytes floor, full write
    //    range, integer overflow protection, and legal zero-capacity placeholder buffers.
    {
        using CsPush = render_context_test::ExplicitComputePush;
        ComputeProgram<CsPush> csProg{};
        REQUIRE_FALSE(csProg.stage("test.comp").setupError.has_value());
        csProg.pipeline = ar::rhi::PipelineHandle::make(21u, 1u);

        // 7a. Buffer smaller than contract struct size (sizeof(FrameGpu)) MUST be rejected even
        //     when elementCount == 0 (never weaken contract floor).
        graph.reset(arena);
        {
            RenderContext ctx(graph, "WriteTooSmall");
            auto inBuf = ctx.createBuffer<ar::gpu::FrameGpu>("In", 1u);
            const RgBuffer tinyOutRg = graph.createBuffer("TinyOut", RgBufferDesc{8u});
            auto tinyOut = ctx.createBuffer<std::uint64_t>("TinyOutTarget", 1u);
            static_cast<void>(tinyOutRg);
            auto cnt = ctx.createBuffer<CullCounts>("Counts", 1u);
            auto cs = ctx.compute(csProg);
            cs.bindBuffer(&CsPush::inSlot, inBuf.current());
            cs.writeBuffer(&CsPush::outSlot, tinyOut.overwrite(), 0u);
            cs.readWriteBuffer(&CsPush::countSlot, cnt.readWrite(), 1u);
            cs.dispatchThreads(1u, 1u, 1u);
            REQUIRE(ctx.failed());
            CHECK(
                ctx.error()->message.find(std::to_string(sizeof(ar::gpu::FrameGpu))) !=
                std::string::npos);
        }
        graph.clear();
        arena.reset();

        // 7b. Exceeding buffer element capacity MUST be rejected.
        graph.reset(arena);
        {
            RenderContext ctx(graph, "WriteExceedsCap");
            auto inBuf = ctx.createBuffer<ar::gpu::FrameGpu>("In", 1u);
            auto outBuf = ctx.createBuffer<ar::gpu::FrameGpu>("Out2", 2u);
            auto cnt = ctx.createBuffer<CullCounts>("Counts", 1u);
            auto cs = ctx.compute(csProg);
            cs.bindBuffer(&CsPush::inSlot, inBuf.current());
            cs.writeBuffer(&CsPush::outSlot, outBuf.overwrite(), 3u);
            cs.readWriteBuffer(&CsPush::countSlot, cnt.readWrite(), 1u);
            cs.dispatchThreads(1u, 1u, 1u);
            REQUIRE(ctx.failed());
            CHECK(
                ctx.error()->message.find(std::to_string(3u * sizeof(ar::gpu::FrameGpu))) !=
                std::string::npos);
        }
        graph.clear();
        arena.reset();

        // 7c. Integer overflow in elementCount * elementBytes MUST be rejected.
        graph.reset(arena);
        {
            RenderContext ctx(graph, "WriteOverflow");
            auto inBuf = ctx.createBuffer<ar::gpu::FrameGpu>("In", 1u);
            auto outBuf = ctx.createBuffer<ar::gpu::FrameGpu>("Out", 1u);
            auto cnt = ctx.createBuffer<CullCounts>("Counts", 1u);
            auto cs = ctx.compute(csProg);
            cs.bindBuffer(&CsPush::inSlot, inBuf.current());
            cs.writeBuffer(
                &CsPush::outSlot, outBuf.overwrite(), (std::numeric_limits<std::uint64_t>::max)());
            cs.readWriteBuffer(&CsPush::countSlot, cnt.readWrite(), 1u);
            cs.dispatchThreads(1u, 1u, 1u);
            REQUIRE(ctx.failed());
            CHECK(ctx.error()->message.find("overflow") != std::string::npos);
        }
        graph.clear();
        arena.reset();

        // 7d. Typed writeBuffer<WrongType> mismatching contract elementBytes MUST be rejected.
        graph.reset(arena);
        {
            RenderContext ctx(graph, "WriteWrongType");
            auto inBuf = ctx.createBuffer<ar::gpu::FrameGpu>("In", 1u);
            auto outBuf = ctx.createBuffer<ar::gpu::FrameGpu>("Out", 1u);
            auto cnt = ctx.createBuffer<CullCounts>("Counts", 1u);
            auto cs = ctx.compute(csProg);
            cs.bindBuffer(&CsPush::inSlot, inBuf.current());
            cs.writeBuffer<std::uint32_t>(&CsPush::outSlot, outBuf.overwrite(), 1u);
            cs.readWriteBuffer(&CsPush::countSlot, cnt.readWrite(), 1u);
            cs.dispatchThreads(1u, 1u, 1u);
            REQUIRE(ctx.failed());
            CHECK(ctx.error()->message.find("element size") != std::string::npos);
        }
        graph.clear();
        arena.reset();

        // 7e. Legal zero-capacity placeholder buffer (e.g. GpuCullPass commandCapacity == 0)
        // passes.
        graph.reset(arena);
        {
            RenderContext ctx(graph, "WriteZeroCapOk");
            auto inBuf = ctx.createBuffer<ar::gpu::FrameGpu>("In", 1u);
            auto outBuf = ctx.createBuffer<ar::gpu::FrameGpu>("OutZero", 0u);
            auto cnt = ctx.createBuffer<CullCounts>("Counts", 1u);
            CHECK(outBuf.bytes() == sizeof(ar::gpu::FrameGpu));
            auto cs = ctx.compute(csProg);
            cs.bindBuffer(&CsPush::inSlot, inBuf.current());
            cs.writeBuffer(&CsPush::outSlot, outBuf.overwrite(), 0u);
            cs.readWriteBuffer(&CsPush::countSlot, cnt.readWrite(), 1u);
            cs.dispatchThreads(0u, 1u, 1u);
            REQUIRE_FALSE(ctx.failed());
        }
        graph.clear();
        arena.reset();
    }

    // 8. SurfaceInput validation seal cannot be forged and invalidates on metadata tampering even
    //    when underlying RgTexture/RgBuffer handles remain identical.
    {
        static_assert(!std::is_aggregate_v<SurfaceInput>);
        static_assert(
            !std::is_constructible_v<SurfaceInput, Texture, Texture, Buffer, RgGraphIdentity>);
        graph.reset(arena);
        RenderContext ctx(graph, "SurfaceSeal");
        auto depth = ctx.createTexture({"GBuffer.Depth", ar::rhi::Format::D32Sfloat, {16u, 16u}});
        auto normal =
            ctx.createTexture({"GBuffer.Normal", ar::rhi::Format::Rgba16Float, {16u, 16u}});
        auto cam = ctx.createBuffer<ar::gpu::FrameGpu>("Frame", 1u);

        auto raw = SurfaceInput::fromHandles(
            depth.current().rg(), normal.current().rg(), cam.current().rg());
        CHECK_FALSE(raw.validatedFor(graph));

        auto validated = validateSurfaceInput(graph, "SurfaceSeal", raw);
        REQUIRE(validated.has_value());
        CHECK(validated->validatedFor(graph));

        // Same handle, tampered texture descriptor format -> seal must invalidate.
        auto tamperedDesc = *validated;
        RgTextureDesc fakeDesc = validated->depth.desc();
        fakeDesc.format = ar::rhi::Format::Rgba8Unorm;
        tamperedDesc.depth = Texture{validated->depth.rg(), fakeDesc};
        CHECK_FALSE(tamperedDesc.validatedFor(graph));

        // Same handle, tampered camera byte size -> seal must invalidate.
        auto tamperedBytes = *validated;
        tamperedBytes.camera = Buffer{validated->camera.rg(), 4u};
        CHECK_FALSE(tamperedBytes.validatedFor(graph));

        // Re-validating tampered metadata refreshes true descriptors from the graph.
        auto revalidated = validateSurfaceInput(graph, "SurfaceSeal", tamperedBytes);
        REQUIRE(revalidated.has_value());
        CHECK(revalidated->validatedFor(graph));
        CHECK(revalidated->camera.bytes() == sizeof(ar::gpu::FrameGpu));
        graph.clear();
        arena.reset();
    }

    // 9. Temporary dynamic strings passed to stage/label/bind are owned or arena-interned and
    //    never dangle after the caller's std::string is destroyed.
    {
        using FsPush = render_context_test::ExplicitFullscreenPush;
        FullscreenProgram<FsPush> dynProg{};
        {
            std::string tmpShader = "dynamic_shader.frag";
            std::string tmpLabel = "DynamicProg";
            std::string tmpVariant = "DYNAMIC_VARIANT";
            auto st = dynProg.stage(
                tmpShader,
                ar::rhi::Format::R8Unorm,
                {.label = tmpLabel, .variantLabel = tmpVariant});
            REQUIRE_FALSE(st.setupError.has_value());
            tmpShader.assign(tmpShader.size(), 'X');
            tmpLabel.assign(tmpLabel.size(), 'Y');
            tmpVariant.assign(tmpVariant.size(), 'Z');
        }
        CHECK(dynProg.shaderId == "dynamic_shader.frag");
        CHECK(dynProg.labelPrefix == "DynamicProg");
        CHECK(dynProg.variantLabel == "DYNAMIC_VARIANT");
        dynProg.pipeline = ar::rhi::PipelineHandle::make(22u, 1u);

        graph.reset(arena);
        {
            RgTextureDesc srcDesc{};
            srcDesc.format = ar::rhi::Format::Rgba16Float;
            srcDesc.width = 8u;
            srcDesc.height = 8u;
            const ar::rhi::SubresourceStateSpan srcInit{
                ar::rhi::SubresourceRange{ar::rhi::ImageAspect::Color, 0u, 1u, 0u, 1u},
                ar::rhi::SubresourceState{ar::rhi::ImageLayout::ShaderReadOnly}};
            const auto srcRg = graph.importTexture(
                "Src", srcDesc, ar::rhi::ImageHandle::make(1u, 1u), std::span{&srcInit, 1u});
            const auto camRg = graph.importBuffer(
                "Cam",
                RgBufferDesc{sizeof(ar::gpu::FrameGpu)},
                ar::rhi::BufferHandle::make(1u, 1u));
            RenderContext ctx(graph, "DynamicStrings");
            auto draw = ctx.fullscreen(dynProg);
            {
                std::string tmpPass = "TransientPassLabel";
                std::string tmpAlias = "transient_source_alias";
                draw.label(tmpPass);
                draw.bindTexture(&FsPush::sourceSlot, ctx.texture(srcRg), std::nullopt, tmpAlias);
                draw.bindBuffer(&FsPush::bufferSlot, ctx.buffer(camRg));
                tmpPass.assign(tmpPass.size(), '#');
                tmpAlias.assign(tmpAlias.size(), '$');
            }
            auto out = draw.drawToNew("Out", ar::rhi::Format::R8Unorm, {8u, 8u});
            REQUIRE(out.valid());
            REQUIRE_FALSE(ctx.failed());
            const auto compiled = graph.compile();
            REQUIRE(compiled.has_value());
            CHECK(compiled->totalPasses == 1u);
        }
        graph.clear();
        arena.reset();
    }
}

TEST_CASE(
    "GTAO Compute depth partition covers every mip texel exactly once and enforces storage "
    "texture write contracts",
    "[render-gbuffer-input-validation]") {
    using namespace ar::render;
    using ComputePush = ar::gpu::RenderGtaoDepthComputePushParams;

    // 1. Workgroup partition across odd and tall extents (1..5 mip levels):
    //    every texel at every mip is covered exactly once, within provable shared-memory bounds.
    constexpr std::array<std::uint32_t, 5> kMaxSpanPerLevel{31u, 15u, 7u, 3u, 1u};
    constexpr std::array<ar::rhi::Extent2D, 11> kExtents{{
        {1u, 1u},
        {1u, 7u},
        {7u, 1u},
        {2u, 2u},
        {17u, 9u},
        {31u, 31u},
        {32u, 32u},
        {33u, 17u},
        {65u, 37u},
        {64u, 1080u},
        {1920u, 1080u},
    }};

    for (const auto extent : kExtents) {
        const std::uint32_t levels = mipChainLevels(extent, 5u);
        REQUIRE(levels >= 1u);
        REQUIRE(levels <= 5u);
        const auto groups = computeGtaoDepthDispatchGroups(extent, levels);
        const std::uint32_t lastLevel = levels - 1u;
        CHECK(groups.width == (std::max)(1u, extent.width >> lastLevel));
        CHECK(groups.height == (std::max)(1u, extent.height >> lastLevel));

        std::array<std::vector<std::uint32_t>, 5> coverage{};
        for (std::uint32_t k = 0u; k < levels; ++k) {
            const std::uint32_t w = (std::max)(1u, extent.width >> k);
            const std::uint32_t h = (std::max)(1u, extent.height >> k);
            coverage[k].assign(std::size_t{w} * std::size_t{h}, 0u);
        }

        for (std::uint32_t gy = 0u; gy < groups.height; ++gy) {
            for (std::uint32_t gx = 0u; gx < groups.width; ++gx) {
                const auto part = computeGtaoDepthWorkgroupPartition(extent, levels, gx, gy);
                REQUIRE(part.levelCount == levels);
                for (std::uint32_t k = 0u; k < levels; ++k) {
                    const auto s = part.slices[k];
                    const auto lvlExt = part.extents[k];
                    REQUIRE(s.beginX < s.endX);
                    REQUIRE(s.beginY < s.endY);
                    REQUIRE(s.endX <= lvlExt.width);
                    REQUIRE(s.endY <= lvlExt.height);
                    const std::uint32_t spanX = s.endX - s.beginX;
                    const std::uint32_t spanY = s.endY - s.beginY;
                    const std::uint32_t maxSpan = kMaxSpanPerLevel[k];
                    CHECK(spanX <= maxSpan);
                    CHECK(spanY <= maxSpan);
                    // Only run dense per-texel counting for reasonably sized extents to stay fast.
                    if (extent.width <= 128u && extent.height <= 128u) {
                        for (std::uint32_t y = s.beginY; y < s.endY; ++y) {
                            for (std::uint32_t x = s.beginX; x < s.endX; ++x) {
                                ++coverage[k][std::size_t{y} * lvlExt.width + x];
                            }
                        }
                    }
                }
            }
        }

        if (extent.width <= 128u && extent.height <= 128u) {
            for (std::uint32_t k = 0u; k < levels; ++k) {
                for (std::uint32_t count : coverage[k]) {
                    REQUIRE(count == 1u);
                }
            }
        }
    }

    // 2. Settings validation accepts Raster & Compute and rejects out-of-range enum values.
    {
        GtaoSettings s{};
        CHECK(s.depthBackend == GtaoDepthBackend::Raster);
        CHECK(s.valid());
        s.depthBackend = GtaoDepthBackend::Compute;
        CHECK(s.valid());
        s.depthBackend = static_cast<GtaoDepthBackend>(2u);
        CHECK_FALSE(s.valid());
    }

    // 3. Unprepared GtaoDepthPass rejects explicit Compute request without silent fallback.
    ar::core::FrameLinearArena arena(256u * 1024u);
    RenderGraph graph;
    {
        graph.reset(arena);
        auto depth = graph.createTexture(
            "Depth",
            RgTextureDesc{
                .type = ar::rhi::ImageType::Image2D,
                .format = ar::rhi::Format::D32Sfloat,
                .width = 16u,
                .height = 16u,
            });
        auto cam = graph.createBuffer("Cam", RgBufferDesc{sizeof(ar::gpu::FrameGpu)});
        GtaoDepthPass unprepared{};
        CHECK_FALSE(unprepared.computeSupport().supported);
        auto res = unprepared.addToGraph(graph, depth, cam, 1.0F, 0.5F, GtaoDepthBackend::Compute);
        REQUIRE_FALSE(res.has_value());
        CHECK(res.error().category == ar::core::ErrorCategory::InvalidState);
        graph.clear();
        arena.reset();
    }

    // 4. ComputeDispatch storage texture write contract: multi-mip chain compiles into 1 pass,
    //    and overlap / format / missing-required / stale-handle errors leave cursor untouched.
    ComputeProgram<ComputePush> csProg{};
    auto stage = csProg.stage("render_gtao_depth.comp");
    REQUIRE_FALSE(stage.setupError.has_value());
    csProg.pipeline = ar::rhi::PipelineHandle::make(33u, 1u);

    auto makeValidInputs = [&](RenderContext& ctx, ar::rhi::Extent2D ext) {
        RgTextureDesc depthDesc{};
        depthDesc.format = ar::rhi::Format::D32Sfloat;
        depthDesc.width = ext.width;
        depthDesc.height = ext.height;
        const ar::rhi::SubresourceStateSpan depthInit{
            ar::rhi::SubresourceRange{ar::rhi::ImageAspect::Depth, 0u, 1u, 0u, 1u},
            ar::rhi::SubresourceState{ar::rhi::ImageLayout::ShaderReadOnly}};
        const auto depthRg = graph.importTexture(
            "Depth", depthDesc, ar::rhi::ImageHandle::make(10u, 1u), std::span{&depthInit, 1u});
        const auto camRg = graph.importBuffer(
            "Cam", RgBufferDesc{sizeof(ar::gpu::FrameGpu)}, ar::rhi::BufferHandle::make(11u, 1u));
        auto chain = ctx.createMipChain({
            .name = "Gtao.ViewDepth",
            .format = ar::rhi::Format::R32Float,
            .extent = ext,
            .maxLevels = 5u,
        });
        return std::tuple{ctx.texture(depthRg), ctx.buffer(camRg), std::move(chain)};
    };

    // 4a. Valid 5-level storage write compiles into exactly 1 Compute pass and advances cursor.
    {
        graph.reset(arena);
        RenderContext ctx(graph, "GtaoDepthComputeValid");
        auto [depth, cam, chain] = makeValidInputs(ctx, {33u, 17u});
        REQUIRE(chain.levels() == 5u);
        const auto verBefore = chain.current().rg().version;
        auto dispatch = ctx.compute(csProg);
        dispatch.bindDepth(&ComputePush::depthSlot, depth);
        dispatch.bindBuffer(&ComputePush::frameSlot, cam);
        dispatch.writeStorageTexture(&ComputePush::outMip0Slot, chain.overwriteMip(0u));
        dispatch.writeStorageTexture(&ComputePush::outMip1Slot, chain.overwriteMip(1u));
        dispatch.writeStorageTexture(&ComputePush::outMip2Slot, chain.overwriteMip(2u));
        dispatch.writeStorageTexture(&ComputePush::outMip3Slot, chain.overwriteMip(3u));
        dispatch.writeStorageTexture(&ComputePush::outMip4Slot, chain.overwriteMip(4u));
        dispatch.dispatchGroups(2u, 1u, 1u);
        REQUIRE_FALSE(ctx.failed());
        CHECK(chain.current().rg().version > verBefore);
        const auto compiled = graph.compile();
        if (!compiled.has_value()) {
            INFO(compiled.error().message);
        }
        REQUIRE(compiled.has_value());
        CHECK(compiled->totalPasses == 1u);
        graph.clear();
        arena.reset();
    }

    // 4b. Duplicate write to the same mip is rejected without mutating cursor or graph error.
    {
        graph.reset(arena);
        RenderContext ctx(graph, "GtaoDepthComputeOverlapMip");
        auto [depth, cam, chain] = makeValidInputs(ctx, {17u, 9u});
        const auto verBefore = chain.current().rg().version;
        auto dispatch = ctx.compute(csProg);
        dispatch.bindDepth(&ComputePush::depthSlot, depth);
        dispatch.bindBuffer(&ComputePush::frameSlot, cam);
        dispatch.writeStorageTexture(&ComputePush::outMip0Slot, chain.overwriteMip(0u));
        dispatch.writeStorageTexture(&ComputePush::outMip1Slot, chain.overwriteMip(1u));
        dispatch.writeStorageTexture(&ComputePush::outMip2Slot, chain.overwriteMip(1u));
        dispatch.dispatchGroups(1u, 1u, 1u);
        REQUIRE(ctx.failed());
        CHECK(ctx.error()->category == ar::core::ErrorCategory::InvalidArguments);
        CHECK(chain.current().rg().version == verBefore);
        CHECK_FALSE(graph.hasSetupError());
        graph.clear();
        arena.reset();
    }

    // 4c. Missing required outMip0Slot is rejected with field diagnostic.
    {
        graph.reset(arena);
        RenderContext ctx(graph, "GtaoDepthComputeMissingMip0");
        auto [depth, cam, chain] = makeValidInputs(ctx, {17u, 9u});
        const auto verBefore = chain.current().rg().version;
        auto dispatch = ctx.compute(csProg);
        dispatch.bindDepth(&ComputePush::depthSlot, depth);
        dispatch.bindBuffer(&ComputePush::frameSlot, cam);
        dispatch.writeStorageTexture(&ComputePush::outMip1Slot, chain.overwriteMip(1u));
        dispatch.dispatchGroups(1u, 1u, 1u);
        REQUIRE(ctx.failed());
        CHECK(ctx.error()->message.find("outMip0Slot") != std::string::npos);
        CHECK(ctx.error()->message.find("unbound") != std::string::npos);
        CHECK(chain.current().rg().version == verBefore);
        graph.clear();
        arena.reset();
    }

    // 4d. Format mismatch and depth format as storage target are rejected.
    {
        graph.reset(arena);
        RenderContext ctx(graph, "GtaoDepthComputeBadFormat");
        auto [depth, cam, chain] = makeValidInputs(ctx, {16u, 16u});
        auto wrongFmt = ctx.createTexture({"WrongFmt", ar::rhi::Format::Rgba8Unorm, {16u, 16u}});
        const auto verBefore = wrongFmt.current().rg().version;
        auto dispatch = ctx.compute(csProg);
        dispatch.bindDepth(&ComputePush::depthSlot, depth);
        dispatch.bindBuffer(&ComputePush::frameSlot, cam);
        dispatch.writeStorageTexture(&ComputePush::outMip0Slot, wrongFmt.overwrite());
        dispatch.dispatchGroups(1u, 1u, 1u);
        REQUIRE(ctx.failed());
        CHECK(ctx.error()->category == ar::core::ErrorCategory::InvalidArguments);
        CHECK(wrongFmt.current().rg().version == verBefore);
        graph.clear();
        arena.reset();
    }

    // 4e. Depth texture passed as storage write target is rejected.
    {
        graph.reset(arena);
        RenderContext ctx(graph, "GtaoDepthComputeDepthAsStorage");
        auto [depth, cam, chain] = makeValidInputs(ctx, {16u, 16u});
        auto depthTarget =
            ctx.createTexture({"DepthTarget", ar::rhi::Format::D32Sfloat, {16u, 16u}});
        auto dispatch = ctx.compute(csProg);
        dispatch.bindDepth(&ComputePush::depthSlot, depth);
        dispatch.bindBuffer(&ComputePush::frameSlot, cam);
        dispatch.writeStorageTexture(&ComputePush::outMip0Slot, depthTarget.overwrite());
        dispatch.dispatchGroups(1u, 1u, 1u);
        REQUIRE(ctx.failed());
        CHECK(ctx.error()->category == ar::core::ErrorCategory::InvalidArguments);
        graph.clear();
        arena.reset();
    }
}
