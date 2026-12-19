#include "RenderGraphTestSupport.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string_view>
#include <type_traits>
#include <vector>

#include "LightGpu.h"
#include "render/presentation/PresentationSpec.h"
#include "MaterialGpu.h"
#include "render/scene/StaticSceneDrawData.h"
#include "passes/geometry/CpuCullReference.h"
#include "passes/transparency/OitPasses.h"
#include "passes/transparency/TransparentForwardPass.h"
#include "passes/transparency/TransparentSorting.h"
#include "render/RenderPipeline.h"
#include "render/Renderer.h"
#include "render/RenderWorld.h"
#include "RenderTestHooks.h"
#include "assets/StaticAssetCache.h"
#include "core/Memory.h"
#include "core/Uuid.h"
#include "render/graph/PassContext.h"
#include "render/graph/RenderGraph.h"
#include "rhi/Buffer.h"
#include "rhi/CommandContext.h"
#include "rhi/Image.h"
#include "rhi/Pipeline.h"
#include "rhi/Sampler.h"
#include "rhi/Shader.h"
#include "passes/common/FrameBlackboard.h"

TEST_CASE(
    "TransparentForwardPass preserves read-only depth via StoreOp::None, blends strictly "
    "far-to-near across PSO variants and camera flips, handles shadow/local lights/mirroring, "
    "pure-transparent scenes, zero-visible skip, and Set/Heap parity",
    "[render-transparent-forward-parity]") {
    constexpr std::uint32_t kSize = 64u;
    constexpr std::uint64_t kHdrBytes = std::uint64_t{kSize} * kSize * 8u;
    constexpr std::uint64_t kDepthBytes = std::uint64_t{kSize} * kSize * 4u;
    constexpr std::uint64_t kReadbackBytes = kHdrBytes + kDepthBytes;
    constexpr float kPi = 3.14159265358979323846F;

    auto makeRectMesh = [](float xMin,
                           float xMax,
                           float yMin,
                           float yMax,
                           float z,
                           std::array<float, 4> baseColor,
                           std::array<float, 3> emissive,
                           ar::assets::AlphaMode alphaMode,
                           bool doubleSided) {
        auto mesh = std::make_shared<ar::assets::StaticMesh>();
        mesh->vertices = {
            {{xMin, yMin, z}, {0.F, 0.F}},
            {{xMax, yMin, z}, {1.F, 0.F}},
            {{xMax, yMax, z}, {1.F, 1.F}},
            {{xMin, yMax, z}, {0.F, 1.F}}};
        mesh->indices = {0u, 1u, 2u, 0u, 2u, 3u};
        mesh->normals = {{0.F, 0.F, -1.F}, {0.F, 0.F, -1.F}, {0.F, 0.F, -1.F}, {0.F, 0.F, -1.F}};
        mesh->width = 1u;
        mesh->height = 1u;
        mesh->rgba = {255u, 255u, 255u, 255u};
        mesh->material.baseColorFactor = baseColor;
        mesh->material.emissiveFactor = emissive;
        mesh->material.metallicFactor = 0.F;
        mesh->material.roughnessFactor = 1.F;
        mesh->material.alphaMode = alphaMode;
        mesh->material.doubleSided = doubleSided;
        return mesh;
    };

    auto makeDraw = [](std::uint64_t id,
                       const glm::mat4& model,
                       std::shared_ptr<const ar::assets::StaticMesh> mesh,
                       bool castShadows,
                       std::uint32_t materialId) {
        render::StaticDraw d{};
        d.objectId = id;
        std::memcpy(d.modelMatrix.data(), &model, 64u);
        d.mesh = std::move(mesh);
        d.castShadows = castShadows;
        d.materialId = materialId;
        return d;
    };

    auto evalDiffuseDirectBrdf = [](const glm::vec3& worldPos,
                                    const glm::vec3& N,
                                    const glm::vec3& L,
                                    const glm::vec3& rad) -> glm::vec3 {
        const float nl = glm::dot(N, L);
        if (nl <= 0.F) {
            return glm::vec3(0.F);
        }
        const glm::vec3 V = glm::normalize(-worldPos);
        const float nv = std::max(glm::dot(N, V), 1.0e-4F);
        const glm::vec3 hSum = V + L;
        const float h2 = glm::dot(hSum, hSum);
        const glm::vec3 H = h2 > 1.0e-8F ? (hSum / std::sqrt(h2)) : N;
        const float nh = std::clamp(glm::dot(N, H), 0.F, 1.F);
        const float vh = std::clamp(glm::dot(V, H), 0.F, 1.F);
        const float d = (1.F - nh * nh) + nh * nh;
        const float D = 1.F / (kPi * d * d);
        const float G = (2.F * nl / (nl + 1.F)) * (2.F * nv / (nv + 1.F));
        const glm::vec3 f0(0.04F);
        const glm::vec3 F = f0 + (glm::vec3(1.F) - f0) * std::pow(1.F - vh, 5.F);
        const glm::vec3 diff = (glm::vec3(1.F) - F) / kPi;
        const glm::vec3 spec = D * G * F / std::max(4.F * nl * nv, 1.0e-5F);
        return rad * nl * (diff + spec);
    };

    std::vector<std::vector<std::byte>> heapCaptures;
    for (auto backend :
         {rhi::BindingBackendPreference::Auto, rhi::BindingBackendPreference::DescriptorSet13}) {
        auto h = RgGpuHarness::open(
            backend == rhi::BindingBackendPreference::Auto ? "transparent-fwd-heap"
                                                           : "transparent-fwd-set",
            backend);
        auto& dev = *h.device;
        auto renderer = render::Renderer::create(dev, fs::path(AR_TEST_SHADER_DIR));
        REQUIRE(renderer);
        REQUIRE((*renderer)->prepareOutput(rhi::Format::Rgba8Unorm));

        rhi::ImageDesc outDesc{};
        outDesc.width = kSize;
        outDesc.height = kSize;
        outDesc.format = rhi::Format::Rgba8Unorm;
        outDesc.usage = rhi::ImageUsage::ColorAttachment | rhi::ImageUsage::TransferSrc;
        outDesc.debugName = "TransparentFwdOut";
        auto outputImage = dev.images().create(outDesc);
        REQUIRE(outputImage);

        auto lightBuf = dev.buffers().create(
            {sizeof(gpu::LightGpu), rhi::BufferUsage::StorageBuffer, rhi::MemoryDomain::CpuToGpu});
        REQUIRE(lightBuf);
        auto rb = dev.buffers().create(
            {kReadbackBytes, rhi::BufferUsage::TransferDst, rhi::MemoryDomain::GpuToCpu});
        REQUIRE(rb);

        struct PassRunResult {
            std::vector<std::byte> bytes;
            render::RenderPipelineOutputs out{};
            render::TransparentSortResult sorted{};
        };

        auto runScene = [&](render::RenderWorld& world,
                            const render::CameraData& cam,
                            float dirIntensity,
                            bool enableShadows,
                            bool useGpuCull) -> PassRunResult {
            glm::mat4 shadowViewProj{1.F};
            shadowViewProj[2][2] = 0.5F;
            shadowViewProj[3][2] = 0.5F;

            gpu::LightGpu dirLight{};
            dirLight.directionAndIntensity = {0.F, 0.F, -1.F, dirIntensity};
            dirLight.colorAndShadowBias = {1.F, 1.F, 1.F, 0.F};
            dirLight.lightViewProj = shadowViewProj;
            dirLight.envParams = {0.F, 0.F, 0.F, 1.F};
            REQUIRE(dev.buffers().write(*lightBuf, 0u, std::as_bytes(std::span{&dirLight, 1u})));

            REQUIRE((*renderer)->prepareFrame());
            const auto slot = dev.frameClock().currentFrameSlot();
            auto done = dev.queues().refreshCompletedValues();
            REQUIRE(done);
            auto worldFrame = world.prepareFrame(slot, {}, *done);
            REQUIRE(worldFrame);

            std::vector<render::SceneDrawCommand> mainDraws, shadowDraws;
            if (!useGpuCull) {
                mainDraws =
                    render::cpuCullReference(world.instances(false), cam.viewProj, 16u).commands;
                shadowDraws =
                    render::cpuCullReference(world.instances(true), shadowViewProj, 16u).commands;
            }
            auto sorted = render::cullAndSortTransparentDraws(
                world.transparentInstances(),
                world.transparentObjectIds(),
                world.materials(),
                cam.view,
                cam.viewProj,
                true);

            auto& graph = (*renderer)->graph();
            const render::RgBufferSyncState host{
                rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite};
            const render::RgBufferSyncState ready{
                rhi::PipelineStage::AllCommands, rhi::AccessFlags::MemoryRead};
            auto geom = worldFrame->import(graph, dev, mainDraws, shadowDraws, 16u);

            render::RenderPipelineInputs pipeInputs{};
            pipeInputs.geometry = geom.main;
            pipeInputs.light = graph.importBuffer("DirLight", dev.buffers(), *lightBuf, host);
            if (worldFrame->localLightCount > 0u && worldFrame->localLights.valid()) {
                pipeInputs.localLights = graph.importBuffer(
                    "LocalLightsGpu", dev.buffers(), worldFrame->localLights, ready);
                pipeInputs.localLightCount = worldFrame->localLightCount;
            }
            if (enableShadows) {
                pipeInputs.shadowCasters = geom.casters;
                pipeInputs.shadowView.resolution = kSize;
                pipeInputs.shadowView.depthBias = 0.002F;
                pipeInputs.shadowView.pcfRadiusTexels = 0.F;
                std::memcpy(pipeInputs.shadowView.lightViewProj.data(), &shadowViewProj, 64u);
            }
            render::ViewDesc view{};
            view.camera = cam;
            view.renderExtent = {kSize, kSize};
            view.output.extent = {kSize, kSize};
            view.output.format = rhi::Format::Rgba8Unorm;
            view.output.isSrgbFormat = false;
            view.output.image = *outputImage;
            view.output.finalLayout = rhi::ImageLayout::TransferSrc;
            view.config.enableGpuCull = useGpuCull;
            view.config.enableShadows = enableShadows;
            view.config.enableIbl = false;
            view.config.enableSkybox = false;
            view.config.enableOverlay = false;
            view.config.postProcess.bloom.enabled = false;
            view.config.postProcess.fxaa.enabled = false;

            std::expected<render::RenderPipelineOutputs, core::Error> out = std::unexpected(
                core::Error{core::ErrorCategory::InternalError, core::ErrorStage::Validation, ""});
            if (worldFrame->transparentCount > 0u) {
                std::vector<render::TransparentDraw> ephemeralDraws = sorted.draws;
                pipeInputs.transparentGeometry = geom.transparent;
                pipeInputs.transparentDraws = ephemeralDraws;
                out = (*renderer)->renderView(view, pipeInputs);
                // Mutate and destroy caller's vector right after renderView() before endFrame()
                // to verify TransparentForwardPass froze the sorted draw commands into the graph.
                for (auto& d : ephemeralDraws) {
                    d.command = render::SceneDrawCommand{999u, 99u, 999u, 99, 99u};
                    d.pipeline = render::TransparentPipelineKind::DoubleSided;
                }
                ephemeralDraws.clear();
                ephemeralDraws.shrink_to_fit();
                pipeInputs.transparentDraws = {};
            } else {
                out = (*renderer)->renderView(view, pipeInputs);
            }
            INFO((out ? "rendered" : out.error().message));
            REQUIRE(out);

            // Post-transparent readback of BOTH HDR color and GBuffer depth (verifies StoreOp::None
            // preserves exact depth pixels after TransparentForwardPass readDepthAttachment!).
            auto readbackBuf = graph.importBuffer(
                "TransFwdReadback",
                dev.buffers(),
                *rb,
                {},
                render::RgBufferSyncState{rhi::PipelineStage::Host, rhi::AccessFlags::HostRead});
            struct Copy {
                render::RgTransferTexture hdr;
                render::RgTransferTexture depth;
                render::RgTransferBuffer dst;
            };
            graph.addTransferPass<Copy>(
                "TransFwdReadbackPass",
                [&](render::TransferPassBuilder& b, Copy& d) {
                    d.hdr = b.readTexture(out->hdr);
                    d.depth = b.readTexture(out->gbuffer.depth);
                    d.dst = b.writeBuffer(readbackBuf).token;
                },
                [=](render::TransferContext& ctx, const Copy& d) {
                    const rhi::BufferImageCopyRegion rHdr{
                        0u,
                        0u,
                        0u,
                        rhi::ImageAspect::Color,
                        0u,
                        0u,
                        1u,
                        {0, 0, 0},
                        {kSize, kSize, 1u}};
                    const rhi::BufferImageCopyRegion rDepth{
                        kHdrBytes,
                        0u,
                        0u,
                        rhi::ImageAspect::Depth,
                        0u,
                        0u,
                        1u,
                        {0, 0, 0},
                        {kSize, kSize, 1u}};
                    ctx.copyImageToBuffer(d.hdr, d.dst, std::span{&rHdr, 1u});
                    ctx.copyImageToBuffer(d.depth, d.dst, std::span{&rDepth, 1u});
                });

            std::vector<rhi::QueueWait> waits;
            if (worldFrame->ready.valid()) {
                waits.push_back({worldFrame->ready, rhi::PipelineStage::AllCommands});
            }
            auto sp = (*renderer)->endFrame(nullptr, waits);
            REQUIRE(sp);
            world.onSubmitted(*sp);
            REQUIRE(dev.queues().wait(*sp));
            REQUIRE(dev.buffers().invalidate(*rb));
            std::vector<std::byte> bytes(kReadbackBytes);
            REQUIRE(dev.buffers().read(*rb, 0u, bytes));
            return PassRunResult{std::move(bytes), *out, std::move(sorted)};
        };

        auto sampleHdr =
            [](const std::vector<std::byte>& bytes, std::uint32_t x, std::uint32_t y) -> glm::vec3 {
            glm::vec3 rgb(0.F);
            const std::size_t base = (std::size_t{y} * kSize + x) * 8u;
            for (std::size_t c = 0u; c < 3u; ++c) {
                std::uint16_t bits = 0u;
                std::memcpy(&bits, bytes.data() + base + c * 2u, 2u);
                rgb[static_cast<int>(c)] = render::halfToFloat(bits);
            }
            return rgb;
        };
        auto sampleDepth =
            [](const std::vector<std::byte>& bytes, std::uint32_t x, std::uint32_t y) -> float {
            float d = 0.F;
            std::memcpy(
                &d, bytes.data() + kHdrBytes + (std::size_t{y} * kSize + x) * 4u, sizeof(float));
            return d;
        };
        auto checkRgb =
            [&](const glm::vec3& actual, const glm::vec3& expected, float tol = 0.015F) {
                CHECK(std::isfinite(actual.r));
                CHECK(std::isfinite(actual.g));
                CHECK(std::isfinite(actual.b));
                CHECK(std::fabs(actual.r - expected.r) < tol);
                CHECK(std::fabs(actual.g - expected.g) < tol);
                CHECK(std::fabs(actual.b - expected.b) < tol);
            };

        std::vector<std::vector<std::byte>> backendCaptures;

        // Pass 1: Read-only Depth Preservation (StoreOp::None) + Opaque Occlusion + 4-Layer
        // Interleaved PSO Order (SingleSidedCcw -> DoubleSided -> SingleSidedCcw -> SingleSidedCw).
        {
            const auto bgOpaque = makeRectMesh(
                -1.F,
                1.F,
                -1.F,
                1.F,
                0.40F,
                {0.F, 0.F, 0.F, 1.F},
                {0.2F, 0.2F, 0.2F},
                ar::assets::AlphaMode::Opaque,
                false);
            const auto blockerOpaque = makeRectMesh(
                -1.F,
                0.F,
                -1.F,
                1.F,
                0.80F,
                {0.F, 0.F, 0.F, 1.F},
                {0.1F, 0.3F, 0.5F},
                ar::assets::AlphaMode::Opaque,
                false);
            const auto layerA = makeRectMesh(
                -1.F,
                1.F,
                -1.F,
                1.F,
                0.50F,
                {0.F, 0.F, 0.F, 0.50F},
                {1.F, 0.F, 0.F},
                ar::assets::AlphaMode::Blend,
                false);
            const auto layerB = makeRectMesh(
                -1.F,
                1.F,
                -1.F,
                1.F,
                0.60F,
                {0.F, 0.F, 0.F, 0.40F},
                {0.F, 1.F, 0.F},
                ar::assets::AlphaMode::Blend,
                true);
            const auto layerC = makeRectMesh(
                -1.F,
                1.F,
                -1.F,
                1.F,
                0.70F,
                {0.F, 0.F, 0.F, 0.50F},
                {0.F, 0.F, 1.F},
                ar::assets::AlphaMode::Blend,
                false);
            const auto layerD = makeRectMesh(
                -1.F,
                1.F,
                -1.F,
                1.F,
                0.90F,
                {0.F, 0.F, 0.F, 0.25F},
                {1.F, 1.F, 0.F},
                ar::assets::AlphaMode::Blend,
                false);

            render::StaticRenderInput in{};
            in.draws.push_back(makeDraw(1u, glm::mat4{1.F}, bgOpaque, false, 1u));
            in.draws.push_back(makeDraw(2u, glm::mat4{1.F}, blockerOpaque, false, 2u));
            // Deliberately scrambled draw order to verify sort restores A -> B -> C -> D.
            in.draws.push_back(makeDraw(12u, glm::mat4{1.F}, layerC, false, 12u));
            glm::mat4 mirrored{1.F};
            mirrored[0][0] = -1.F;
            in.draws.push_back(makeDraw(13u, mirrored, layerD, false, 13u));
            in.draws.push_back(makeDraw(10u, glm::mat4{1.F}, layerA, false, 10u));
            in.draws.push_back(makeDraw(11u, glm::mat4{1.F}, layerB, false, 11u));

            auto world = render::RenderWorld::create(dev, in);
            REQUIRE(world);
            const auto p1 = runScene(**world, render::CameraData{}, 0.F, false, true);
            backendCaptures.push_back(p1.bytes);
            CHECK(p1.out.ranTransparentPass);
            CHECK(p1.out.transparentInstanceCount == 4u);
            CHECK(p1.out.transparentDrawCount == 4u);
            REQUIRE(p1.sorted.draws.size() == 4u);
            CHECK(p1.sorted.draws[0].objectId == 10u);
            CHECK(p1.sorted.draws[1].objectId == 11u);
            CHECK(p1.sorted.draws[2].objectId == 12u);
            CHECK(p1.sorted.draws[3].objectId == 13u);

            // Bit-exact read-only depth preservation after TransparentForwardPass (StoreOp::None)!
            CHECK(std::fabs(sampleDepth(p1.bytes, 16u, 32u) - 0.80F) < 1e-6F);
            CHECK(std::fabs(sampleDepth(p1.bytes, 48u, 32u) - 0.40F) < 1e-6F);

            // Right half (48, 32): all 4 layers blend strictly A -> B -> C -> D over bgOpaque.
            glm::vec3 expRight(0.2F, 0.2F, 0.2F);
            expRight = glm::vec3(1.F, 0.F, 0.F) * 0.50F + expRight * 0.50F;
            expRight = glm::vec3(0.F, 1.F, 0.F) * 0.40F + expRight * 0.60F;
            expRight = glm::vec3(0.F, 0.F, 1.F) * 0.50F + expRight * 0.50F;
            expRight = glm::vec3(1.F, 1.F, 0.F) * 0.25F + expRight * 0.75F;
            checkRgb(sampleHdr(p1.bytes, 48u, 32u), expRight);

            // Left half (16, 32): blocker at 0.80 occludes A(0.5), B(0.6), C(0.7); ONLY D(0.90)
            // blends on top!
            const glm::vec3 expLeft =
                glm::vec3(1.F, 1.F, 0.F) * 0.25F + glm::vec3(0.1F, 0.3F, 0.5F) * 0.75F;
            checkRgb(sampleHdr(p1.bytes, 16u, 32u), expLeft);
        }

        // Pass 2, 3, 4: Pure-transparent scene (Opaque=0, Mask=0, Blend=2) with real perspective
        // camera flip reversing layer order + zero-visible skip fast path.
        {
            const auto redPlane = makeRectMesh(
                -2.F,
                2.F,
                -2.F,
                2.F,
                0.F,
                {0.F, 0.F, 0.F, 0.40F},
                {1.F, 0.F, 0.F},
                ar::assets::AlphaMode::Blend,
                true);
            const auto bluePlane = makeRectMesh(
                -2.F,
                2.F,
                -2.F,
                2.F,
                0.F,
                {0.F, 0.F, 0.F, 0.50F},
                {0.F, 0.F, 1.F},
                ar::assets::AlphaMode::Blend,
                true);

            glm::mat4 atPosZ{1.F};
            atPosZ[3].z = 1.0F;
            glm::mat4 atNegZ{1.F};
            atNegZ[3].z = -1.0F;
            render::StaticRenderInput pureIn{};
            pureIn.draws.push_back(makeDraw(201u, atPosZ, redPlane, false, 201u));
            pureIn.draws.push_back(makeDraw(202u, atNegZ, bluePlane, false, 202u));
            auto pureWorld = render::RenderWorld::create(dev, pureIn);
            REQUIRE(pureWorld);
            REQUIRE((*pureWorld)->instances(false).empty());
            REQUIRE((*pureWorld)->transparentInstances().size() == 2u);

            // Pass 2: Camera at (0,0,+4) looking -Z -> Blue(-1) far, Red(+1) near.
            render::StaticCamera scFwd{};
            scFwd.position = {0.F, 0.F, 4.F};
            scFwd.orientation = {0.F, 0.F, 0.F, 1.F};
            scFwd.verticalFovRadians = 1.0F;
            scFwd.nearPlane = 0.1F;
            scFwd.farPlane = 50.F;
            const auto camFwd = render::buildCameraData(scFwd, {kSize, kSize});
            REQUIRE(camFwd);
            const auto p2 = runScene(**pureWorld, *camFwd, 0.F, false, true);
            backendCaptures.push_back(p2.bytes);
            CHECK(p2.out.ranTransparentPass);
            CHECK(p2.out.transparentInstanceCount == 2u);
            CHECK(p2.out.transparentDrawCount == 2u);
            checkRgb(sampleHdr(p2.bytes, 32u, 32u), glm::vec3(0.40F, 0.F, 0.30F));
            // Empty scene depth remains exact 0.0 (Reverse-Z background) after transparent pass.
            CHECK(sampleDepth(p2.bytes, 32u, 32u) == 0.F);

            // Pass 3: Camera flipped to (0,0,-4) looking +Z -> Red(+1) far, Blue(-1) near.
            render::StaticCamera scRev = scFwd;
            scRev.position = {0.F, 0.F, -4.F};
            scRev.orientation = {0.F, 1.F, 0.F, 0.F};
            const auto camRev = render::buildCameraData(scRev, {kSize, kSize});
            REQUIRE(camRev);
            const auto p3 = runScene(**pureWorld, *camRev, 0.F, false, true);
            backendCaptures.push_back(p3.bytes);
            CHECK(p3.out.ranTransparentPass);
            checkRgb(sampleHdr(p3.bytes, 32u, 32u), glm::vec3(0.20F, 0.F, 0.50F));

            // Pass 4: Camera looking away -> totalCount=2, visibleCount=0 -> transparent pass
            // skipped completely!
            render::StaticCamera scAway = scFwd;
            scAway.position = {0.F, 0.F, 10.F};
            scAway.orientation = {0.F, 1.F, 0.F, 0.F};
            const auto camAway = render::buildCameraData(scAway, {kSize, kSize});
            REQUIRE(camAway);
            const auto p4 = runScene(**pureWorld, *camAway, 0.F, false, true);
            backendCaptures.push_back(p4.bytes);
            CHECK(p4.sorted.totalCount == 2u);
            CHECK(p4.sorted.visibleCount == 0u);
            CHECK(p4.sorted.drawCount == 0u);
            CHECK(p4.out.transparentInstanceCount == 2u);
            CHECK(p4.out.transparentDrawCount == 0u);
            CHECK_FALSE(p4.out.ranTransparentPass);
            checkRgb(sampleHdr(p4.bytes, 32u, 32u), glm::vec3(0.F), 1.0e-4F);
        }

        // Pass 5: Directional shadow receiver + Point local light + Single-sided backface cull +
        // Mirrored single-sided CW no-double-flip + Double-sided backface (normal & mirrored).
        {
            // Place shadowCaster at z=-0.5 so it is clipped out of the main Reverse-Z [0,1] view
            // (leaving background HDR strictly zero without dielectric specular pollution), while
            // shadowViewProj maps z=-0.5 -> 0.25 in front of the z=+0.5 receivers (-> 0.75).
            const auto shadowCaster = makeRectMesh(
                -1.F,
                -0.05F,
                -1.F,
                1.F,
                -0.50F,
                {0.F, 0.F, 0.F, 1.F},
                {0.F, 0.F, 0.F},
                ar::assets::AlphaMode::Opaque,
                false);
            const auto centeredSingle = makeRectMesh(
                -0.35F,
                0.35F,
                -0.35F,
                0.35F,
                0.F,
                {1.F, 1.F, 1.F, 0.5F},
                {0.F, 0.F, 0.F},
                ar::assets::AlphaMode::Blend,
                false);
            const auto centeredDouble = makeRectMesh(
                -0.35F,
                0.35F,
                -0.35F,
                0.35F,
                0.F,
                {1.F, 1.F, 1.F, 0.5F},
                {0.F, 0.F, 0.F},
                ar::assets::AlphaMode::Blend,
                true);

            auto makeTransform = [](float cx, float cy, float cz, float rotY, float sx) {
                glm::mat4 m{1.F};
                m[3] = {cx, cy, cz, 1.F};
                const float c = std::cos(rotY);
                const float s = std::sin(rotY);
                glm::mat4 r{1.F};
                r[0][0] = c;
                r[0][2] = -s;
                r[2][0] = s;
                r[2][2] = c;
                glm::mat4 sc{1.F};
                sc[0][0] = sx;
                return m * r * sc;
            };

            render::StaticRenderInput litIn{};
            litIn.draws.push_back(makeDraw(1u, glm::mat4{1.F}, shadowCaster, true, 1u));
            litIn.draws.push_back(makeDraw(
                301u, makeTransform(-0.5F, 0.5F, 0.5F, 0.F, 1.F), centeredSingle, false, 301u));
            litIn.draws.push_back(makeDraw(
                302u, makeTransform(0.5F, 0.5F, 0.5F, 0.F, 1.F), centeredSingle, false, 302u));
            litIn.draws.push_back(makeDraw(
                303u, makeTransform(-0.5F, -0.5F, 0.5F, kPi, 1.F), centeredSingle, false, 303u));
            litIn.draws.push_back(makeDraw(
                304u, makeTransform(0.5F, -0.5F, 0.5F, 0.F, -1.F), centeredSingle, false, 304u));

            render::LocalLight pt{};
            pt.objectId = 500u;
            pt.kind = render::LocalLightKind::Point;
            pt.worldPosition = {0.F, 0.F, -0.5F};
            pt.color = {0.F, 1.F, 0.F};
            pt.intensity = 6.F;
            pt.range = 3.F;
            pt.enabled = true;
            litIn.localLights.push_back(pt);

            auto litWorld = render::RenderWorld::create(dev, litIn);
            REQUIRE(litWorld);
            const auto p5 = runScene(**litWorld, render::CameraData{}, 4.F, true, false);
            backendCaptures.push_back(p5.bytes);

            auto evalExpectedAt = [&](std::uint32_t px, std::uint32_t py, bool shadowed) {
                const float ndcX = 2.F * (float(px) + 0.5F) / float(kSize) - 1.F;
                const float ndcY = 2.F * (float(py) + 0.5F) / float(kSize) - 1.F;
                const glm::vec3 wp(ndcX, -ndcY, 0.5F);
                const glm::vec3 N(0.F, 0.F, -1.F);
                glm::vec3 total(0.F);
                if (!shadowed) {
                    total +=
                        evalDiffuseDirectBrdf(wp, N, glm::vec3(0.F, 0.F, -1.F), glm::vec3(4.F));
                }
                const glm::vec3 toLight = glm::vec3(0.F, 0.F, -0.5F) - wp;
                const float d2 = glm::dot(toLight, toLight);
                const float dist = std::sqrt(d2);
                const float r = dist / 3.F;
                const float w = 1.F - r * r * r * r;
                const float att = (w * w) / std::max(d2, 1.0e-4F);
                total += evalDiffuseDirectBrdf(
                    wp, N, toLight / dist, glm::vec3(0.F, 1.F, 0.F) * (6.F * att));
                return total * 0.5F;
            };

            checkRgb(sampleHdr(p5.bytes, 16u, 16u), evalExpectedAt(16u, 16u, true));
            checkRgb(sampleHdr(p5.bytes, 48u, 16u), evalExpectedAt(48u, 16u, false));
            checkRgb(sampleHdr(p5.bytes, 16u, 48u), glm::vec3(0.F), 1.0e-4F);
            checkRgb(sampleHdr(p5.bytes, 48u, 48u), evalExpectedAt(48u, 48u, false));

            // Pass 6: Double-sided backface (normal & mirrored) both flip normal toward camera and
            // light identically to front-facing quads.
            render::StaticRenderInput dsIn{};
            dsIn.draws.push_back(makeDraw(
                401u, makeTransform(-0.5F, 0.F, 0.5F, kPi, 1.F), centeredDouble, false, 401u));
            dsIn.draws.push_back(makeDraw(
                402u, makeTransform(0.5F, 0.F, 0.5F, kPi, -1.F), centeredDouble, false, 402u));
            dsIn.localLights.push_back(pt);
            auto dsWorld = render::RenderWorld::create(dev, dsIn);
            REQUIRE(dsWorld);
            const auto p6 = runScene(**dsWorld, render::CameraData{}, 4.F, false, true);
            backendCaptures.push_back(p6.bytes);
            checkRgb(sampleHdr(p6.bytes, 16u, 32u), evalExpectedAt(16u, 32u, false));
            checkRgb(sampleHdr(p6.bytes, 48u, 32u), evalExpectedAt(48u, 32u, false));
        }

        if (heapCaptures.empty()) {
            heapCaptures = std::move(backendCaptures);
        } else {
            CHECK(backendCaptures == heapCaptures);
        }

        REQUIRE((*renderer)->close());
        renderer->reset();
        REQUIRE(dev.images().destroy(*outputImage));
        REQUIRE(dev.buffers().destroy(*lightBuf));
        REQUIRE(dev.buffers().destroy(*rb));
        h.closeAndVerifyClean();
    }
}

TEST_CASE(
    "Weighted Blended OIT preserves exact single-layer/zero-alpha/depth, stays order-independent "
    "on intersecting planes, bounds multi-layer HDR without NaN/Inf, skips zero-visible Blend, "
    "rejects unsupported devices without silent fallback, and matches Set/Heap parity",
    "[render-oit-weighted-blended-parity]") {
    constexpr std::uint32_t kSize = 64u;
    constexpr std::uint64_t kHdrBytes = std::uint64_t{kSize} * kSize * 8u;
    constexpr std::uint64_t kDepthBytes = std::uint64_t{kSize} * kSize * 4u;
    constexpr std::uint64_t kReadbackBytes = kHdrBytes + kDepthBytes;

    auto makeQuadMesh = [](std::array<std::array<float, 3>, 4> positions,
                           std::array<float, 4> baseColor,
                           std::array<float, 3> emissive,
                           ar::assets::AlphaMode alphaMode,
                           bool doubleSided) {
        auto mesh = std::make_shared<ar::assets::StaticMesh>();
        mesh->vertices = {
            {positions[0], {0.F, 0.F}},
            {positions[1], {1.F, 0.F}},
            {positions[2], {1.F, 1.F}},
            {positions[3], {0.F, 1.F}}};
        mesh->indices = {0u, 1u, 2u, 0u, 2u, 3u};
        mesh->normals = {{0.F, 0.F, -1.F}, {0.F, 0.F, -1.F}, {0.F, 0.F, -1.F}, {0.F, 0.F, -1.F}};
        mesh->width = 1u;
        mesh->height = 1u;
        mesh->rgba = {255u, 255u, 255u, 255u};
        mesh->material.baseColorFactor = baseColor;
        mesh->material.emissiveFactor = emissive;
        mesh->material.metallicFactor = 0.F;
        mesh->material.roughnessFactor = 1.F;
        mesh->material.alphaMode = alphaMode;
        mesh->material.doubleSided = doubleSided;
        return mesh;
    };

    auto makeRectMesh = [&](float xMin,
                            float xMax,
                            float yMin,
                            float yMax,
                            float z,
                            std::array<float, 4> baseColor,
                            std::array<float, 3> emissive,
                            ar::assets::AlphaMode alphaMode,
                            bool doubleSided) {
        return makeQuadMesh(
            std::array<std::array<float, 3>, 4>{{
                {xMin, yMin, z},
                {xMax, yMin, z},
                {xMax, yMax, z},
                {xMin, yMax, z},
            }},
            baseColor,
            emissive,
            alphaMode,
            doubleSided);
    };

    auto makeDraw = [](std::uint64_t id,
                       const glm::mat4& model,
                       std::shared_ptr<const ar::assets::StaticMesh> mesh,
                       std::uint32_t materialId) {
        render::StaticDraw d{};
        d.objectId = id;
        std::memcpy(d.modelMatrix.data(), &model, 64u);
        d.mesh = std::move(mesh);
        d.castShadows = false;
        d.materialId = materialId;
        return d;
    };

    std::vector<std::vector<std::byte>> heapCaptures;
    for (auto backend :
         {rhi::BindingBackendPreference::Auto, rhi::BindingBackendPreference::DescriptorSet13}) {
        auto h = RgGpuHarness::open(
            backend == rhi::BindingBackendPreference::Auto ? "oit-heap" : "oit-set", backend);
        auto& dev = *h.device;
        auto renderer = render::Renderer::create(dev, fs::path(AR_TEST_SHADER_DIR));
        REQUIRE(renderer);
        REQUIRE((*renderer)->prepareOutput(rhi::Format::Rgba8Unorm));
        REQUIRE((*renderer)->oitSupport().supported);

        rhi::ImageDesc outDesc{};
        outDesc.width = kSize;
        outDesc.height = kSize;
        outDesc.format = rhi::Format::Rgba8Unorm;
        outDesc.usage = rhi::ImageUsage::ColorAttachment | rhi::ImageUsage::TransferSrc;
        outDesc.debugName = "OitParityOut";
        auto outputImage = dev.images().create(outDesc);
        REQUIRE(outputImage);

        auto lightBuf = dev.buffers().create(
            {sizeof(gpu::LightGpu), rhi::BufferUsage::StorageBuffer, rhi::MemoryDomain::CpuToGpu});
        REQUIRE(lightBuf);
        auto rb = dev.buffers().create(
            {kReadbackBytes, rhi::BufferUsage::TransferDst, rhi::MemoryDomain::GpuToCpu});
        REQUIRE(rb);

        struct PassRunResult {
            std::vector<std::byte> bytes;
            render::RenderPipelineOutputs out{};
            render::TransparentSortResult sorted{};
        };

        auto runScene = [&](render::RenderWorld& world,
                            const render::CameraData& cam,
                            render::TransparencyMode mode,
                            bool reverseDrawOrder = false) -> PassRunResult {
            gpu::LightGpu dirLight{};
            dirLight.directionAndIntensity = {0.F, 0.F, -1.F, 0.F};
            dirLight.colorAndShadowBias = {1.F, 1.F, 1.F, 0.F};
            dirLight.lightViewProj = glm::mat4{1.F};
            dirLight.envParams = {0.F, 0.F, 0.F, 1.F};
            REQUIRE(dev.buffers().write(*lightBuf, 0u, std::as_bytes(std::span{&dirLight, 1u})));

            REQUIRE((*renderer)->prepareFrame());
            const auto slot = dev.frameClock().currentFrameSlot();
            auto done = dev.queues().refreshCompletedValues();
            REQUIRE(done);
            auto worldFrame = world.prepareFrame(slot, {}, *done);
            REQUIRE(worldFrame);

            const bool sortFarToNear = (mode == render::TransparencyMode::SortedAlpha);
            auto sorted = render::cullAndSortTransparentDraws(
                world.transparentInstances(),
                world.transparentObjectIds(),
                world.materials(),
                cam.view,
                cam.viewProj,
                sortFarToNear);
            if (reverseDrawOrder) {
                std::ranges::reverse(sorted.draws);
            }

            auto& graph = (*renderer)->graph();
            const render::RgBufferSyncState host{
                rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite};
            std::vector<render::SceneDrawCommand> emptyDraws;
            auto geom = worldFrame->import(graph, dev, emptyDraws, emptyDraws, 16u);

            render::RenderPipelineInputs pipeInputs{};
            pipeInputs.geometry = geom.main;
            pipeInputs.light = graph.importBuffer("OitDirLight", dev.buffers(), *lightBuf, host);
            render::ViewDesc view{};
            view.camera = cam;
            view.renderExtent = {kSize, kSize};
            view.output.extent = {kSize, kSize};
            view.output.format = rhi::Format::Rgba8Unorm;
            view.output.isSrgbFormat = false;
            view.output.image = *outputImage;
            view.output.finalLayout = rhi::ImageLayout::TransferSrc;
            view.config.enableGpuCull = true;
            view.config.enableShadows = false;
            view.config.enableIbl = false;
            view.config.enableSkybox = false;
            view.config.enableOverlay = false;
            view.config.transparencyMode = mode;
            view.config.postProcess.bloom.enabled = false;
            view.config.postProcess.fxaa.enabled = false;

            std::expected<render::RenderPipelineOutputs, core::Error> out = std::unexpected(
                core::Error{core::ErrorCategory::InternalError, core::ErrorStage::Validation, ""});
            if (worldFrame->transparentCount > 0u) {
                std::vector<render::TransparentDraw> ephemeralDraws = sorted.draws;
                pipeInputs.transparentGeometry = geom.transparent;
                pipeInputs.transparentDraws = ephemeralDraws;
                out = (*renderer)->renderView(view, pipeInputs);
                // Mutate and destroy caller's vector right after renderView() before endFrame()
                // to verify OitAccumulationPass froze its draw commands into the graph arena.
                for (auto& d : ephemeralDraws) {
                    d.command = render::SceneDrawCommand{999u, 99u, 999u, 99, 99u};
                    d.pipeline = render::TransparentPipelineKind::DoubleSided;
                }
                ephemeralDraws.clear();
                ephemeralDraws.shrink_to_fit();
                pipeInputs.transparentDraws = {};
            } else {
                out = (*renderer)->renderView(view, pipeInputs);
            }
            INFO((out ? "rendered" : out.error().message));
            REQUIRE(out);

            auto readbackBuf = graph.importBuffer(
                "OitReadback",
                dev.buffers(),
                *rb,
                {},
                render::RgBufferSyncState{rhi::PipelineStage::Host, rhi::AccessFlags::HostRead});
            struct Copy {
                render::RgTransferTexture hdr;
                render::RgTransferTexture depth;
                render::RgTransferBuffer dst;
            };
            graph.addTransferPass<Copy>(
                "OitReadbackPass",
                [&](render::TransferPassBuilder& b, Copy& d) {
                    d.hdr = b.readTexture(out->hdr);
                    d.depth = b.readTexture(out->gbuffer.depth);
                    d.dst = b.writeBuffer(readbackBuf).token;
                },
                [=](render::TransferContext& ctx, const Copy& d) {
                    const rhi::BufferImageCopyRegion rHdr{
                        0u,
                        0u,
                        0u,
                        rhi::ImageAspect::Color,
                        0u,
                        0u,
                        1u,
                        {0, 0, 0},
                        {kSize, kSize, 1u}};
                    const rhi::BufferImageCopyRegion rDepth{
                        kHdrBytes,
                        0u,
                        0u,
                        rhi::ImageAspect::Depth,
                        0u,
                        0u,
                        1u,
                        {0, 0, 0},
                        {kSize, kSize, 1u}};
                    ctx.copyImageToBuffer(d.hdr, d.dst, std::span{&rHdr, 1u});
                    ctx.copyImageToBuffer(d.depth, d.dst, std::span{&rDepth, 1u});
                });

            std::vector<rhi::QueueWait> waits;
            if (worldFrame->ready.valid()) {
                waits.push_back({worldFrame->ready, rhi::PipelineStage::AllCommands});
            }
            auto sp = (*renderer)->endFrame(nullptr, waits);
            REQUIRE(sp);
            world.onSubmitted(*sp);
            REQUIRE(dev.queues().wait(*sp));
            REQUIRE(dev.buffers().invalidate(*rb));
            std::vector<std::byte> bytes(kReadbackBytes);
            REQUIRE(dev.buffers().read(*rb, 0u, bytes));
            return PassRunResult{std::move(bytes), *out, std::move(sorted)};
        };

        auto sampleHdr =
            [](const std::vector<std::byte>& bytes, std::uint32_t x, std::uint32_t y) -> glm::vec3 {
            glm::vec3 rgb(0.F);
            const std::size_t base = (std::size_t{y} * kSize + x) * 8u;
            for (std::size_t c = 0u; c < 3u; ++c) {
                std::uint16_t bits = 0u;
                std::memcpy(&bits, bytes.data() + base + c * 2u, 2u);
                rgb[static_cast<int>(c)] = render::halfToFloat(bits);
            }
            return rgb;
        };
        auto sampleDepth =
            [](const std::vector<std::byte>& bytes, std::uint32_t x, std::uint32_t y) -> float {
            float d = 0.F;
            std::memcpy(
                &d, bytes.data() + kHdrBytes + (std::size_t{y} * kSize + x) * 4u, sizeof(float));
            return d;
        };
        auto checkRgb =
            [&](const glm::vec3& actual, const glm::vec3& expected, float tol = 0.015F) {
                CHECK(std::isfinite(actual.r));
                CHECK(std::isfinite(actual.g));
                CHECK(std::isfinite(actual.b));
                CHECK(std::fabs(actual.r - expected.r) < tol);
                CHECK(std::fabs(actual.g - expected.g) < tol);
                CHECK(std::fabs(actual.b - expected.b) < tol);
            };

        std::vector<std::vector<std::byte>> backendCaptures;

        // Pass 1: Single-layer exact color, zero-alpha background untouched, opaque occlusion,
        // and bit-exact read-only depth preservation via StoreOp::None.
        {
            const auto bgOpaque = makeRectMesh(
                -1.F,
                1.F,
                -1.F,
                1.F,
                0.40F,
                {0.F, 0.F, 0.F, 1.F},
                {0.2F, 0.3F, 0.4F},
                ar::assets::AlphaMode::Opaque,
                false);
            const auto blockerOpaque = makeRectMesh(
                -1.F,
                0.F,
                -1.F,
                1.F,
                0.80F,
                {0.F, 0.F, 0.F, 1.F},
                {0.1F, 0.5F, 0.2F},
                ar::assets::AlphaMode::Opaque,
                false);
            const auto singleBlend = makeRectMesh(
                0.05F,
                0.95F,
                0.05F,
                0.95F,
                0.60F,
                {0.F, 0.F, 0.F, 0.45F},
                {1.8F, 0.6F, 0.3F},
                ar::assets::AlphaMode::Blend,
                false);
            const auto zeroAlphaBlend = makeRectMesh(
                0.05F,
                0.95F,
                -0.95F,
                -0.05F,
                0.60F,
                {0.F, 0.F, 0.F, 0.0F},
                {99.F, 99.F, 99.F},
                ar::assets::AlphaMode::Blend,
                true);
            const auto occludedBlend = makeRectMesh(
                -0.95F,
                -0.05F,
                -0.95F,
                0.95F,
                0.50F,
                {0.F, 0.F, 0.F, 0.50F},
                {5.F, 0.F, 5.F},
                ar::assets::AlphaMode::Blend,
                true);

            render::StaticRenderInput in{};
            in.draws.push_back(makeDraw(1u, glm::mat4{1.F}, bgOpaque, 1u));
            in.draws.push_back(makeDraw(2u, glm::mat4{1.F}, blockerOpaque, 2u));
            in.draws.push_back(makeDraw(10u, glm::mat4{1.F}, singleBlend, 10u));
            in.draws.push_back(makeDraw(11u, glm::mat4{1.F}, zeroAlphaBlend, 11u));
            in.draws.push_back(makeDraw(12u, glm::mat4{1.F}, occludedBlend, 12u));
            auto world = render::RenderWorld::create(dev, in);
            REQUIRE(world);

            const auto p1 = runScene(
                **world, render::CameraData{}, render::TransparencyMode::WeightedBlendedOIT);
            backendCaptures.push_back(p1.bytes);
            CHECK(p1.out.ranTransparentPass);
            CHECK(p1.out.ranOitPass);
            CHECK(p1.out.usedTransparencyMode == render::TransparencyMode::WeightedBlendedOIT);
            CHECK(p1.out.transparentInstanceCount == 3u);
            CHECK(p1.out.transparentDrawCount == 3u);

            // Top-right (48, 16): exact single-layer premultiplied blend.
            const glm::vec3 expSingle =
                glm::vec3(1.8F, 0.6F, 0.3F) * 0.45F + glm::vec3(0.2F, 0.3F, 0.4F) * 0.55F;
            checkRgb(sampleHdr(p1.bytes, 48u, 16u), expSingle, 0.01F);
            // Bottom-right (48, 48): alpha == 0 discarded, background unchanged.
            checkRgb(sampleHdr(p1.bytes, 48u, 48u), glm::vec3(0.2F, 0.3F, 0.4F), 1.0e-3F);
            // Left (16, 32): occluded by blockerOpaque at z=0.80.
            checkRgb(sampleHdr(p1.bytes, 16u, 32u), glm::vec3(0.1F, 0.5F, 0.2F), 1.0e-3F);
            // Depth bit-exact after OIT readDepthAttachment (StoreOp::None).
            CHECK(std::fabs(sampleDepth(p1.bytes, 16u, 32u) - 0.80F) < 1e-6F);
            CHECK(std::fabs(sampleDepth(p1.bytes, 48u, 16u) - 0.40F) < 1e-6F);
        }

        // Pass 2: Intersecting dual-color transparent planes submitted in [Red, Blue] vs reversed
        // [Blue, Red] order -> order-independent HDR match + Reverse-Z near-bias + background=0.
        {
            const auto redSlanted = makeQuadMesh(
                std::array<std::array<float, 3>, 4>{{
                    {-1.5F, -1.0F, 1.0F},
                    {1.5F, -1.0F, -1.0F},
                    {1.5F, 1.0F, -1.0F},
                    {-1.5F, 1.0F, 1.0F},
                }},
                {0.F, 0.F, 0.F, 0.50F},
                {1.0F, 0.F, 0.F},
                ar::assets::AlphaMode::Blend,
                true);
            const auto blueSlanted = makeQuadMesh(
                std::array<std::array<float, 3>, 4>{{
                    {-1.5F, -1.0F, -1.0F},
                    {1.5F, -1.0F, 1.0F},
                    {1.5F, 1.0F, 1.0F},
                    {-1.5F, 1.0F, -1.0F},
                }},
                {0.F, 0.F, 0.F, 0.50F},
                {0.F, 0.F, 1.0F},
                ar::assets::AlphaMode::Blend,
                true);

            render::StaticRenderInput crossIn{};
            crossIn.draws.push_back(makeDraw(201u, glm::mat4{1.F}, redSlanted, 201u));
            crossIn.draws.push_back(makeDraw(202u, glm::mat4{1.F}, blueSlanted, 202u));
            auto crossWorld = render::RenderWorld::create(dev, crossIn);
            REQUIRE(crossWorld);

            render::StaticCamera sc{};
            sc.position = {0.F, 0.F, 4.F};
            sc.orientation = {0.F, 0.F, 0.F, 1.F};
            sc.verticalFovRadians = 1.0F;
            sc.nearPlane = 0.1F;
            sc.farPlane = 50.F;
            const auto cam = render::buildCameraData(sc, {kSize, kSize});
            REQUIRE(cam);

            const auto orderAB =
                runScene(**crossWorld, *cam, render::TransparencyMode::WeightedBlendedOIT, false);
            const auto orderBA =
                runScene(**crossWorld, *cam, render::TransparencyMode::WeightedBlendedOIT, true);
            backendCaptures.push_back(orderAB.bytes);
            backendCaptures.push_back(orderBA.bytes);
            CHECK(orderAB.out.ranOitPass);
            CHECK(orderBA.out.ranOitPass);

            const glm::vec3 leftAB = sampleHdr(orderAB.bytes, 22u, 32u);
            const glm::vec3 leftBA = sampleHdr(orderBA.bytes, 22u, 32u);
            const glm::vec3 rightAB = sampleHdr(orderAB.bytes, 42u, 32u);
            const glm::vec3 rightBA = sampleHdr(orderBA.bytes, 42u, 32u);
            // Order invariance across reversed draw submission:
            checkRgb(leftAB, leftBA, 1.0e-2F);
            checkRgb(rightAB, rightBA, 1.0e-2F);
            // Nearer surface carries strictly higher depth weight on each side of the crossing:
            CHECK(leftAB.r > leftAB.b);
            CHECK(rightAB.b > rightAB.r);
            // Untouched background pixel & depth outside both planes:
            checkRgb(sampleHdr(orderAB.bytes, 2u, 2u), glm::vec3(0.F), 1.0e-4F);
            CHECK(sampleDepth(orderAB.bytes, 2u, 2u) == 0.F);

            // Pass 4: Zero-visible Blend fast-path skip under OIT mode.
            render::StaticCamera scAway = sc;
            scAway.position = {0.F, 0.F, 10.F};
            scAway.orientation = {0.F, 1.F, 0.F, 0.F};
            const auto camAway = render::buildCameraData(scAway, {kSize, kSize});
            REQUIRE(camAway);
            const auto p4 = runScene(
                **crossWorld, *camAway, render::TransparencyMode::WeightedBlendedOIT, false);
            backendCaptures.push_back(p4.bytes);
            CHECK(p4.out.transparentInstanceCount == 2u);
            CHECK(p4.out.transparentDrawCount == 0u);
            CHECK_FALSE(p4.out.ranTransparentPass);
            CHECK_FALSE(p4.out.ranOitPass);
            checkRgb(sampleHdr(p4.bytes, 32u, 32u), glm::vec3(0.F), 1.0e-4F);
        }

        // Pass 3: Multi-layer high-brightness HDR overflow & analytical reference check across
        // 16, 32, and 64 overlapping layers + bright HDR depth-ratio check + high-opacity OIT vs
        // SortedAlpha approximation difference verification.
        {
            for (const std::uint32_t layerCount : {16u, 32u, 64u}) {
                render::StaticRenderInput brightIn{};
                const glm::vec3 layerRadiance(500.F, 250.F, 125.F);
                constexpr float kLayerAlpha = 0.50F;
                for (std::uint32_t i = 0u; i < layerCount; ++i) {
                    const float z =
                        0.25F + 0.65F * (static_cast<float>(i) / static_cast<float>(layerCount));
                    const auto layer = makeRectMesh(
                        -1.F,
                        1.F,
                        -1.F,
                        1.F,
                        z,
                        {0.F, 0.F, 0.F, kLayerAlpha},
                        {layerRadiance.r, layerRadiance.g, layerRadiance.b},
                        ar::assets::AlphaMode::Blend,
                        true);
                    brightIn.draws.push_back(makeDraw(
                        300u + layerCount * 100u + i,
                        glm::mat4{1.F},
                        layer,
                        300u + layerCount * 100u + i));
                }
                auto brightWorld = render::RenderWorld::create(dev, brightIn);
                REQUIRE(brightWorld);
                const auto pBright = runScene(
                    **brightWorld,
                    render::CameraData{},
                    render::TransparencyMode::WeightedBlendedOIT);
                backendCaptures.push_back(pBright.bytes);
                const glm::vec3 c = sampleHdr(pBright.bytes, 32u, 32u);
                const float expOpacity = 1.F - std::pow(1.F - kLayerAlpha, float(layerCount));
                const glm::vec3 expected = layerRadiance * expOpacity;
                INFO(
                    "layers=" << layerCount << " actual=(" << c.r << "," << c.g << "," << c.b
                              << ") expected=(" << expected.r << "," << expected.g << ","
                              << expected.b << ")");
                CHECK(std::isfinite(c.r));
                CHECK(std::isfinite(c.g));
                CHECK(std::isfinite(c.b));
                // Check relative accuracy against theoretical weighted-OIT reference (< 2.5% FP16
                // accumulation error even at 64 overlapping 500-nit HDR layers!).
                CHECK(std::fabs(c.r - expected.r) / expected.r < 0.025F);
                CHECK(std::fabs(c.g - expected.g) / expected.g < 0.025F);
                CHECK(std::fabs(c.b - expected.b) / expected.b < 0.025F);
            }

            // Two bright HDR layers (500 nit) at different depths: proportional headroom scaling
            // must preserve near-vs-far depth dominance (never flatten weights to 1:1).
            {
                const auto brightNearRed = makeRectMesh(
                    -2.F,
                    2.F,
                    -2.F,
                    2.F,
                    0.5F,
                    {0.F, 0.F, 0.F, 0.50F},
                    {500.F, 0.F, 0.F},
                    ar::assets::AlphaMode::Blend,
                    true);
                const auto brightFarBlue = makeRectMesh(
                    -2.F,
                    2.F,
                    -2.F,
                    2.F,
                    -0.5F,
                    {0.F, 0.F, 0.F, 0.50F},
                    {0.F, 0.F, 500.F},
                    ar::assets::AlphaMode::Blend,
                    true);
                render::StaticRenderInput hdrDepthIn{};
                hdrDepthIn.draws.push_back(makeDraw(310u, glm::mat4{1.F}, brightNearRed, 310u));
                hdrDepthIn.draws.push_back(makeDraw(311u, glm::mat4{1.F}, brightFarBlue, 311u));
                auto hdrDepthWorld = render::RenderWorld::create(dev, hdrDepthIn);
                REQUIRE(hdrDepthWorld);

                render::StaticCamera sc{};
                sc.position = {0.F, 0.F, 4.F};
                sc.orientation = {0.F, 0.F, 0.F, 1.F};
                sc.verticalFovRadians = 1.0F;
                sc.nearPlane = 0.1F;
                sc.farPlane = 50.F;
                const auto cam = render::buildCameraData(sc, {kSize, kSize});
                REQUIRE(cam);

                const auto pHdrDepth =
                    runScene(**hdrDepthWorld, *cam, render::TransparencyMode::WeightedBlendedOIT);
                backendCaptures.push_back(pHdrDepth.bytes);
                const glm::vec3 c = sampleHdr(pHdrDepth.bytes, 32u, 32u);
                CHECK(std::isfinite(c.r));
                CHECK(std::isfinite(c.b));
                CHECK(c.r > c.b * 2.0F);
            }

            // High-opacity two-layer stack (alpha=0.90) documenting weighted OIT approximation
            // error against SortedAlpha exact reference.
            const auto nearRed = makeRectMesh(
                -2.F,
                2.F,
                -2.F,
                2.F,
                0.5F,
                {0.F, 0.F, 0.F, 0.90F},
                {1.0F, 0.F, 0.F},
                ar::assets::AlphaMode::Blend,
                true);
            const auto farBlue = makeRectMesh(
                -2.F,
                2.F,
                -2.F,
                2.F,
                -0.5F,
                {0.F, 0.F, 0.F, 0.90F},
                {0.F, 0.F, 1.0F},
                ar::assets::AlphaMode::Blend,
                true);
            render::StaticRenderInput hiOpIn{};
            hiOpIn.draws.push_back(makeDraw(320u, glm::mat4{1.F}, nearRed, 320u));
            hiOpIn.draws.push_back(makeDraw(321u, glm::mat4{1.F}, farBlue, 321u));
            auto hiOpWorld = render::RenderWorld::create(dev, hiOpIn);
            REQUIRE(hiOpWorld);

            render::StaticCamera sc{};
            sc.position = {0.F, 0.F, 4.F};
            sc.orientation = {0.F, 0.F, 0.F, 1.F};
            sc.verticalFovRadians = 1.0F;
            sc.nearPlane = 0.1F;
            sc.farPlane = 50.F;
            const auto cam = render::buildCameraData(sc, {kSize, kSize});
            REQUIRE(cam);

            const auto sortedRef =
                runScene(**hiOpWorld, *cam, render::TransparencyMode::SortedAlpha);
            const auto oitApprox =
                runScene(**hiOpWorld, *cam, render::TransparencyMode::WeightedBlendedOIT);
            backendCaptures.push_back(sortedRef.bytes);
            backendCaptures.push_back(oitApprox.bytes);
            CHECK_FALSE(sortedRef.out.ranOitPass);
            CHECK(oitApprox.out.ranOitPass);
            const glm::vec3 refRgb = sampleHdr(sortedRef.bytes, 32u, 32u);
            const glm::vec3 oitRgb = sampleHdr(oitApprox.bytes, 32u, 32u);
            checkRgb(refRgb, glm::vec3(0.90F, 0.F, 0.09F), 0.015F);
            CHECK(std::isfinite(oitRgb.r));
            CHECK(std::isfinite(oitRgb.b));
            CHECK(oitRgb.r > oitRgb.b);
            // High-opacity weighted OIT visibly bleeds more far layer than exact sorted alpha:
            CHECK(std::fabs(oitRgb.b - refRgb.b) > 0.05F);
        }

        // Pass 5: Explicit capability-insufficient rejection without silent fallback to
        // SortedAlpha.
        {
            render::detail::forceNextOitUnsupportedForTesting(
                "mock: device lacks independentBlend");
            auto limited = render::Renderer::create(dev, fs::path(AR_TEST_SHADER_DIR));
            REQUIRE(limited);
            REQUIRE((*limited)->prepareOutput(rhi::Format::Rgba8Unorm));
            CHECK_FALSE((*limited)->oitSupport().supported);
            CHECK((*limited)->oitSupport().reason.find("independentBlend") != std::string::npos);

            const auto mesh = makeRectMesh(
                -0.5F,
                0.5F,
                -0.5F,
                0.5F,
                0.5F,
                {0.F, 0.F, 0.F, 0.5F},
                {1.F, 0.F, 0.F},
                ar::assets::AlphaMode::Blend,
                true);
            render::StaticRenderInput oneIn{};
            oneIn.draws.push_back(makeDraw(401u, glm::mat4{1.F}, mesh, 401u));
            auto oneWorld = render::RenderWorld::create(dev, oneIn);
            REQUIRE(oneWorld);

            REQUIRE((*limited)->prepareFrame());
            const auto slot = dev.frameClock().currentFrameSlot();
            auto done = dev.queues().refreshCompletedValues();
            REQUIRE(done);
            auto wf = (*oneWorld)->prepareFrame(slot, {}, *done);
            REQUIRE(wf);
            std::vector<render::SceneDrawCommand> emptyDraws;
            auto geom = wf->import((*limited)->graph(), dev, emptyDraws, emptyDraws, 8u);
            const render::RgBufferSyncState host{
                rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite};
            render::RenderPipelineInputs pi{};
            pi.geometry = geom.main;
            pi.light = (*limited)->graph().importBuffer("LimLight", dev.buffers(), *lightBuf, host);
            pi.transparentGeometry = geom.transparent;
            auto draws = render::cullAndSortTransparentDraws(
                (*oneWorld)->transparentInstances(),
                (*oneWorld)->transparentObjectIds(),
                (*oneWorld)->materials(),
                glm::mat4{1.F},
                glm::mat4{1.F},
                false);
            pi.transparentDraws = draws.draws;

            render::ViewDesc view{};
            view.renderExtent = {kSize, kSize};
            view.output.extent = {kSize, kSize};
            view.output.format = rhi::Format::Rgba8Unorm;
            view.output.isSrgbFormat = false;
            view.output.image = *outputImage;
            view.output.finalLayout = rhi::ImageLayout::TransferSrc;
            view.config.enableShadows = false;
            view.config.enableIbl = false;
            view.config.enableSkybox = false;
            view.config.transparencyMode = render::TransparencyMode::WeightedBlendedOIT;

            const auto rejected = (*limited)->renderView(view, pi);
            REQUIRE_FALSE(rejected);
            CHECK(rejected.error().stage == core::ErrorStage::Capability);
            (*limited)->cancelFrame();
            (*oneWorld)->cancelFrame();
            if (wf->ready.valid()) {
                REQUIRE(dev.queues().wait(wf->ready));
            }

            // SortedAlpha still succeeds cleanly on the same renderer!
            REQUIRE((*limited)->prepareFrame());
            const auto slot2 = dev.frameClock().currentFrameSlot();
            REQUIRE((*oneWorld)->waitForSlot(slot2));
            auto done2 = dev.queues().refreshCompletedValues();
            REQUIRE(done2);
            auto wf2 = (*oneWorld)->prepareFrame(slot2, {}, *done2);
            REQUIRE(wf2);
            auto geom2 = wf2->import((*limited)->graph(), dev, emptyDraws, emptyDraws, 8u);
            render::RenderPipelineInputs pi2{};
            pi2.geometry = geom2.main;
            pi2.light =
                (*limited)->graph().importBuffer("LimLight2", dev.buffers(), *lightBuf, host);
            pi2.transparentGeometry = geom2.transparent;
            pi2.transparentDraws = draws.draws;
            view.config.transparencyMode = render::TransparencyMode::SortedAlpha;
            const auto okOut = (*limited)->renderView(view, pi2);
            REQUIRE(okOut);
            CHECK(okOut->ranTransparentPass);
            CHECK_FALSE(okOut->ranOitPass);
            (*limited)->cancelFrame();
            (*oneWorld)->cancelFrame();
            if (wf2->ready.valid()) {
                REQUIRE(dev.queues().wait(wf2->ready));
            }

            REQUIRE((*limited)->close());
            limited->reset();
        }

        if (heapCaptures.empty()) {
            heapCaptures = std::move(backendCaptures);
        } else {
            CHECK(backendCaptures == heapCaptures);
        }

        REQUIRE((*renderer)->close());
        renderer->reset();
        REQUIRE(dev.images().destroy(*outputImage));
        REQUIRE(dev.buffers().destroy(*lightBuf));
        REQUIRE(dev.buffers().destroy(*rb));
        h.closeAndVerifyClean();
    }
}
