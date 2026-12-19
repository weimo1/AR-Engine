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
