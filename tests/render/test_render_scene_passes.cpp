#include <array>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <type_traits>
#include <catch2/catch_test_macros.hpp>
#include "FrameGpu.h"
#include "passes/atmosphere/SkyboxPass.h"
#include "passes/common/MipChainPass.h"
#include "passes/common/PassInputContracts.h"
#include "passes/common/RasterViewport.h"
#include "passes/geometry/CpuCullReference.h"
#include "passes/geometry/GBufferPass.h"
#include "passes/geometry/GeometryDrawPlan.h"
#include "passes/lighting/DeferredLightingPass.h"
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
