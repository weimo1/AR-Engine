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
#include "passes/atmosphere/SkyboxPass.h"
#include "passes/geometry/CpuCullReference.h"
#include "passes/lighting/DeferredLightingPass.h"
#include "passes/lighting/ShadowPass.h"
#include "render/RenderPipeline.h"
#include "render/Renderer.h"
#include "render/RenderWorld.h"
#include "render/frame/RenderFrame.h"
#include "render/frame/TemporalCamera.h"
#include "render/frame/ViewPreparation.h"
#include "render/graph/BindingTrace.h"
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
    "Deferred PBR, shadow PCF and IBL consume graph resources with Set/Heap parity",
    "[render-deferred-lighting-parity]") {
    std::vector<std::vector<std::byte>> heapReference;
    for (auto backend :
         {rhi::BindingBackendPreference::Auto, rhi::BindingBackendPreference::DescriptorSet13}) {
        auto h = RgGpuHarness::open(
            backend == rhi::BindingBackendPreference::Auto ? "lighting-heap" : "lighting-set",
            backend);
        auto& dev = *h.device;
        render::PassPrepareContext prep(dev);
        REQUIRE(prep.shaders().loadManifest(fs::path(AR_TEST_SHADER_DIR)));
        render::DeferredLightingPass lighting;
        render::ShadowPass shadow;
        REQUIRE(lighting.prepare(prep));
        REQUIRE(shadow.prepare(prep));
        std::vector<rhi::BufferHandle> owned;
        const auto make = [&](std::span<const std::byte> bytes, rhi::BufferUsage usage) {
            auto b = dev.buffers().create({bytes.size(), usage, rhi::MemoryDomain::CpuToGpu});
            REQUIRE(b);
            REQUIRE(dev.buffers().write(*b, 0, bytes));
            owned.push_back(*b);
            return *b;
        };
        gpu::FrameGpu frame{};
        frame.view = frame.proj = frame.viewProj = frame.invViewProj = glm::mat4{1.F};
        gpu::LightGpu light{};
        light.directionAndIntensity = {0, 0, -1, 12};
        light.colorAndShadowBias = {.8F, 1, 1.2F, 0};
        light.lightViewProj = glm::mat4{1.F};
        light.envParams = {0, 0, 1, 1.5F};
        auto fb = make(std::as_bytes(std::span{&frame, 1u}), rhi::BufferUsage::StorageBuffer);
        auto lb = make(std::as_bytes(std::span{&light, 1u}), rhi::BufferUsage::StorageBuffer);
        const std::array<render::PackedStaticVertex, 4> vertices{
            {{{-1, -1, .25F}}, {{0, -1, .25F}}, {{0, 1, .25F}}, {{-1, 1, .25F}}}};
        const std::array<std::uint32_t, 6> indices{0, 1, 2, 0, 2, 3};
        gpu::InstanceGpu instance{};
        instance.modelMatrix = glm::mat4{1.F};
        const auto vb = make(std::as_bytes(std::span{vertices}), rhi::BufferUsage::VertexBuffer);
        const auto ib = make(std::as_bytes(std::span{indices}), rhi::BufferUsage::IndexBuffer);
        const auto instances =
            make(std::as_bytes(std::span{&instance, 1u}), rhi::BufferUsage::StorageBuffer);
        const std::array<render::SceneDrawCommand, 1> draws{{{6, 1, 0, 0, 0}}};
        auto rb = dev.buffers().create(
            {16 * 16 * 8, rhi::BufferUsage::TransferDst, rhi::MemoryDomain::GpuToCpu});
        REQUIRE(rb);
        core::FrameLinearArena arena;
        render::RenderGraph graph;
        render::TransientBindingCache cache;
        auto command = dev.createCommandContext();
        REQUIRE(command);
        const render::RgBufferSyncState host{rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite};
        std::vector<std::vector<std::byte>> captures;
        for (int mode = 0; mode < 14; ++mode) {
            INFO("mode=" << mode);
            const bool withShadow = mode == 1 || mode == 2 || mode == 5 || mode == 6 || mode == 9 ||
                                    mode == 10 || mode == 11;
            const bool withEnvironment = (mode >= 3 && mode <= 8) || mode == 11;
            const bool direct = mode != 3 && mode != 4 && mode != 8;
            light.directionAndIntensity.w = direct ? 12.F : 0.F;
            light.lightViewProj = glm::mat4{1.F};
            if (mode == 10) {
                light.lightViewProj[3].x = 4.F;
            }
            frame.nearFarAndFlags.w = mode == 6 ? 6.F : 0.F;
            frame.view = glm::mat4{1.F};
            if (mode == 11) {
                frame.view[0][0] = -1.F;
                frame.view[2][2] = -1.F;
            }
            REQUIRE(dev.buffers().write(fb, 0, std::as_bytes(std::span{&frame, 1u})));
            REQUIRE(dev.buffers().write(lb, 0, std::as_bytes(std::span{&light, 1u})));
            REQUIRE(dev.beginFrame());
            arena.reset();
            graph.reset(arena);
            render::DeferredLightingInputs inputs{};
            inputs.frame = graph.importBuffer("Frame", dev.buffers(), fb, host);
            inputs.light = graph.importBuffer("Light", dev.buffers(), lb, host);
            inputs.pcfRadiusTexels = mode == 2 ? 0.F : 4.F;
            inputs.receiverDepthBias = mode == 9 ? .4F : 0.F;
            std::array<render::RgTexture, 5> targets{};
            const std::array formats{
                rhi::Format::Rgba8Unorm,
                rhi::Format::Rgba16Float,
                rhi::Format::Rg8Unorm,
                rhi::Format::Rgba16Float,
                rhi::Format::D32Sfloat};
            for (std::size_t i = 0; i < targets.size(); ++i) {
                auto d = makeColor2D(16, 16);
                d.format = formats[i];
                targets[i] =
                    graph.createTexture(core::NameId::fromString("GBuffer" + std::to_string(i)), d);
            }
            graph.addRasterPass<int>(
                "FixtureGBuffer",
                [&](render::RasterPassBuilder& b, int&) {
                    const std::array<rhi::ClearColorValue, 4> values{
                        {{{128.F / 255, 64.F / 255, 32.F / 255, 1}},
                         {{0, mode == 12 ? 1.F : 0.F, mode == 11 ? 1.F : -1.F, 0}},
                         {{64.F / 255, (mode == 13 ? 230.F : 153.F) / 255, 0, 0}},
                         {{.1F, .05F, .025F, mode == 4 ? 0.F : 1.F}}}};
                    for (std::uint32_t i = 0; i < 4; ++i) {
                        targets[i] = b.writeColor(
                            i, targets[i], rhi::LoadOp::Clear, rhi::StoreOp::Store, values[i]);
                    }
                    targets[4] = b.writeDepth(
                        targets[4],
                        rhi::LoadOp::Clear,
                        rhi::StoreOp::Store,
                        rhi::ClearDepthStencilValue{mode == 7 ? 0.F : .5F, 0});
                },
                [](render::RasterContext&, const int&) {});
            inputs.gbuffer = {targets[0], targets[1], targets[2], targets[3], targets[4]};
            render::SceneGeometryInputs geometry{};
            geometry.vertices = graph.importBuffer("Vertices", dev.buffers(), vb, host);
            geometry.indices = graph.importBuffer("Indices", dev.buffers(), ib, host);
            geometry.instances = graph.importBuffer("Instances", dev.buffers(), instances, host);
            geometry.vertexCount = 4;
            geometry.indexCount = 6;
            geometry.instanceCount = 1;
            geometry.directDraws = draws;
            render::DirectionalShadowView lightView{};
            lightView.resolution = 64;
            const glm::mat4 identity{1.F};
            std::memcpy(lightView.lightViewProj.data(), &identity, sizeof(identity));
            auto shadowDepth = shadow.addToGraph(graph, geometry, lightView);
            REQUIRE(shadowDepth);
            if (withShadow) {
                inputs.shadow = *shadowDepth;
            }
            if (withEnvironment) {
                auto cube = makeColor2D(1, 1);
                cube.type = rhi::ImageType::ImageCube;
                cube.arrayLayers = 6;
                auto irradiance = graph.createTexture("Irradiance", cube);
                cube.width = cube.height = 2;
                cube.mipLevels = 2;
                auto specular = graph.createTexture("Specular", cube);
                auto lut = graph.createTexture("BRDF", makeColor2D(1, 1));
                const auto clear = [&](render::RgTexture& image,
                                       std::uint32_t mip,
                                       std::uint32_t layer,
                                       std::array<float, 4> color) {
                    struct Data {
                        render::RgTransferTexture image;
                    };
                    graph.addTransferPass<Data>(
                        "EnvironmentFixture",
                        [&](render::TransferPassBuilder& b, Data& d) {
                            auto w = b.writeTexture(
                                image, render::RgSubresourceRange::mip(mip, layer, 1));
                            image = w.texture;
                            d.image = w.token;
                        },
                        [=](render::TransferContext& ctx, const Data& d) {
                            ctx.clearColorImage(
                                d.image,
                                rhi::ClearColorValue{color},
                                rhi::SubresourceRange{rhi::ImageAspect::Color, mip, 1, layer, 1});
                        });
                };
                for (std::uint32_t face = 0; face < 6; ++face) {
                    clear(
                        irradiance,
                        0,
                        face,
                        face == 4 ? std::array<float, 4>{.6F, .4F, .2F, 1}
                                  : std::array<float, 4>{.2F, .4F, .6F, 1});
                    clear(specular, 0, face, {1, 0, 0, 1});
                    clear(specular, 1, face, {0, 0, 1, 1});
                }
                clear(lut, 0, 0, {.5F, .1F, 0, 1});
                inputs.environment = render::LightingEnvironmentInputs{
                    irradiance, specular, lut, mode == 8 ? 3.14159265F : 0.F};
            }
            auto bad = inputs;
            bad.frame = {};
            CHECK_FALSE(lighting.addToGraph(graph, bad, {16, 16}));
            bad = inputs;
            bad.pcfRadiusTexels = std::numeric_limits<float>::quiet_NaN();
            CHECK_FALSE(lighting.addToGraph(graph, bad, {16, 16}));
            CHECK_FALSE(lighting.addToGraph(graph, inputs, {8, 16}));
            if (mode == 0) {
                bad = inputs;
                bad.light = {};
                CHECK_FALSE(lighting.addToGraph(graph, bad, {16, 16}));
                bad = inputs;
                bad.shadow = inputs.gbuffer.baseColor;
                CHECK_FALSE(lighting.addToGraph(graph, bad, {16, 16}));
                bad = inputs;
                bad.environment = render::LightingEnvironmentInputs{};
                CHECK_FALSE(lighting.addToGraph(graph, bad, {16, 16}));
                bad = inputs;
                bad.gbuffer.depth = inputs.gbuffer.normal;
                CHECK_FALSE(lighting.addToGraph(graph, bad, {16, 16}));
            }
            auto result = lighting.addToGraph(graph, inputs, {16, 16});
            REQUIRE(result);
            auto readback = graph.importBuffer(
                "HDRReadback",
                dev.buffers(),
                *rb,
                {},
                render::RgBufferSyncState{rhi::PipelineStage::Host, rhi::AccessFlags::HostRead});
            struct Copy {
                render::RgTransferTexture image;
                render::RgTransferBuffer buffer;
            };
            graph.addTransferPass<Copy>(
                "Readback",
                [&](render::TransferPassBuilder& b, Copy& d) {
                    d.image = b.readTexture(*result);
                    d.buffer = b.writeBuffer(readback).token;
                },
                [](render::TransferContext& ctx, const Copy& d) {
                    const rhi::BufferImageCopyRegion region{
                        0, 0, 0, rhi::ImageAspect::Color, 0, 0, 1, {0, 0, 0}, {16, 16, 1}};
                    ctx.copyImageToBuffer(d.image, d.buffer, std::span{&region, 1u});
                });
            REQUIRE(graph.compile());
            CHECK(graph.textureLifetime(*shadowDepth).alive == withShadow);
            auto sp = graph.executeAndSubmit(dev, **command, cache);
            REQUIRE(sp);
            dev.endFrame(*sp);
            REQUIRE(dev.queues().wait(*sp));
            REQUIRE(dev.buffers().invalidate(*rb));
            std::vector<std::byte> bytes(16 * 16 * 8);
            REQUIRE(dev.buffers().read(*rb, 0, bytes));
            // Independent CPU BRDF reference, using the quantized fixture values.
            for (int x : {0, 3, 7, 8, 12}) {
                INFO("probe x=" << x);
                const glm::vec3 base{128.F / 255, 64.F / 255, 32.F / 255};
                const float metal = 64.F / 255, rough = (mode == 13 ? 230.F : 153.F) / 255;
                const glm::vec3 n = glm::normalize(glm::vec3{0, mode == 12 ? 1.F : 0.F, -1}),
                                v = glm::normalize(-glm::vec3{
                                    2.F * (float(x) + .5F) / 16 - 1, 1 - 2.F * 8.5F / 16, .5F}),
                                l{0, 0, -1};
                const auto f0 = glm::mix(glm::vec3{.04F}, base, metal);
                glm::vec3 expected{.1F, .05F, .025F};
                if (direct) {
                    const auto half = glm::normalize(v + l);
                    const float nv = glm::dot(n, v), nh = glm::dot(n, half), vh = glm::dot(v, half),
                                nl = glm::dot(n, l), alpha = rough * rough, a2 = alpha * alpha;
                    const auto smith = [&](float c) {
                        return 2 * c / (c + std::sqrt(a2 + (1 - a2) * c * c));
                    };
                    const float d = (1 - nh * nh) + nh * nh * a2,
                                distribution = a2 / (3.14159265F * d * d);
                    const auto f = f0 + (1.F - f0) * std::pow(1 - vh, 5.F);
                    float visibility = 1;
                    if (withShadow && mode != 9 && mode != 10) {
                        float lit = 0;
                        for (int dx = -1; dx <= 1; ++dx) {
                            const float u =
                                (float(x) + .5F) / 16 + float(dx) * inputs.pcfRadiusTexels / 64;
                            lit += (u < 0 || u >= .5F) ? 1.F : 0.F;
                        }
                        visibility = lit / 3;
                    }
                    expected += visibility * glm::vec3{.8F, 1, 1.2F} * 12.F *
                                ((1 - metal) * (1.F - f) * base / 3.14159265F +
                                 distribution * smith(nl) * smith(nv) * f / (4 * nl * nv)) *
                                nl;
                }
                if (withEnvironment) {
                    const glm::vec3 irr =
                        mode == 8 ? glm::vec3{.6F, .4F, .2F} : glm::vec3{.2F, .4F, .6F};
                    const glm::vec3 prefiltered{1 - rough, 0, rough};
                    expected +=
                        1.5F * (irr * (mode == 4 ? 0.F : 1.F) * (1 - metal) * (1.F - f0) * base +
                                prefiltered * (f0 * .5F + .1F));
                }
                if (mode == 7) {
                    expected = {0, 0, 0};
                }
                for (std::size_t c = 0; c < 4; ++c) {
                    std::uint16_t bits = 0;
                    std::memcpy(&bits, bytes.data() + ((8 * 16 + x) * 4 + c) * 2, 2);
                    const auto actual = render::halfToFloat(bits);
                    const float wanted = c == 3 ? 1.F : expected[int(c)];
                    INFO("channel=" << c << " actual=" << actual << " expected=" << wanted);
                    CHECK(std::isfinite(actual));
                    CHECK(std::fabs(actual - wanted) < .004F + std::fabs(wanted) * .004F);
                }
            }
            captures.push_back(std::move(bytes));
        }
        CHECK(captures[5] == captures[6]);
        CHECK(captures[5] == captures[11]);
        // Independent inputs must produce distinct lighting, even when both backends agree.
        CHECK(captures[0] != captures[12]); // Only the normal changed.
        CHECK(captures[0] != captures[13]); // Only roughness changed.
        CHECK(captures[0] == captures[9]);
        CHECK(captures[0] == captures[10]);
        if (heapReference.empty()) {
            heapReference = captures;
        } else {
            CHECK(captures == heapReference);
        }
        // Prepared DeferredLightingPass rejects malformed inputs with field-level diagnostics
        // and accepts multi-mip environment cubes.
        {
            arena.reset();
            graph.reset(arena);
            const rhi::Extent2D checkExt{16u, 16u};
            auto makeTex = [&](const char* name, rhi::Format fmt, rhi::Extent2D ext) {
                render::RgTextureDesc d{};
                d.format = fmt;
                d.width = ext.width;
                d.height = ext.height;
                return graph.createTexture(name, d);
            };
            render::DeferredLightingInputs valid{};
            valid.frame = graph.createBuffer("Frame", {sizeof(gpu::FrameGpu)});
            valid.light = graph.createBuffer("Light", {sizeof(gpu::LightGpu)});
            valid.gbuffer.baseColor = makeTex("Base", rhi::Format::Rgba8Unorm, checkExt);
            valid.gbuffer.normal = makeTex("Normal", rhi::Format::Rgba16Float, checkExt);
            valid.gbuffer.material = makeTex("Mat", rhi::Format::Rg8Unorm, checkExt);
            valid.gbuffer.emissiveAo = makeTex("Emissive", rhi::Format::Rgba16Float, checkExt);
            valid.gbuffer.depth = makeTex("Depth", rhi::Format::D32Sfloat, checkExt);

            auto badNormal = valid;
            badNormal.gbuffer.normal = makeTex("BadNormal", rhi::Format::Rgba8Unorm, checkExt);
            const auto badNormalRes = lighting.addToGraph(graph, badNormal, checkExt);
            REQUIRE_FALSE(badNormalRes);
            CHECK(badNormalRes.error().category == core::ErrorCategory::InvalidArguments);
            CHECK(
                badNormalRes.error().message.find("DeferredLightingPass.gbuffer.normal") !=
                std::string::npos);

            auto badLocalLights = valid;
            badLocalLights.localLightCount = 2u;
            badLocalLights.localLights =
                graph.createBuffer("ShortLocalLights", {sizeof(gpu::LocalLightGpu) - 1u});
            const auto badLocalRes = lighting.addToGraph(graph, badLocalLights, checkExt);
            REQUIRE_FALSE(badLocalRes);
            CHECK(badLocalRes.error().category == core::ErrorCategory::InvalidArguments);
            CHECK(
                badLocalRes.error().message.find("DeferredLightingPass.localLights") !=
                std::string::npos);

            render::RgTextureDesc mipCubeDesc{};
            mipCubeDesc.type = rhi::ImageType::ImageCube;
            mipCubeDesc.format = rhi::Format::Rgba16Float;
            mipCubeDesc.width = 8u;
            mipCubeDesc.height = 8u;
            mipCubeDesc.mipLevels = 3u;
            mipCubeDesc.arrayLayers = 6u;
            auto envInputs = valid;
            envInputs.environment = render::LightingEnvironmentInputs{
                .irradiance = graph.createTexture("IrrMip", mipCubeDesc),
                .specular = graph.createTexture("SpecMip", mipCubeDesc),
                .brdf = makeTex("BrdfDepth", rhi::Format::D32Sfloat, {8u, 8u}),
                .rotationRadians = 0.F};
            const auto badBrdfRes = lighting.addToGraph(graph, envInputs, checkExt);
            REQUIRE_FALSE(badBrdfRes);
            CHECK(
                badBrdfRes.error().message.find("DeferredLightingPass.environment.brdf") !=
                std::string::npos);

            envInputs.environment->brdf = makeTex("BrdfOk", rhi::Format::Rg16Float, {8u, 8u});
            CHECK(lighting.addToGraph(graph, envInputs, checkExt).has_value());

            // Half-resolution screenSpaceAo must be rejected because render_deferred.frag uses
            // texelFetch at full-resolution pixel coordinates.
            auto badAo = valid;
            badAo.screenSpaceAo = makeTex("HalfResAo", rhi::Format::R8Unorm, {8u, 8u});
            const auto badAoRes = lighting.addToGraph(graph, badAo, checkExt);
            REQUIRE_FALSE(badAoRes);
            CHECK(badAoRes.error().category == core::ErrorCategory::InvalidArguments);
            CHECK(
                badAoRes.error().message.find("DeferredLightingPass.screenSpaceAo") !=
                std::string::npos);

            auto okAo = valid;
            okAo.screenSpaceAo = makeTex("FullResAo", rhi::Format::R8Unorm, checkExt);
            CHECK(lighting.addToGraph(graph, okAo, checkExt).has_value());
            graph.clear();
        }
        lighting.release(dev.binding());
        shadow.release(dev.binding());
        cache.clear(dev.binding());
        command->reset();
        for (auto b : owned) {
            REQUIRE(dev.buffers().destroy(b));
        }
        REQUIRE(dev.buffers().destroy(*rb));
        h.closeAndVerifyClean();
    }
}

TEST_CASE(
    "Skybox loads HDR and preserves foreground across camera and environment changes",
    "[render-skybox-background-parity]") {
    std::vector<std::vector<std::byte>> heapReference;
    for (auto backend :
         {rhi::BindingBackendPreference::Auto, rhi::BindingBackendPreference::DescriptorSet13}) {
        auto h = RgGpuHarness::open(
            backend == rhi::BindingBackendPreference::Auto ? "skybox-heap" : "skybox-set", backend);
        auto& dev = *h.device;
        REQUIRE(
            dev.binding().backend() == (backend == rhi::BindingBackendPreference::Auto
                                            ? rhi::BindingBackend::DescriptorHeap14
                                            : rhi::BindingBackend::DescriptorSet13));
        render::PassPrepareContext prep(dev);
        REQUIRE(prep.shaders().loadManifest(fs::path(AR_TEST_SHADER_DIR)));
        render::SkyboxPass skybox;
        REQUIRE(skybox.prepare(prep));
        auto frameBuffer = dev.buffers().create(
            {sizeof(gpu::FrameGpu), rhi::BufferUsage::StorageBuffer, rhi::MemoryDomain::CpuToGpu});
        REQUIRE(frameBuffer);
        auto depthBuffer = dev.buffers().create(
            {24 * 16 * 4, rhi::BufferUsage::TransferSrc, rhi::MemoryDomain::CpuToGpu});
        REQUIRE(depthBuffer);
        auto readback = dev.buffers().create(
            {24 * 16 * 8, rhi::BufferUsage::TransferDst, rhi::MemoryDomain::GpuToCpu});
        REQUIRE(readback);
        std::array<std::uint16_t, 16 * 16 * 4> pattern{};
        for (std::size_t y = 0; y < 16; ++y) {
            for (std::size_t x = 0; x < 16; ++x) {
                const auto offset = (y * 16 + x) * 4;
                pattern[offset + 1] = y < 8 ? 0x3c00 : 0x4000;
                pattern[offset + 2] = y < 8 ? 0x4000 : 0x3c00;
                pattern[offset + 3] = 0x3c00;
            }
        }
        auto patternBuffer = dev.buffers().create(
            {sizeof(pattern), rhi::BufferUsage::TransferSrc, rhi::MemoryDomain::CpuToGpu});
        REQUIRE(patternBuffer);
        REQUIRE(dev.buffers().write(*patternBuffer, 0, std::as_bytes(std::span{pattern})));
        const std::array<std::array<float, 4>, 6> colors{
            {{2, 0, 0, 1}, {0, 2, 0, 1}, {0, 0, 2, 1}, {2, 2, 0, 1}, {2, 0, 2, 1}, {0, 2, 2, 1}}};
        core::FrameLinearArena arena;
        render::RenderGraph graph;
        render::TransientBindingCache cache;
        auto command = dev.createCommandContext();
        REQUIRE(command);
        std::vector<std::vector<std::byte>> captures;
        for (int mode = 0; mode < 14; ++mode) {
            INFO("mode=" << mode);
            const std::uint32_t width = mode == 12 ? 24u : 16u, height = 16u;
            glm::vec3 camera = mode == 1 ? glm::vec3{10, 20, 30} : glm::vec3{0};
            glm::vec3 forward{0, 0, -1}, up{0, 1, 0};
            if (mode == 2) {
                forward = {1, 0, 0};
            }
            if (mode == 6) {
                forward = {0, 1, 0};
                up = {0, 0, 1};
            }
            if (mode == 7) {
                forward = {0, -1, 0};
                up = {0, 0, -1};
            }
            if (mode == 8) {
                forward = {-1, 0, 0};
            }
            gpu::FrameGpu frame{};
            frame.view = glm::lookAtRH(camera, camera + forward, up);
            frame.proj =
                glm::perspectiveRH_ZO(glm::radians(60.F), float(width) / float(height), 100.F, .1F);
            frame.viewProj = frame.proj * frame.view;
            frame.invViewProj = glm::inverse(frame.viewProj);
            frame.cameraPosAndTime = glm::vec4{camera, 0};
            frame.nearFarAndFlags.w = mode == 5 ? 4.F : 0.F;
            REQUIRE(dev.buffers().write(*frameBuffer, 0, std::as_bytes(std::span{&frame, 1u})));
            std::vector<float> depths(width * height);
            for (std::uint32_t y = 0; y < height; ++y) {
                for (std::uint32_t x = 0; x < width; ++x) {
                    depths[y * width + x] = mode == 10 || x >= width / 2 ? .5F : 0.F;
                }
            }
            REQUIRE(dev.buffers().write(*depthBuffer, 0, std::as_bytes(std::span{depths})));
            REQUIRE(dev.beginFrame());
            arena.reset();
            graph.reset(arena);
            const render::RgBufferSyncState host{
                rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite};
            render::SkyboxInputs inputs{};
            inputs.frame = graph.importBuffer("Frame", dev.buffers(), *frameBuffer, host);
            inputs.intensity = mode == 4 ? .5F : mode == 9 ? 0.F : mode == 13 ? 65504.F : 1.F;
            inputs.rotationRadians = mode == 3 ? glm::pi<float>() : 0.F;
            inputs.hdr = graph.createTexture("HDR", makeColor2D(width, height));
            graph.addRasterPass<int>(
                "PriorLighting",
                [&](render::RasterPassBuilder& b, int&) {
                    inputs.hdr = b.writeColor(
                        0,
                        inputs.hdr,
                        rhi::LoadOp::Clear,
                        rhi::StoreOp::Store,
                        rhi::ClearColorValue{{.25F, .5F, 2.F, .75F}});
                },
                [](render::RasterContext&, const int&) {});
            auto prior = inputs.hdr;
            inputs.depth = graph.createTexture("MainDepth", makeDepth2D(width, height));
            auto upload = graph.importBuffer("DepthBytes", dev.buffers(), *depthBuffer, host);
            struct Upload {
                render::RgTransferBuffer buffer;
                render::RgTransferTexture image;
            };
            graph.addTransferPass<Upload>(
                "FixtureDepth",
                [&](render::TransferPassBuilder& b, Upload& d) {
                    d.buffer = b.readBuffer(upload);
                    auto write = b.writeTexture(
                        inputs.depth,
                        render::RgSubresourceRange::mip(0, 0, 1, rhi::ImageAspect::Depth));
                    inputs.depth = write.texture;
                    d.image = write.token;
                },
                [=](render::TransferContext& ctx, const Upload& d) {
                    const rhi::BufferImageCopyRegion region{
                        0, 0, 0, rhi::ImageAspect::Depth, 0, 0, 1, {0, 0, 0}, {width, height, 1}};
                    ctx.copyBufferToImage(d.buffer, d.image, std::span{&region, 1u});
                });
            auto cube = makeColor2D(16, 16);
            cube.type = rhi::ImageType::ImageCube;
            cube.arrayLayers = 6;
            inputs.environment = graph.createTexture("SkyCube", cube);
            for (std::uint32_t face = 0; face < 5; ++face) {
                struct Clear {
                    render::RgTransferTexture image;
                };
                graph.addTransferPass<Clear>(
                    "FixtureFace",
                    [&](render::TransferPassBuilder& b, Clear& d) {
                        auto write = b.writeTexture(
                            inputs.environment, render::RgSubresourceRange::mip(0, face, 1));
                        inputs.environment = write.texture;
                        d.image = write.token;
                    },
                    [=](render::TransferContext& ctx, const Clear& d) {
                        ctx.clearColorImage(
                            d.image,
                            rhi::ClearColorValue{colors[face]},
                            rhi::SubresourceRange{rhi::ImageAspect::Color, 0, 1, face, 1});
                    });
            }
            const auto patternRg =
                graph.importBuffer("SkyPattern", dev.buffers(), *patternBuffer, host);
            graph.addTransferPass<Upload>(
                "FixturePattern",
                [&](render::TransferPassBuilder& b, Upload& d) {
                    d.buffer = b.readBuffer(patternRg);
                    auto write = b.writeTexture(
                        inputs.environment, render::RgSubresourceRange::mip(0, 5, 1));
                    inputs.environment = write.texture;
                    d.image = write.token;
                },
                [](render::TransferContext& ctx, const Upload& d) {
                    const rhi::BufferImageCopyRegion region{
                        0, 0, 0, rhi::ImageAspect::Color, 0, 5, 1, {0, 0, 0}, {16, 16, 1}};
                    ctx.copyBufferToImage(d.buffer, d.image, std::span{&region, 1u});
                });
            auto bad = inputs;
            bad.intensity = -1;
            CHECK_FALSE(skybox.addToGraph(graph, bad));
            bad = inputs;
            bad.rotationRadians = std::numeric_limits<float>::infinity();
            CHECK_FALSE(skybox.addToGraph(graph, bad));
            bad = inputs;
            bad.environment = inputs.depth;
            CHECK_FALSE(skybox.addToGraph(graph, bad));
            bad = inputs;
            bad.frame = {};
            CHECK_FALSE(skybox.addToGraph(graph, bad));
            auto output = mode == 11 ? std::expected<render::RgTexture, core::Error>{inputs.hdr}
                                     : skybox.addToGraph(graph, inputs);
            REQUIRE(output);
            auto rb = graph.importBuffer(
                "Readback",
                dev.buffers(),
                *readback,
                {},
                render::RgBufferSyncState{rhi::PipelineStage::Host, rhi::AccessFlags::HostRead});
            struct Copy {
                render::RgTransferTexture image;
                render::RgTransferBuffer buffer;
            };
            graph.addTransferPass<Copy>(
                "ReadHDR",
                [&](render::TransferPassBuilder& b, Copy& d) {
                    d.image = b.readTexture(*output);
                    d.buffer = b.writeBuffer(rb).token;
                },
                [=](render::TransferContext& ctx, const Copy& d) {
                    const rhi::BufferImageCopyRegion region{
                        0, 0, 0, rhi::ImageAspect::Color, 0, 0, 1, {0, 0, 0}, {width, height, 1}};
                    ctx.copyImageToBuffer(d.image, d.buffer, std::span{&region, 1u});
                });
            REQUIRE(graph.compile());
            CHECK(graph.textureLifetime(prior).alive);
            CHECK(graph.textureLifetime(inputs.environment).alive == (mode != 11));
            auto sp = graph.executeAndSubmit(dev, **command, cache);
            REQUIRE(sp);
            dev.endFrame(*sp);
            REQUIRE(dev.queues().wait(*sp));
            REQUIRE(dev.buffers().invalidate(*readback));
            std::vector<std::byte> bytes(width * height * 8);
            REQUIRE(dev.buffers().read(*readback, 0, bytes));
            // Foreground must retain every HDR byte, including non-unit alpha.
            const std::array<std::uint16_t, 4> old{0x3400, 0x3800, 0x4000, 0x3a00};
            for (std::uint32_t y = 0; y < height; ++y) {
                for (std::uint32_t x = 0; x < width; ++x) {
                    if (depths[y * width + x] != 0 || mode == 11) {
                        CHECK(std::memcmp(bytes.data() + (y * width + x) * 8, old.data(), 8) == 0);
                    }
                }
            }
            if (mode != 10 && mode != 11) {
                for (auto y : {height / 4, 3 * height / 4}) {
                    const auto x = width / 4;
                    int face = mode == 2   ? 0
                               : mode == 6 ? 2
                               : mode == 7 ? 3
                               : mode == 8 ? 1
                               : mode == 3 ? 4
                                           : 5;
                    auto expected = colors[std::size_t(face)];
                    if (face == 5) {
                        expected = y < height / 2 ? std::array<float, 4>{0, 1, 2, 1}
                                                  : std::array<float, 4>{0, 2, 1, 1};
                    }
                    for (std::size_t c = 0; c < 4; ++c) {
                        std::uint16_t bits;
                        std::memcpy(&bits, bytes.data() + ((y * width + x) * 4 + c) * 2, 2);
                        const auto actual = render::halfToFloat(bits);
                        const float wanted =
                            c == 3 ? 1.F : std::min(expected[c] * inputs.intensity, 65504.F);
                        INFO(
                            "y=" << y << " channel=" << c << " actual=" << actual
                                 << " expected=" << wanted);
                        CHECK(std::fabs(actual - wanted) < .002F);
                    }
                }
            }
            captures.push_back(std::move(bytes));
        }
        CHECK(captures[0] == captures[1]);
        CHECK(captures[0] == captures[5]);
        CHECK(captures[10] == captures[11]);
        if (heapReference.empty()) {
            heapReference = captures;
        } else {
            CHECK(captures == heapReference);
        }
        // Prepared SkyboxPass rejects malformed inputs with field-level diagnostics and
        // accepts multi-mip environment cubes.
        {
            arena.reset();
            graph.reset(arena);
            render::RgTextureDesc hdrDesc{};
            hdrDesc.format = rhi::Format::Rgba16Float;
            hdrDesc.width = 16u;
            hdrDesc.height = 16u;
            render::RgTextureDesc depthDesc = hdrDesc;
            depthDesc.format = rhi::Format::D32Sfloat;
            render::RgTextureDesc smallDepthDesc = depthDesc;
            smallDepthDesc.width = 8u;
            render::RgTextureDesc mipCubeDesc{};
            mipCubeDesc.type = rhi::ImageType::ImageCube;
            mipCubeDesc.format = rhi::Format::Rgba16Float;
            mipCubeDesc.width = 8u;
            mipCubeDesc.height = 8u;
            mipCubeDesc.mipLevels = 3u;
            mipCubeDesc.arrayLayers = 6u;

            render::SkyboxInputs valid{};
            valid.hdr = graph.createTexture("Hdr", hdrDesc);
            valid.depth = graph.createTexture("Depth", depthDesc);
            valid.environment = graph.createTexture("EnvMipCube", mipCubeDesc);
            valid.frame = graph.createBuffer("Frame", {sizeof(gpu::FrameGpu)});

            auto badDepth = valid;
            badDepth.depth = graph.createTexture("SmallDepth", smallDepthDesc);
            const auto badDepthRes = skybox.addToGraph(graph, badDepth);
            REQUIRE_FALSE(badDepthRes);
            CHECK(badDepthRes.error().category == core::ErrorCategory::InvalidArguments);
            CHECK(badDepthRes.error().message.find("SkyboxPass.depth") != std::string::npos);

            auto badFrame = valid;
            badFrame.frame = graph.createBuffer("ShortFrame", {sizeof(gpu::FrameGpu) - 4u});
            const auto badFrameRes = skybox.addToGraph(graph, badFrame);
            REQUIRE_FALSE(badFrameRes);
            CHECK(badFrameRes.error().message.find("SkyboxPass.frame") != std::string::npos);

            auto badIntensity = valid;
            badIntensity.intensity = -1.F;
            const auto badIntRes = skybox.addToGraph(graph, badIntensity);
            REQUIRE_FALSE(badIntRes);
            CHECK(badIntRes.error().message.find("SkyboxPass.intensity") != std::string::npos);

            CHECK(skybox.addToGraph(graph, valid).has_value());
            graph.clear();
        }
        skybox.release(dev.binding());
        cache.clear(dev.binding());
        command->reset();
        for (auto b : {*frameBuffer, *depthBuffer, *patternBuffer, *readback}) {
            REQUIRE(dev.buffers().destroy(b));
        }
        h.closeAndVerifyClean();
    }
}

TEST_CASE(
    "Local point and spot lights match analytical KHR_lights_punctual BRDF across 64->0->1 and "
    "Set/Heap parity",
    "[render-local-lights-parity]") {
    constexpr std::uint32_t kSize = 64u;
    constexpr std::uint64_t kHdrBytes = std::uint64_t{kSize} * kSize * 8u;
    constexpr float kPi = 3.14159265358979323846F;

    auto makeQuadMesh = []() {
        auto mesh = std::make_shared<ar::assets::StaticMesh>();
        mesh->vertices = {
            {{-1.F, -1.F, 0.5F}, {0.F, 0.F}},
            {{1.F, -1.F, 0.5F}, {1.F, 0.F}},
            {{1.F, 1.F, 0.5F}, {1.F, 1.F}},
            {{-1.F, 1.F, 0.5F}, {0.F, 1.F}}};
        mesh->indices = {0u, 1u, 2u, 0u, 2u, 3u};
        mesh->normals = {{0.F, 0.F, -1.F}, {0.F, 0.F, -1.F}, {0.F, 0.F, -1.F}, {0.F, 0.F, -1.F}};
        mesh->width = 1u;
        mesh->height = 1u;
        mesh->rgba = {255u, 255u, 255u, 255u};
        mesh->material.baseColorFactor = {1.F, 1.F, 1.F, 1.F};
        mesh->material.metallicFactor = 0.F;
        mesh->material.roughnessFactor = 1.F;
        return mesh;
    };

    auto evalRefPixel = [&](std::uint32_t px,
                            std::uint32_t py,
                            float dirIntensity,
                            const std::vector<render::LocalLight>& localLights) -> glm::vec3 {
        const float ndcX = 2.F * (float(px) + 0.5F) / float(kSize) - 1.F;
        const float ndcY = 2.F * (float(py) + 0.5F) / float(kSize) - 1.F;
        const glm::vec3 worldPos(ndcX, -ndcY, 0.5F);
        const glm::vec3 N(0.F, 0.F, -1.F);
        const glm::vec3 V = glm::normalize(-worldPos);
        const float nv = std::max(glm::dot(N, V), 1.0e-4F);
        const glm::vec3 f0(0.04F);
        const float alpha = 1.F;
        const float a2 = alpha * alpha;
        const auto smithG1 = [&](float c) {
            return 2.F * c / (c + std::sqrt(a2 + (1.F - a2) * c * c));
        };
        const auto evalBrdf = [&](const glm::vec3& L, const glm::vec3& rad) -> glm::vec3 {
            const float nl = glm::dot(N, L);
            if (nl <= 0.F) {
                return glm::vec3(0.F);
            }
            const glm::vec3 hSum = V + L;
            const float h2 = glm::dot(hSum, hSum);
            const glm::vec3 H = h2 > 1.0e-8F ? (hSum / std::sqrt(h2)) : N;
            const float nh = std::clamp(glm::dot(N, H), 0.F, 1.F);
            const float vh = std::clamp(glm::dot(V, H), 0.F, 1.F);
            const float d = (1.F - nh * nh) + nh * nh * a2;
            const float D = a2 / (kPi * d * d);
            const float G = smithG1(nl) * smithG1(nv);
            const glm::vec3 F = f0 + (glm::vec3(1.F) - f0) * std::pow(1.F - vh, 5.F);
            const glm::vec3 diff = (glm::vec3(1.F) - F) / kPi;
            const glm::vec3 spec = D * G * F / std::max(4.F * nl * nv, 1.0e-5F);
            return rad * nl * (diff + spec);
        };

        glm::vec3 total(0.F);
        if (dirIntensity > 0.F) {
            total += evalBrdf(glm::vec3(0.F, 0.F, -1.F), glm::vec3(dirIntensity));
        }
        for (const auto& l : localLights) {
            if (!l.enabled || l.intensity <= 0.F || l.range <= 0.F) {
                continue;
            }
            const glm::vec3 lPos(l.worldPosition[0], l.worldPosition[1], l.worldPosition[2]);
            const glm::vec3 toLight = lPos - worldPos;
            const float distSq = glm::dot(toLight, toLight);
            if (distSq >= l.range * l.range) {
                continue;
            }
            const float dist = std::sqrt(distSq);
            const glm::vec3 L = dist > 1.0e-5F ? (toLight / dist) : N;
            const float ratio = dist / l.range;
            const float r2 = ratio * ratio;
            const float w = std::clamp(1.F - r2 * r2, 0.F, 1.F);
            float atten = (w * w) / std::max(distSq, 1.0e-4F);
            if (l.kind == render::LocalLightKind::Spot) {
                const glm::vec3 sDir = glm::normalize(
                    glm::vec3(l.worldDirection[0], l.worldDirection[1], l.worldDirection[2]));
                const float cosInner = std::cos(l.innerConeRadians);
                const float cosOuter = std::cos(l.outerConeRadians);
                const float cd = glm::dot(sDir, -L);
                const float ang =
                    std::clamp((cd - cosOuter) / std::max(cosInner - cosOuter, 1.0e-4F), 0.F, 1.F);
                atten *= ang * ang;
            }
            if (atten <= 0.F) {
                continue;
            }
            const glm::vec3 color(l.color[0], l.color[1], l.color[2]);
            total += evalBrdf(L, color * (l.intensity * atten));
        }
        return glm::clamp(total, glm::vec3(0.F), glm::vec3(65504.F));
    };

    const auto quadMesh = makeQuadMesh();
    std::vector<std::vector<std::byte>> heapCaptures;
    for (auto backend :
         {rhi::BindingBackendPreference::Auto, rhi::BindingBackendPreference::DescriptorSet13}) {
        auto h = RgGpuHarness::open(
            backend == rhi::BindingBackendPreference::Auto ? "local-lights-heap"
                                                           : "local-lights-set",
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
        outDesc.debugName = "LocalLightsOut";
        auto outputImage = dev.images().create(outDesc);
        REQUIRE(outputImage);

        auto lightBuf = dev.buffers().create(
            {sizeof(gpu::LightGpu), rhi::BufferUsage::StorageBuffer, rhi::MemoryDomain::CpuToGpu});
        REQUIRE(lightBuf);
        auto rb = dev.buffers().create(
            {kHdrBytes, rhi::BufferUsage::TransferDst, rhi::MemoryDomain::GpuToCpu});
        REQUIRE(rb);

        render::StaticRenderInput input{};
        render::StaticDraw draw{};
        draw.objectId = 1u;
        draw.mesh = quadMesh;
        draw.materialId = 1u;
        const glm::mat4 identity{1.F};
        std::memcpy(draw.modelMatrix.data(), &identity, 64u);
        input.draws.push_back(draw);
        auto worldRes = render::RenderWorld::create(dev, input);
        REQUIRE(worldRes);
        auto world = std::move(*worldRes);

        auto renderAndReadHdr = [&](float dirIntensity,
                                    const std::vector<render::LocalLight>& lights) {
            render::StaticSceneDelta delta{};
            delta.localLights = lights;
            REQUIRE(world->applyDelta(delta));

            gpu::LightGpu dirLight{};
            dirLight.directionAndIntensity = {0.F, 0.F, -1.F, dirIntensity};
            dirLight.colorAndShadowBias = {1.F, 1.F, 1.F, 0.F};
            dirLight.lightViewProj = identity;
            dirLight.envParams = {0.F, 0.F, 0.F, 1.F};
            REQUIRE(dev.buffers().write(*lightBuf, 0u, std::as_bytes(std::span{&dirLight, 1u})));

            REQUIRE((*renderer)->prepareFrame());
            const auto slot = dev.frameClock().currentFrameSlot();
            auto done = dev.queues().refreshCompletedValues();
            REQUIRE(done);
            auto worldFrame = world->prepareFrame(slot, {}, *done);
            REQUIRE(worldFrame);
            CHECK(worldFrame->localLightCount == static_cast<std::uint32_t>(lights.size()));
            CHECK(worldFrame->localLights.valid() == !lights.empty());

            const auto mainDraws =
                render::cpuCullReference(world->instances(false), identity, 4u).commands;
            auto& graph = (*renderer)->graph();
            const render::RgBufferSyncState host{
                rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite};
            auto geom = worldFrame->import(graph, dev, mainDraws, {}, 4u);

            render::RenderPipelineInputs pipeInputs{};
            pipeInputs.geometry = geom.main;
            pipeInputs.light = graph.importBuffer("DirLight", dev.buffers(), *lightBuf, host);
            if (worldFrame->localLightCount > 0u && worldFrame->localLights.valid()) {
                const render::RgBufferSyncState ready{
                    rhi::PipelineStage::AllCommands, rhi::AccessFlags::MemoryRead};
                pipeInputs.localLights = graph.importBuffer(
                    "LocalLightsGpu", dev.buffers(), worldFrame->localLights, ready);
                pipeInputs.localLightCount = worldFrame->localLightCount;
            }

            render::ViewDesc view{};
            view.renderExtent = {kSize, kSize};
            view.output.extent = {kSize, kSize};
            view.output.format = rhi::Format::Rgba8Unorm;
            view.output.isSrgbFormat = false;
            view.output.image = *outputImage;
            view.output.finalLayout = rhi::ImageLayout::TransferSrc;
            view.config.enableGpuCull = false;
            view.config.enableShadows = false;
            view.config.enableIbl = false;
            view.config.enableSkybox = false;
            view.config.enableOverlay = false;
            view.config.postProcess.bloom.enabled = false;
            view.config.postProcess.fxaa.enabled = false;

            auto out = (*renderer)->renderView(view, pipeInputs);
            INFO((out ? "rendered" : out.error().message));
            REQUIRE(out);

            auto readbackBuf = graph.importBuffer(
                "LocalLightsReadback",
                dev.buffers(),
                *rb,
                {},
                render::RgBufferSyncState{rhi::PipelineStage::Host, rhi::AccessFlags::HostRead});
            struct Copy {
                render::RgTransferTexture hdr;
                render::RgTransferBuffer dst;
            };
            graph.addTransferPass<Copy>(
                "LocalLightsReadbackPass",
                [&](render::TransferPassBuilder& b, Copy& d) {
                    d.hdr = b.readTexture(out->hdr);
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
                    ctx.copyImageToBuffer(d.hdr, d.dst, std::span{&rHdr, 1u});
                });

            std::vector<rhi::QueueWait> waits;
            if (worldFrame->ready.valid()) {
                waits.push_back({worldFrame->ready, rhi::PipelineStage::AllCommands});
            }
            auto sp = (*renderer)->endFrame(nullptr, waits);
            REQUIRE(sp);
            world->onSubmitted(*sp);
            REQUIRE(dev.queues().wait(*sp));
            REQUIRE(dev.buffers().invalidate(*rb));
            std::vector<std::byte> bytes(kHdrBytes);
            REQUIRE(dev.buffers().read(*rb, 0u, bytes));
            return bytes;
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

        // Pass 1: Zero local lights regression (directional-only baseline).
        const auto p1Zero = renderAndReadHdr(3.F, {});
        backendCaptures.push_back(p1Zero);
        checkRgb(sampleHdr(p1Zero, 32u, 32u), evalRefPixel(32u, 32u, 3.F, {}));

        // Pass 2: Point light range attenuation, exact 0 outside range, disabled light = 0,
        // and d -> 0 finite singularity guard.
        render::LocalLight ptMain{};
        ptMain.objectId = 10u;
        ptMain.kind = render::LocalLightKind::Point;
        ptMain.worldPosition = {0.F, 0.F, -0.5F};
        ptMain.color = {1.F, 0.5F, 0.25F};
        ptMain.intensity = 10.F;
        ptMain.range = 1.15F;
        ptMain.enabled = true;

        render::LocalLight ptDisabled = ptMain;
        ptDisabled.objectId = 11u;
        ptDisabled.worldPosition = {0.F, 0.F, 0.49F};
        ptDisabled.intensity = 500.F;
        ptDisabled.enabled = false;

        render::LocalLight ptOnSurface{};
        ptOnSurface.objectId = 12u;
        ptOnSurface.kind = render::LocalLightKind::Point;
        ptOnSurface.worldPosition = {-0.5F, 0.5F, 0.5F};
        ptOnSurface.color = {0.F, 1.F, 0.F};
        ptOnSurface.intensity = 0.005F;
        ptOnSurface.range = 0.20F;
        ptOnSurface.enabled = true;

        const std::vector<render::LocalLight> pass2Lights{ptMain, ptDisabled, ptOnSurface};
        const auto p2Point = renderAndReadHdr(0.F, pass2Lights);
        backendCaptures.push_back(p2Point);
        checkRgb(sampleHdr(p2Point, 32u, 32u), evalRefPixel(32u, 32u, 0.F, pass2Lights));
        checkRgb(sampleHdr(p2Point, 2u, 2u), glm::vec3(0.F), 1.0e-4F);
        const glm::vec3 onSurfRgb = sampleHdr(p2Point, 16u, 16u);
        CHECK(std::isfinite(onSurfRgb.r));
        CHECK(std::isfinite(onSurfRgb.g));
        CHECK(std::isfinite(onSurfRgb.b));

        // Pass 3: Spot light cone boundaries (on-axis inside inner, mid-penumbra, outside outer)
        // plus tilted world direction.
        render::LocalLight spCenter{};
        spCenter.objectId = 20u;
        spCenter.kind = render::LocalLightKind::Spot;
        spCenter.worldPosition = {0.F, 0.F, -0.5F};
        spCenter.worldDirection = {0.F, 0.F, 1.F};
        spCenter.color = {0.2F, 0.8F, 1.F};
        spCenter.intensity = 12.F;
        spCenter.range = 5.F;
        spCenter.innerConeRadians = 15.F * kPi / 180.F;
        spCenter.outerConeRadians = 35.F * kPi / 180.F;
        spCenter.enabled = true;

        const std::vector<render::LocalLight> pass3Lights{spCenter};
        const auto p3Spot = renderAndReadHdr(0.F, pass3Lights);
        backendCaptures.push_back(p3Spot);
        const glm::vec3 spotAxis = sampleHdr(p3Spot, 32u, 32u);
        const glm::vec3 spotPenumbra = sampleHdr(p3Spot, 44u, 32u);
        const glm::vec3 spotOutside = sampleHdr(p3Spot, 60u, 32u);
        checkRgb(spotAxis, evalRefPixel(32u, 32u, 0.F, pass3Lights));
        checkRgb(spotPenumbra, evalRefPixel(44u, 32u, 0.F, pass3Lights));
        checkRgb(spotOutside, glm::vec3(0.F), 1.0e-4F);
        CHECK(spotAxis.b > spotPenumbra.b);
        CHECK(spotPenumbra.b > 0.05F);

        // Pass 4: 64 local lights live GPU linear sum.
        std::vector<render::LocalLight> lights64;
        lights64.reserve(render::kMaxLocalLights);
        for (std::uint32_t i = 0u; i < render::kMaxLocalLights; ++i) {
            render::LocalLight l{};
            l.objectId = 100u + i;
            l.kind = render::LocalLightKind::Point;
            l.worldPosition = {0.F, 0.F, -0.5F};
            l.color = {1.F, 1.F, 1.F};
            l.intensity = 0.25F;
            l.range = 3.F;
            l.enabled = true;
            lights64.push_back(l);
        }
        const auto p4All64 = renderAndReadHdr(0.F, lights64);
        backendCaptures.push_back(p4All64);
        checkRgb(sampleHdr(p4All64, 32u, 32u), evalRefPixel(32u, 32u, 0.F, lights64), 0.05F);

        // Pass 5: 64 -> 0 live transition drops output to exact 0.
        const auto p5Cleared = renderAndReadHdr(0.F, {});
        backendCaptures.push_back(p5Cleared);
        checkRgb(sampleHdr(p5Cleared, 32u, 32u), glm::vec3(0.F), 1.0e-4F);

        // Pass 6: 0 -> 1 live transition matches single light analytically.
        render::LocalLight singleLight{};
        singleLight.objectId = 200u;
        singleLight.kind = render::LocalLightKind::Point;
        singleLight.worldPosition = {0.F, 0.F, -0.5F};
        singleLight.color = {0.5F, 1.F, 0.25F};
        singleLight.intensity = 8.F;
        singleLight.range = 3.F;
        singleLight.enabled = true;
        const std::vector<render::LocalLight> pass6Lights{singleLight};
        const auto p6One = renderAndReadHdr(0.F, pass6Lights);
        backendCaptures.push_back(p6One);
        checkRgb(sampleHdr(p6One, 32u, 32u), evalRefPixel(32u, 32u, 0.F, pass6Lights));

        if (heapCaptures.empty()) {
            heapCaptures = std::move(backendCaptures);
        } else {
            CHECK(backendCaptures == heapCaptures);
        }

        REQUIRE((*renderer)->close());
        renderer->reset();
        world.reset();
        REQUIRE(dev.images().destroy(*outputImage));
        REQUIRE(dev.buffers().destroy(*lightBuf));
        REQUIRE(dev.buffers().destroy(*rb));
        h.closeAndVerifyClean();
    }
}

TEST_CASE(
    "E4b 4-cascade CSM produces 2DArray depth, per-cascade cull, off-screen/mask/transparent "
    "shadows, BindingTrace, and Heap/Set parity",
    "[render-csm-parity]") {
    const auto makeBoxMesh = [](float hx,
                                float hy,
                                float hz,
                                std::uint32_t texW,
                                std::uint32_t texH,
                                std::vector<std::uint8_t> rgba,
                                ar::assets::AlphaMode alphaMode,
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
        constexpr std::array<std::array<float, 2>, 4> kUvs{{
            {0.F, 0.F},
            {1.F, 0.F},
            {1.F, 1.F},
            {0.F, 1.F},
        }};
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
        mesh->width = texW;
        mesh->height = texH;
        mesh->rgba = std::move(rgba);
        mesh->material.baseColorFactor = {1.F, 1.F, 1.F, 1.F};
        mesh->material.metallicFactor = 0.F;
        mesh->material.roughnessFactor = 0.9F;
        mesh->material.alphaMode = alphaMode;
        mesh->material.alphaCutoff = 0.5F;
        mesh->material.doubleSided = doubleSided;
        return mesh;
    };

    const auto makeTransform = [](float tx, float ty, float tz) {
        return std::array<float, 16>{
            1.F, 0.F, 0.F, 0.F, 0.F, 1.F, 0.F, 0.F, 0.F, 0.F, 1.F, 0.F, tx, ty, tz, 1.F};
    };

    const auto makeSolidRgba = [](std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a) {
        std::vector<std::uint8_t> rgba(4u * 4u * 4u);
        for (std::size_t i = 0u; i < 16u; ++i) {
            rgba[i * 4u + 0u] = r;
            rgba[i * 4u + 1u] = g;
            rgba[i * 4u + 2u] = b;
            rgba[i * 4u + 3u] = a;
        }
        return rgba;
    };

    // 16x16 cutout texture: transparent hole in central [4..11]^2, opaque border elsewhere.
    std::vector<std::uint8_t> maskRgba(16u * 16u * 4u);
    for (std::uint32_t y = 0u; y < 16u; ++y) {
        for (std::uint32_t x = 0u; x < 16u; ++x) {
            const bool hole = (x >= 4u && x < 12u && y >= 4u && y < 12u);
            const std::size_t off = (static_cast<std::size_t>(y) * 16u + x) * 4u;
            maskRgba[off + 0u] = 220u;
            maskRgba[off + 1u] = 220u;
            maskRgba[off + 2u] = 220u;
            maskRgba[off + 3u] = hole ? 0u : 255u;
        }
    }

    const auto whiteRgba = makeSolidRgba(220u, 220u, 220u, 255u);
    const auto blendRgba = makeSolidRgba(200u, 220u, 240u, 150u);

    render::StaticRenderInput scene{};
    // 1. Large ground plane covering Cascades 0..3 and beyond maxShadowDistance=45m (z in [-80,
    // 0]).
    scene.draws.push_back(
        {1u,
         makeTransform(0.F, -0.5F, -40.F),
         makeBoxMesh(40.F, 0.5F, 40.F, 4u, 4u, whiteRgba, ar::assets::AlphaMode::Opaque),
         true});
    // 2. Off-screen upstream caster strictly BEHIND camera (z in [0.7, 4.3] > 0) at (-2, 6.5, 2.5).
    // Casts shadow onto both floor at (-2, 0, -5) (z in [-6.3, -1.7]) and transparent strip at (-2,
    // 0.8, -5).
    scene.draws.push_back(
        {2u,
         makeTransform(-2.F, 6.5F, 2.5F),
         makeBoxMesh(1.2F, 0.5F, 1.8F, 4u, 4u, whiteRgba, ar::assets::AlphaMode::Opaque),
         true});
    // 3. Opaque caster in Cascade 2 at (x=-8, y=4, z=-26) -> shadow at (-8, 0, -30) in C2.
    scene.draws.push_back(
        {3u,
         makeTransform(-8.F, 4.F, -26.F),
         makeBoxMesh(2.0F, 1.0F, 2.0F, 4u, 4u, whiteRgba, ar::assets::AlphaMode::Opaque),
         true});
    // 4. Alpha Mask cutout caster at (x=0, y=2, z=-3) -> shadow at (0, 0, -5) with lit center hole.
    scene.draws.push_back(
        {4u,
         makeTransform(0.F, 2.F, -3.F),
         makeBoxMesh(1.5F, 0.05F, 1.5F, 16u, 16u, maskRgba, ar::assets::AlphaMode::Mask, true),
         true});
    // 5. Far caster past maxShadowDistance=45 at (-12, 4, -56) -> shadow would land at (-12, 0,
    // -60).
    scene.draws.push_back(
        {5u,
         makeTransform(-12.F, 4.F, -56.F),
         makeBoxMesh(2.5F, 1.0F, 2.5F, 4u, 4u, whiteRgba, ar::assets::AlphaMode::Opaque),
         true});
    // 6. Blend transparent non-caster at (+3, 2, -3) -> floor at (+3, 0, -5) must stay sunlit.
    scene.draws.push_back(
        {6u,
         makeTransform(3.F, 2.F, -3.F),
         makeBoxMesh(0.8F, 0.05F, 0.8F, 4u, 4u, blendRgba, ar::assets::AlphaMode::Blend, true),
         true});
    // 7. Blend transparent receiver strip at z=-5 spanning shadowed x=-2 and sunlit x=+2.
    scene.draws.push_back(
        {7u,
         makeTransform(0.F, 0.8F, -5.0F),
         makeBoxMesh(2.8F, 0.45F, 0.05F, 4u, 4u, blendRgba, ar::assets::AlphaMode::Blend, true),
         true});

    const auto sceneBounds = render::computeSceneWorldBounds(scene);
    REQUIRE(sceneBounds.has_value());

    render::DirectionalLight dirLight{};
    dirLight.direction = {0.F, -0.7071068F, -0.7071068F};
    dirLight.color = {1.F, 1.F, 1.F};
    dirLight.intensity = 6.0F;
    dirLight.castShadows = true;
    const auto singleShadowView = render::buildDirectionalShadowView(*sceneBounds, dirLight);
    REQUIRE(singleShadowView.has_value());

    render::StaticCamera sc{};
    sc.position = {0.F, 4.F, 0.F};
    sc.orientation = {0.F, 0.F, 0.F, 1.F};
    sc.verticalFovRadians = 1.5707963F; // 90 deg -> tan(fov/2) = 1.0
    sc.nearPlane = 0.5F;
    sc.farPlane = 200.F;

    constexpr std::uint32_t kSize = 128u;
    const auto baseCamera = render::buildCameraData(sc, {kSize, kSize});
    REQUIRE(baseCamera.has_value());

    std::vector<std::uint8_t> heapCsmPixels;
    std::vector<std::uint8_t> heapTintPixels;

    for (auto backend :
         {rhi::BindingBackendPreference::Auto, rhi::BindingBackendPreference::DescriptorSet13}) {
        auto h = RgGpuHarness::open(
            backend == rhi::BindingBackendPreference::Auto ? "csm-heap" : "csm-set", backend);
        auto& dev = *h.device;

        auto renderer = render::Renderer::create(dev, fs::path(AR_TEST_SHADER_DIR));
        REQUIRE(renderer);
        REQUIRE((*renderer)->prepareOutput(rhi::Format::Rgba8Unorm));
        auto world = render::RenderWorld::create(dev, scene);
        REQUIRE(world);

        auto makeOutImage = [&](std::uint32_t w, std::uint32_t hPx) {
            rhi::ImageDesc d{};
            d.format = rhi::Format::Rgba8Unorm;
            d.width = w;
            d.height = hPx;
            d.usage = rhi::ImageUsage::ColorAttachment | rhi::ImageUsage::Sampled |
                      rhi::ImageUsage::TransferSrc;
            auto img = dev.images().create(d);
            REQUIRE(img);
            return *img;
        };
        auto outImg = makeOutImage(kSize, kSize);
        auto readback = dev.buffers().create(
            {static_cast<std::uint64_t>(kSize) * kSize * 4u,
             rhi::BufferUsage::TransferDst,
             rhi::MemoryDomain::GpuToCpu});
        REQUIRE(readback);

        const auto renderFrame = [&](render::DirectionalShadowMode mode,
                                     bool useGpuCull,
                                     render::TransparencyMode transMode,
                                     bool visualizeCascades,
                                     render::DebugViewMode debugView,
                                     std::uint32_t debugLayer,
                                     float blendFraction,
                                     bool applyJitter,
                                     render::BindingTraceSession* trace,
                                     render::RenderPipelineOutputs* outPipe = nullptr,
                                     std::vector<std::string>* outPassNames = nullptr) {
            render::ViewWorkInput input{};
            input.camera = *baseCamera;
            if (applyJitter) {
                input.camera = render::applyCameraJitter(
                    *baseCamera, {kSize, kSize}, render::halton23JitterPixels(3u, 8u));
            }
            input.lighting.legacyViewSpace = false;
            input.lighting.directionWorld = dirLight.direction;
            input.lighting.color = dirLight.color;
            input.lighting.intensity = dirLight.intensity;
            input.lighting.shadowEnabled = (mode != render::DirectionalShadowMode::Off);
            input.lighting.lightViewProj = singleShadowView->lightViewProj;
            input.lighting.normalBias = 0.02F;
            input.lighting.depthBias = 0.0005F;
            input.lighting.pcfRadiusTexels = 1.0F;
            input.transparencyMode = transMode;
            input.useGpuCull = useGpuCull;
            input.shadowsPipelineEnabled = (mode != render::DirectionalShadowMode::Off);
            input.shadowResolution = 512u;
            input.shadowSettings.mode = mode;
            input.shadowSettings.resolution = 512u;
            input.shadowSettings.cascadeCount = 4u;
            input.shadowSettings.maxDistance = 45.0F;
            input.shadowSettings.splitLambda = 0.75F;
            input.shadowSettings.cascadeBlendFraction = blendFraction;
            input.shadowSettings.farFadeFraction = 0.15F;
            input.shadowSettings.csmNormalBiasTexels = 1.5F;
            input.shadowSettings.depthBias = 0.0005F;
            input.shadowSettings.pcfRadiusTexels = 1.0F;
            input.shadowSettings.visualizeCascades = visualizeCascades;
            input.shadowSettings.debugLayer = debugLayer;
            input.sceneBounds = *sceneBounds;
            input.indirectCapacity = 128u;
            input.renderExtent = {kSize, kSize};
            input.exposureEV = 0.0F;
            input.debugView = debugView;

            auto rf = render::RenderFrame::begin(**renderer);
            REQUIRE(rf);
            if (trace != nullptr) {
                (*renderer)->graph().setBindingTrace(trace);
            }
            REQUIRE(rf->prepareWorld(**world, input));
            auto pv = rf->prepareView(input);
            REQUIRE(pv);

            render::RenderOutputTarget target{};
            target.image = outImg;
            target.format = rhi::Format::Rgba8Unorm;
            target.extent = {kSize, kSize};
            target.finalLayout = rhi::ImageLayout::TransferSrc;
            target.isSrgbFormat = false;
            auto pipeOut = rf->appendSceneView(target, *pv);
            REQUIRE(pipeOut);
            if (outPipe != nullptr) {
                *outPipe = *pipeOut;
            }

            // Append readback copy in the same graph.
            auto& graph = (*renderer)->graph();
            const render::RgBufferSyncState hostRead{
                rhi::PipelineStage::Host, rhi::AccessFlags::HostRead};
            auto dstBuf = graph.importBuffer("CsmReadback", dev.buffers(), *readback, {}, hostRead);
            struct CopyData {
                render::RgTransferTexture src{};
                render::RgTransferBuffer dst{};
            };
            graph.addTransferPass<CopyData>(
                "CsmCopyOut",
                [&](render::TransferPassBuilder& b, CopyData& d) {
                    d.src = b.readTexture(pipeOut->color);
                    d.dst = b.writeBuffer(dstBuf).token;
                },
                [](render::TransferContext& ctx, const CopyData& d) {
                    const rhi::BufferImageCopyRegion region{
                        0u,
                        0u,
                        0u,
                        rhi::ImageAspect::Color,
                        0u,
                        0u,
                        1u,
                        {0, 0, 0},
                        {kSize, kSize, 1u}};
                    ctx.copyImageToBuffer(d.src, d.dst, std::span{&region, 1u});
                },
                render::RgPassFlags::SideEffect);

            auto sp = rf->submit();
            REQUIRE(sp);
            if (outPassNames != nullptr && trace != nullptr) {
                outPassNames->clear();
                if (const auto s = trace->latestSnapshot(); s.has_value()) {
                    for (const auto& p : s->passes) {
                        outPassNames->push_back(p.passName);
                    }
                }
            }
            if (trace != nullptr) {
                (*renderer)->graph().setBindingTrace(nullptr);
            }
            REQUIRE(dev.queues().wait(*sp));

            std::vector<std::uint8_t> pixels(static_cast<std::size_t>(kSize) * kSize * 4u);
            REQUIRE(dev.buffers().read(*readback, 0u, std::as_writable_bytes(std::span{pixels})));
            return pixels;
        };

        const auto pixelLuma =
            [](const std::vector<std::uint8_t>& px, std::uint32_t x, std::uint32_t y) {
                const std::size_t off = (static_cast<std::size_t>(y) * kSize + x) * 4u;
                return (0.299F * px[off] + 0.587F * px[off + 1u] + 0.114F * px[off + 2u]) / 255.0F;
            };
        const auto pixelRgb =
            [](const std::vector<std::uint8_t>& px, std::uint32_t x, std::uint32_t y) {
                const std::size_t off = (static_cast<std::size_t>(y) * kSize + x) * 4u;
                return std::array<std::uint8_t, 3>{px[off], px[off + 1u], px[off + 2u]};
            };

        // 1. CSM GPU Cull + BindingTrace + SortedAlpha.
        render::BindingTraceSession trace{};
        render::BindingTraceFilter traceFilter{};
        traceFilter.enabled = true;
        trace.setFilter(traceFilter);
        render::RenderPipelineOutputs csmOut{};
        std::vector<std::string> csmPasses;
        const auto csmGpuPx = renderFrame(
            render::DirectionalShadowMode::Csm,
            true,
            render::TransparencyMode::SortedAlpha,
            false,
            render::DebugViewMode::Final,
            0u,
            0.15F,
            false,
            &trace,
            &csmOut,
            &csmPasses);
        CHECK(csmOut.ranCsm);
        CHECK(csmOut.shadowCascadeCount == 4u);

        // Verify BindingTrace captured all 4 shadow cascades + DeferredLighting Depth2DArray/SSBO +
        // TransparentForward.
        const auto snap = trace.latestSnapshot();
        REQUIRE(snap.has_value());
        CHECK(snap->commitState == render::BindingTraceCommitState::Submitted);
        for (const char* name :
             {"ShadowCascade0", "ShadowCascade1", "ShadowCascade2", "ShadowCascade3"}) {
            CHECK(snap->findPassByVariant(name, "SHADOW_OPAQUE") != nullptr);
            CHECK(snap->findPassByVariant(name, "SHADOW_MASK") != nullptr);
        }
        const auto* dlPass = snap->findPass("DeferredLighting");
        REQUIRE(dlPass != nullptr);
        const auto* dlShadowBind = dlPass->findBinding("shadowSlot");
        REQUIRE(dlShadowBind != nullptr);
        CHECK(dlShadowBind->resourceUsage == "Depth2DArray");
        const auto* dlCsmBufBind = dlPass->findBinding("shadowCascadeSlot");
        REQUIRE(dlCsmBufBind != nullptr);
        CHECK(dlCsmBufBind->resourceUsage == "ReadBuffer");
        const auto* tfPass = snap->findPass("TransparentForward");
        REQUIRE(tfPass != nullptr);
        CHECK(tfPass->findBinding("shadowCascadeSlot") != nullptr);

        // Probe 1: Off-screen caster behind camera shadows floor at (-2, 0, -5) (px=38, py=115),
        // while (+2, 0, -5) (px=90, py=115) is sunlit.
        const float offscreenShadowed = pixelLuma(csmGpuPx, 38u, 115u);
        const float c0Sunlit = pixelLuma(csmGpuPx, 90u, 115u);
        CHECK(c0Sunlit > offscreenShadowed + 0.25F);

        // Probe 2: Cascade 2 opaque pillar shadows (-8, 0, -30) (px=47, py=72) vs sunlit (+8, 0,
        // -30) (px=81, py=72).
        const float c2Shadowed = pixelLuma(csmGpuPx, 47u, 72u);
        const float c2Sunlit = pixelLuma(csmGpuPx, 81u, 72u);
        CHECK(c2Sunlit > c2Shadowed + 0.25F);

        // Probe 3: Alpha Mask cutout hole at (0, 0, -5) (px=64, py=115) is sunlit while solid
        // border (px=78, py=115) is shadowed.
        const float maskHoleLit = pixelLuma(csmGpuPx, 64u, 115u);
        const float maskBorderShadowed = pixelLuma(csmGpuPx, 78u, 115u);
        CHECK(maskHoleLit > maskBorderShadowed + 0.25F);

        // Probe 4: Far caster past maxShadowDistance=45 at (-12, 0, -60) (px=51, py=68) fades out
        // to match sunlit (+12, 0, -60) (px=77, py=68).
        const float farFadeLeft = pixelLuma(csmGpuPx, 51u, 68u);
        const float farFadeRight = pixelLuma(csmGpuPx, 77u, 68u);
        CHECK(std::abs(farFadeLeft - farFadeRight) < 0.05F);

        // Probe 5: Blend non-caster at (+3, 2, -3) does NOT shadow floor at (+3, 0, -5) (px=102,
        // py=115).
        const float underBlendLuma = pixelLuma(csmGpuPx, 102u, 115u);
        CHECK(std::abs(underBlendLuma - c0Sunlit) < 0.06F);

        // Probe 6: Transparent receiver strip at z=-5 (y=0.8 -> v=0.5 + 0.5*(3.2/5) = 0.82 ->
        // py=105) is darker on shadowed left (px=38) than sunlit right (px=90).
        const float transShadowed = pixelLuma(csmGpuPx, 38u, 105u);
        const float transSunlit = pixelLuma(csmGpuPx, 90u, 105u);
        CHECK(transSunlit > transShadowed + 0.15F);

        // 2. Direct / CPU Cull parity with GPU Indirect Cull.
        const auto csmCpuPx = renderFrame(
            render::DirectionalShadowMode::Csm,
            false,
            render::TransparencyMode::SortedAlpha,
            false,
            render::DebugViewMode::Final,
            0u,
            0.15F,
            false,
            nullptr);
        std::uint32_t cpuGpuMaxDiff = 0u;
        for (std::size_t i = 0u; i < csmGpuPx.size(); ++i) {
            const auto diff = static_cast<std::uint32_t>(
                std::abs(static_cast<int>(csmGpuPx[i]) - static_cast<int>(csmCpuPx[i])));
            cpuGpuMaxDiff = std::max(cpuGpuMaxDiff, diff);
        }
        CHECK(cpuGpuMaxDiff <= 1u);

        // 3. Weighted Blended OIT consumes the exact same CSM shadow buffer & 2D array.
        const auto csmOitPx = renderFrame(
            render::DirectionalShadowMode::Csm,
            true,
            render::TransparencyMode::WeightedBlendedOIT,
            false,
            render::DebugViewMode::Final,
            0u,
            0.15F,
            false,
            nullptr);
        CHECK(pixelLuma(csmOitPx, 90u, 105u) > pixelLuma(csmOitPx, 38u, 105u) + 0.15F);

        // 4. Cascade Tint Visualization tints Cascade 0 green vs Cascade 2/3 warm orange/red.
        const auto csmTintPx = renderFrame(
            render::DirectionalShadowMode::Csm,
            true,
            render::TransparencyMode::SortedAlpha,
            true,
            render::DebugViewMode::Final,
            0u,
            0.15F,
            false,
            nullptr);
        const auto nearRgb = pixelRgb(csmTintPx, 90u, 115u);
        const auto farRgb = pixelRgb(csmTintPx, 81u, 72u);
        CHECK(nearRgb[1] > nearRgb[0]); // Cascade 0 green dominant
        CHECK(farRgb[0] > farRgb[2]);   // Cascade 2/3 warm red/orange dominant

        // 5. Per-layer ShadowDepth debug view (layer 0 vs layer 2 produce distinct non-empty
        // outputs).
        const auto layer0Vis = renderFrame(
            render::DirectionalShadowMode::Csm,
            true,
            render::TransparencyMode::SortedAlpha,
            false,
            render::DebugViewMode::ShadowDepth,
            0u,
            0.15F,
            false,
            nullptr);
        const auto layer2Vis = renderFrame(
            render::DirectionalShadowMode::Csm,
            true,
            render::TransparencyMode::SortedAlpha,
            false,
            render::DebugViewMode::ShadowDepth,
            2u,
            0.15F,
            false,
            nullptr);
        CHECK(layer0Vis != layer2Vis);

        // 6. Shadow Off prunes ALL shadow cull & depth passes cleanly.
        render::BindingTraceSession offTrace{};
        offTrace.setFilter(traceFilter);
        std::vector<std::string> offPasses;
        render::RenderPipelineOutputs offOut{};
        const auto offPx = renderFrame(
            render::DirectionalShadowMode::Off,
            true,
            render::TransparencyMode::SortedAlpha,
            false,
            render::DebugViewMode::Final,
            0u,
            0.15F,
            false,
            &offTrace,
            &offOut,
            &offPasses);
        CHECK_FALSE(offOut.ranCsm);
        CHECK(offOut.shadowCascadeCount == 0u);
        CHECK_FALSE(offOut.shadow.valid());
        for (const auto& name : offPasses) {
            CHECK(name.find("Shadow") == std::string::npos);
            CHECK(name.find("CullCascade") == std::string::npos);
        }
        // Without shadows, previously shadowed floor becomes sunlit.
        CHECK(pixelLuma(offPx, 38u, 115u) > offscreenShadowed + 0.25F);

        // 7. Single Shadow baseline still works alongside CSM.
        render::RenderPipelineOutputs singleOut{};
        const auto singlePx = renderFrame(
            render::DirectionalShadowMode::Single,
            true,
            render::TransparencyMode::SortedAlpha,
            false,
            render::DebugViewMode::Final,
            0u,
            0.15F,
            false,
            nullptr,
            &singleOut);
        CHECK_FALSE(singleOut.ranCsm);
        CHECK(singleOut.shadowCascadeCount == 1u);
        CHECK(pixelLuma(singlePx, 90u, 115u) > pixelLuma(singlePx, 38u, 115u) + 0.20F);

        // 8. TAA Jitter compatibility in CSM mode (executes cleanly without validation errors).
        const auto jitterPx = renderFrame(
            render::DirectionalShadowMode::Csm,
            true,
            render::TransparencyMode::SortedAlpha,
            false,
            render::DebugViewMode::Final,
            0u,
            0.15F,
            true,
            nullptr);
        CHECK(pixelLuma(jitterPx, 90u, 115u) > pixelLuma(jitterPx, 38u, 115u) + 0.20F);

        // 9. Dual-backend Heap 1.4 vs Set 1.3 pixel parity.
        if (heapCsmPixels.empty()) {
            heapCsmPixels = csmGpuPx;
            heapTintPixels = csmTintPx;
        } else {
            std::uint32_t maxDiff = 0u;
            for (std::size_t i = 0u; i < csmGpuPx.size(); ++i) {
                const auto d = static_cast<std::uint32_t>(
                    std::abs(static_cast<int>(csmGpuPx[i]) - static_cast<int>(heapCsmPixels[i])));
                maxDiff = std::max(maxDiff, d);
            }
            CHECK(maxDiff <= 1u);
            CHECK(csmTintPx == heapTintPixels);
        }

        // 10. Late RenderFrame::resizeProjection() (128x128 -> 256x64 aspect change) rebuilds
        // auto-built CSM cascades for the wider frustum, while frozenShadowCamera preserves them.
        {
            constexpr std::uint32_t kWideW = 256u;
            constexpr std::uint32_t kWideH = 64u;
            auto wideOutImg = makeOutImage(kWideW, kWideH);
            const auto wideCam = render::buildCameraData(sc, {kWideW, kWideH});
            REQUIRE(wideCam.has_value());

            render::ViewWorkInput resizeIn{};
            resizeIn.camera = *baseCamera;
            resizeIn.lighting.legacyViewSpace = false;
            resizeIn.lighting.directionWorld = dirLight.direction;
            resizeIn.lighting.color = dirLight.color;
            resizeIn.lighting.intensity = dirLight.intensity;
            resizeIn.lighting.shadowEnabled = true;
            resizeIn.lighting.lightViewProj = singleShadowView->lightViewProj;
            resizeIn.shadowsPipelineEnabled = true;
            resizeIn.shadowResolution = 512u;
            resizeIn.shadowSettings.mode = render::DirectionalShadowMode::Csm;
            resizeIn.shadowSettings.resolution = 512u;
            resizeIn.shadowSettings.maxDistance = 45.0F;
            resizeIn.sceneBounds = *sceneBounds;
            resizeIn.useGpuCull = true;
            resizeIn.indirectCapacity = 128u;
            resizeIn.renderExtent = {kSize, kSize};

            auto rf = render::RenderFrame::begin(**renderer);
            REQUIRE(rf);
            REQUIRE(rf->prepareWorld(**world, resizeIn));
            auto pv = rf->prepareView(resizeIn);
            REQUIRE(pv);
            REQUIRE(pv->input().shadowCascades.has_value());
            const float radiusBefore = pv->input().shadowCascades->cascades[0].sphereRadius;

            REQUIRE(rf->resizeProjection(*pv, *wideCam, {kWideW, kWideH}));
            REQUIRE(pv->input().shadowCascades.has_value());
            const float radiusAfter = pv->input().shadowCascades->cascades[0].sphereRadius;
            // Wider 4:1 horizontal frustum strictly expands the cascade bounding sphere.
            CHECK(radiusAfter > radiusBefore);

            // Frozen shadow frustum keeps its original cascades across resizeProjection().
            render::ViewWorkInput frozenIn = resizeIn;
            frozenIn.frozenShadowCamera = *baseCamera;
            auto frozenPv = rf->prepareView(frozenIn);
            REQUIRE(frozenPv);
            REQUIRE(frozenPv->input().shadowCascades.has_value());
            const float frozenBefore = frozenPv->input().shadowCascades->cascades[0].sphereRadius;
            REQUIRE(rf->resizeProjection(*frozenPv, *wideCam, {kWideW, kWideH}));
            REQUIRE(frozenPv->input().shadowCascades.has_value());
            CHECK(frozenPv->input().shadowCascades->cascades[0].sphereRadius == frozenBefore);

            render::RenderOutputTarget target{};
            target.image = wideOutImg;
            target.format = rhi::Format::Rgba8Unorm;
            target.extent = {kWideW, kWideH};
            target.finalLayout = rhi::ImageLayout::TransferSrc;
            target.isSrgbFormat = false;
            auto out = rf->appendSceneView(target, *pv);
            REQUIRE(out);
            CHECK(out->ranCsm);
            CHECK(out->shadowCascadeCount == 4u);
            auto sp = rf->submit();
            REQUIRE(sp);
            REQUIRE(dev.queues().wait(*sp));
            REQUIRE(dev.images().destroy(wideOutImg));
        }

        // 11. CSM with cascadeCount == 1 binds a valid View2DArray view (no VUID-viewType-07752)
        // across both DeferredLighting and TransparentForward on Heap 1.4 and Set 1.3.
        {
            render::ViewWorkInput c1In{};
            c1In.camera = *baseCamera;
            c1In.lighting.legacyViewSpace = false;
            c1In.lighting.directionWorld = dirLight.direction;
            c1In.lighting.color = dirLight.color;
            c1In.lighting.intensity = dirLight.intensity;
            c1In.lighting.shadowEnabled = true;
            c1In.lighting.lightViewProj = singleShadowView->lightViewProj;
            c1In.transparencyMode = render::TransparencyMode::SortedAlpha;
            c1In.useGpuCull = true;
            c1In.shadowsPipelineEnabled = true;
            c1In.shadowResolution = 512u;
            c1In.shadowSettings.mode = render::DirectionalShadowMode::Csm;
            c1In.shadowSettings.resolution = 512u;
            c1In.shadowSettings.cascadeCount = 1u;
            c1In.shadowSettings.maxDistance = 45.0F;
            c1In.shadowSettings.splitLambda = 0.75F;
            c1In.shadowSettings.cascadeBlendFraction = 0.0F;
            c1In.shadowSettings.farFadeFraction = 0.10F;
            c1In.shadowSettings.csmNormalBiasTexels = 1.5F;
            c1In.shadowSettings.depthBias = 0.0005F;
            c1In.shadowSettings.pcfRadiusTexels = 1.0F;
            c1In.sceneBounds = *sceneBounds;
            c1In.indirectCapacity = 128u;
            c1In.renderExtent = {kSize, kSize};

            auto rf = render::RenderFrame::begin(**renderer);
            REQUIRE(rf);
            REQUIRE(rf->prepareWorld(**world, c1In));
            auto pv = rf->prepareView(c1In);
            REQUIRE(pv);

            render::RenderOutputTarget target{};
            target.image = outImg;
            target.format = rhi::Format::Rgba8Unorm;
            target.extent = {kSize, kSize};
            target.finalLayout = rhi::ImageLayout::TransferSrc;
            target.isSrgbFormat = false;
            auto out = rf->appendSceneView(target, *pv);
            REQUIRE(out);
            CHECK(out->ranCsm);
            CHECK(out->shadowCascadeCount == 1u);

            auto& graph = (*renderer)->graph();
            const render::RgBufferSyncState hostRead{
                rhi::PipelineStage::Host, rhi::AccessFlags::HostRead};
            auto dstBuf =
                graph.importBuffer("CsmC1Readback", dev.buffers(), *readback, {}, hostRead);
            struct CopyData {
                render::RgTransferTexture src{};
                render::RgTransferBuffer dst{};
            };
            graph.addTransferPass<CopyData>(
                "CsmC1CopyOut",
                [&](render::TransferPassBuilder& b, CopyData& d) {
                    d.src = b.readTexture(out->color);
                    d.dst = b.writeBuffer(dstBuf).token;
                },
                [](render::TransferContext& ctx, const CopyData& d) {
                    const rhi::BufferImageCopyRegion region{
                        0u,
                        0u,
                        0u,
                        rhi::ImageAspect::Color,
                        0u,
                        0u,
                        1u,
                        {0, 0, 0},
                        {kSize, kSize, 1u}};
                    ctx.copyImageToBuffer(d.src, d.dst, std::span{&region, 1u});
                },
                render::RgPassFlags::SideEffect);

            auto sp = rf->submit();
            REQUIRE(sp);
            REQUIRE(dev.queues().wait(*sp));

            std::vector<std::uint8_t> c1Px(static_cast<std::size_t>(kSize) * kSize * 4u);
            REQUIRE(dev.buffers().read(*readback, 0u, std::as_writable_bytes(std::span{c1Px})));
            CHECK(pixelLuma(c1Px, 90u, 115u) > pixelLuma(c1Px, 38u, 115u) + 0.25F);
            CHECK(pixelLuma(c1Px, 90u, 105u) > pixelLuma(c1Px, 38u, 105u) + 0.15F);
        }

        REQUIRE((*renderer)->close());
        renderer->reset();
        world->reset();
        REQUIRE(dev.images().destroy(outImg));
        REQUIRE(dev.buffers().destroy(*readback));
        h.closeAndVerifyClean();
    }
}
