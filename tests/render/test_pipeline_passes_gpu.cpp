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
#include "passes/common/MipChainPass.h"
#include "passes/geometry/CpuCullReference.h"
#include "passes/geometry/GBufferPass.h"
#include "passes/lighting/ShadowPass.h"
#include "passes/output/OverlayPass.h"
#include "passes/postprocess/BloomPass.h"
#include "passes/postprocess/FxaaPass.h"
#include "passes/postprocess/ShaderLabPass.h"
#include "passes/transparency/OitPasses.h"
#include "passes/transparency/TransparentForwardPass.h"
#include "passes/transparency/TransparentSorting.h"
#include "render/RenderPipeline.h"
#include "render/Renderer.h"
#include "render/RenderWorld.h"
#include "render/frame/RenderFrame.h"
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
    "Mip postprocessing extends render without RHI edits", "[render-new-pass-zero-rhi-edit]") {
    std::vector<std::vector<std::byte>> heapReference;
    for (auto backend :
         {rhi::BindingBackendPreference::Auto, rhi::BindingBackendPreference::DescriptorSet13}) {
        auto h = RgGpuHarness::open(
            backend == rhi::BindingBackendPreference::Auto ? "mip-heap" : "mip-set", backend);
        auto& dev = *h.device;
        REQUIRE(
            dev.binding().backend() == (backend == rhi::BindingBackendPreference::Auto
                                            ? rhi::BindingBackend::DescriptorHeap14
                                            : rhi::BindingBackend::DescriptorSet13));
        render::PassPrepareContext prep(dev);
        REQUIRE(prep.shaders().loadManifest(fs::path(AR_TEST_SHADER_DIR)));
        render::MipChainPass pass;
        REQUIRE(pass.prepare(prep));
        auto upload = dev.buffers().create(
            {4096, rhi::BufferUsage::TransferSrc, rhi::MemoryDomain::CpuToGpu});
        REQUIRE(upload);
        auto readback = dev.buffers().create(
            {4096, rhi::BufferUsage::TransferDst, rhi::MemoryDomain::GpuToCpu});
        REQUIRE(readback);
        core::FrameLinearArena arena;
        render::RenderGraph graph;
        render::TransientBindingCache cache;
        auto command = dev.createCommandContext();
        REQUIRE(command);
        std::vector<std::vector<std::byte>> captures;
        for (auto extent : {rhi::Extent2D{8, 8}, {17, 9}, {1, 7}, {1, 1}}) {
            for (int mode = 0; mode < 4; ++mode) {
                INFO("extent=" << extent.width << "x" << extent.height << " mode=" << mode);
                std::vector<std::array<float, 4>> reference(extent.width * extent.height);
                std::vector<std::uint16_t> packed(reference.size() * 4);
                constexpr std::array<std::uint16_t, 8> halfs{
                    0, 0x3c00, 0x4000, 0x4200, 0x4400, 0x4500, 0x4600, 0x4700};
                for (std::uint32_t y = 0; y < extent.height; ++y) {
                    for (std::uint32_t x = 0; x < extent.width; ++x) {
                        const auto i = y * extent.width + x;
                        const std::array v{(x + 2 * y) % 8, x % 8, y % 8, 1u};
                        for (std::size_t c = 0; c < 4; ++c) {
                            reference[i][c] = float(v[c]);
                            packed[i * 4 + c] = halfs[v[c]];
                        }
                    }
                }
                REQUIRE(dev.buffers().write(*upload, 0, std::as_bytes(std::span{packed})));
                REQUIRE(dev.beginFrame());
                arena.reset();
                graph.reset(arena);
                auto input =
                    graph.createTexture("MipInput", makeColor2D(extent.width, extent.height));
                auto source = graph.importBuffer(
                    "Upload",
                    dev.buffers(),
                    *upload,
                    {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});
                struct Upload {
                    render::RgTransferTexture image;
                    render::RgTransferBuffer buffer;
                };
                graph.addTransferPass<Upload>(
                    "KnownInput",
                    [&](render::TransferPassBuilder& b, Upload& d) {
                        d.buffer = b.readBuffer(source);
                        auto write = b.writeTexture(input);
                        input = write.texture;
                        d.image = write.token;
                    },
                    [=](render::TransferContext& ctx, const Upload& d) {
                        const rhi::BufferImageCopyRegion r{
                            0,
                            0,
                            0,
                            rhi::ImageAspect::Color,
                            0,
                            0,
                            1,
                            {0, 0, 0},
                            {extent.width, extent.height, 1}};
                        ctx.copyBufferToImage(d.buffer, d.image, std::span{&r, 1u});
                    });
                CHECK_FALSE(pass.addToGraph(graph, {}, {}));
                CHECK_FALSE(pass.addToGraph(graph, input, {33, true}));
                auto wrong = makeColor2D(4, 4);
                wrong.format = rhi::Format::Rgba8Unorm;
                CHECK_FALSE(pass.addToGraph(graph, graph.createTexture("WrongFormat", wrong)));
                render::MipChainConfig config{};
                config.enabled = mode != 2;
                if (mode == 1) {
                    config.levels = 1;
                }
                auto result = pass.addToGraph(graph, input, config);
                REQUIRE(result);
                if (!config.enabled) {
                    CHECK(result->texture == input);
                }
                const auto readLevels = mode == 3 ? 1u : result->levels;
                std::array<rhi::BufferImageCopyRegion, 32> regions{};
                std::array<std::uint64_t, 32> offsets{};
                std::uint64_t total = 0;
                auto width = extent.width, height = extent.height;
                for (std::uint32_t level = 0; level < readLevels; ++level) {
                    offsets[level] = total;
                    regions[level] = {
                        total,
                        0,
                        0,
                        rhi::ImageAspect::Color,
                        level,
                        0,
                        1,
                        {0, 0, 0},
                        {width, height, 1}};
                    total += std::uint64_t(width) * height * 8;
                    width = std::max(1u, width / 2);
                    height = std::max(1u, height / 2);
                }
                auto rb = graph.importBuffer(
                    "Readback",
                    dev.buffers(),
                    *readback,
                    {},
                    render::RgBufferSyncState{
                        rhi::PipelineStage::Host, rhi::AccessFlags::HostRead});
                struct Copy {
                    render::RgTransferTexture image;
                    render::RgTransferBuffer buffer;
                };
                graph.addTransferPass<Copy>(
                    "AllMips",
                    [&](render::TransferPassBuilder& b, Copy& d) {
                        d.image = b.readTexture(
                            result->texture,
                            render::RgSubresourceRange::mipRange(0, readLevels, 0, 1));
                        d.buffer = b.writeBuffer(rb).token;
                    },
                    [regions, readLevels](render::TransferContext& ctx, const Copy& d) {
                        ctx.copyImageToBuffer(
                            d.image, d.buffer, std::span{regions}.first(readLevels));
                    });
                REQUIRE(graph.compile());
                CHECK(graph.compileStats().alivePasses == 2 + (config.enabled ? readLevels : 0));
                auto sp = graph.executeAndSubmit(dev, **command, cache);
                REQUIRE(sp);
                dev.endFrame(*sp);
                REQUIRE(dev.queues().wait(*sp));
                REQUIRE(dev.buffers().invalidate(*readback));
                std::vector<std::byte> bytes(static_cast<std::size_t>(total));
                REQUIRE(dev.buffers().read(*readback, 0, bytes));
                width = extent.width;
                height = extent.height;
                for (std::uint32_t level = 0; level < readLevels; ++level) {
                    INFO("level=" << level);
                    for (std::size_t i = 0; i < reference.size(); ++i) {
                        for (std::size_t c = 0; c < 4; ++c) {
                            std::uint16_t bits;
                            std::memcpy(&bits, bytes.data() + offsets[level] + (i * 4 + c) * 2, 2);
                            const auto actual = render::halfToFloat(bits);
                            CHECK(std::isfinite(actual));
                            CHECK(std::fabs(actual - reference[i][c]) < .015F);
                        }
                    }
                    if (level + 1 < readLevels) {
                        const auto nextW = std::max(1u, width / 2),
                                   nextH = std::max(1u, height / 2);
                        std::vector<std::array<float, 4>> next(nextW * nextH);
                        // Scalar area partition includes odd trailing rows/columns; independent of
                        // GPU views.
                        for (std::uint32_t y = 0; y < nextH; ++y) {
                            for (std::uint32_t x = 0; x < nextW; ++x) {
                                const auto beginX = x * width / nextW,
                                           endX = (x + 1) * width / nextW,
                                           beginY = y * height / nextH,
                                           endY = (y + 1) * height / nextH;
                                auto& sum = next[y * nextW + x];
                                for (auto sy = beginY; sy < endY; ++sy) {
                                    for (auto sx = beginX; sx < endX; ++sx) {
                                        for (std::size_t c = 0; c < 4; ++c) {
                                            sum[c] += reference[sy * width + sx][c];
                                        }
                                    }
                                }
                                for (auto& v : sum) {
                                    v /= float((endX - beginX) * (endY - beginY));
                                }
                            }
                        }
                        reference = std::move(next);
                        width = nextW;
                        height = nextH;
                    }
                }
                captures.push_back(std::move(bytes));
            }
        }
        if (heapReference.empty()) {
            heapReference = captures;
        } else {
            CHECK(heapReference == captures);
        }
        cache.clear(dev.binding());
        command->reset();
        REQUIRE(dev.buffers().destroy(*upload));
        REQUIRE(dev.buffers().destroy(*readback));
        h.closeAndVerifyClean();
    }
}

TEST_CASE(
    "Composed deferred pipeline keeps light-view casters and matches CPU/Set reference",
    "[render-deferred-pbr-ibl-shadow-pixel-parity]") {
    struct Capture {
        std::vector<std::byte> hdr, color;
        bool operator==(const Capture&) const = default;
    };
    std::vector<Capture> heapReference;
    for (auto backend :
         {rhi::BindingBackendPreference::Auto, rhi::BindingBackendPreference::DescriptorSet13}) {
        auto h = RgGpuHarness::open(
            backend == rhi::BindingBackendPreference::Auto ? "pipeline-heap" : "pipeline-set",
            backend);
        auto& dev = *h.device;
        REQUIRE(
            dev.binding().backend() == (backend == rhi::BindingBackendPreference::Auto
                                            ? rhi::BindingBackend::DescriptorHeap14
                                            : rhi::BindingBackend::DescriptorSet13));
        auto created = render::Renderer::create(dev, fs::path(AR_TEST_SHADER_DIR));
        REQUIRE(created);
        auto renderer = std::move(*created);
        REQUIRE(renderer->prepareOutput(rhi::Format::Rgba8Unorm));
        rhi::ImageDesc targetDesc{};
        targetDesc.format = rhi::Format::Rgba8Unorm;
        targetDesc.width = targetDesc.height = 16;
        targetDesc.usage = rhi::ImageUsage::ColorAttachment | rhi::ImageUsage::TransferSrc;
        auto outputImage = dev.images().create(targetDesc);
        REQUIRE(outputImage);
        std::vector<rhi::BufferHandle> buffers;
        auto make = [&](std::span<const std::byte> bytes, rhi::BufferUsage usage) {
            auto b = dev.buffers().create({bytes.size(), usage, rhi::MemoryDomain::CpuToGpu});
            REQUIRE(b);
            REQUIRE(dev.buffers().write(*b, 0, bytes));
            buffers.push_back(*b);
            return *b;
        };
        auto mesh = std::make_shared<ar::assets::StaticMesh>();
        mesh->vertices = {
            {{-.8F, -.8F, .5F}, {0, 0}}, {{.8F, -.8F, .5F}, {1, 0}}, {{0, .8F, .5F}, {.5F, 1}}};
        mesh->indices = {0, 1, 2};
        mesh->normals = {{0, 0, -1}, {0, 0, -1}, {0, 0, -1}};
        mesh->width = mesh->height = 1;
        mesh->rgba = {255, 255, 255, 255};
        mesh->material.baseColorFactor = {.5F, .25F, .125F, 1};
        mesh->material.metallicFactor = 0;
        mesh->material.roughnessFactor = .6F;
        mesh->material.emissiveFactor = {.1F, .05F, .025F};
        render::StaticRenderInput source{};
        for (std::uint32_t i = 0; i < 3; ++i) {
            render::StaticDraw draw{};
            draw.objectId = i + 1;
            draw.mesh = mesh;
            glm::mat4 model{1.F};
            model[3].x = float(i) * 3.F;
            std::memcpy(draw.modelMatrix.data(), &model, 64);
            source.draws.push_back(draw);
        }
        auto uploaded = render::RenderWorld::create(dev, source);
        REQUIRE(uploaded);
        auto scene = std::move(*uploaded);
        gpu::FrameGpu frame{};
        frame.view = frame.proj = frame.viewProj = frame.invViewProj = glm::mat4{1.F};
        auto lightFrame = frame;
        lightFrame.viewProj[3].x = -3.F;
        const auto mainRef = render::cpuCullReference(scene->instances(), frame.viewProj, 3),
                   shadowRef =
                       render::cpuCullReference(scene->instances(true), lightFrame.viewProj, 3);
        REQUIRE(mainRef.commands.size() == 1);
        REQUIRE(shadowRef.commands.size() == 1);
        REQUIRE(mainRef.commands[0].firstInstance == 0);
        REQUIRE(shadowRef.commands[0].firstInstance == 1);
        gpu::LightGpu light{};
        light.directionAndIntensity = {0, 0, -1, 6};
        light.colorAndShadowBias = {1, 1, 1, 0};
        light.lightViewProj = lightFrame.viewProj;
        light.envParams = {0, 0, 0, 1};
        const auto lb = make(std::as_bytes(std::span{&light, 1u}), rhi::BufferUsage::StorageBuffer);
        auto rb = dev.buffers().create(
            {4096, rhi::BufferUsage::TransferDst, rhi::MemoryDomain::GpuToCpu});
        REQUIRE(rb);
        auto& graph = renderer->graph();
        std::vector<Capture> captures;
        for (int mode = 0; mode < 6; ++mode) {
            INFO("mode=" << mode);
            REQUIRE(renderer->prepareFrame());
            const render::RgBufferSyncState host{
                rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite};
            render::RenderPipelineInputs inputs{};
            auto done = dev.queues().refreshCompletedValues();
            REQUIRE(done);
            auto worldFrame = scene->prepareFrame(dev.frameClock().currentFrameSlot(), {}, *done);
            REQUIRE(worldFrame);
            auto geometry = worldFrame->import(
                graph, dev, mainRef.commands, shadowRef.commands, mode == 3 ? 0u : 3u);
            inputs.geometry = geometry.main;
            inputs.shadowCasters = geometry.casters;
            inputs.light = graph.importBuffer("Light", dev.buffers(), lb, host);
            inputs.shadowView.resolution = 64;
            std::memcpy(inputs.shadowView.lightViewProj.data(), &lightFrame.viewProj, 64);
            auto createEnv =
                [&](const char* name, std::array<float, 4> color, bool cube, bool sky) {
                    auto desc = makeColor2D(cube ? 16u : 4u, cube ? 16u : 4u);
                    if (cube) {
                        desc.type = rhi::ImageType::ImageCube;
                        desc.arrayLayers = 6;
                    }
                    auto image = graph.createTexture(name, desc);
                    for (std::uint32_t layer = 0; layer < desc.arrayLayers; ++layer) {
                        struct Data {
                            render::RgTransferTexture image;
                        };
                        graph.addTransferPass<Data>(
                            name,
                            [&](render::TransferPassBuilder& b, Data& d) {
                                auto write = b.writeTexture(
                                    image, render::RgSubresourceRange::mip(0, layer, 1));
                                image = write.texture;
                                d.image = write.token;
                            },
                            [=](render::TransferContext& ctx, const Data& d) {
                                auto value = color;
                                if (sky && layer == 1) {
                                    value = {0, 1, 0, 1};
                                }
                                ctx.clearColorImage(
                                    d.image,
                                    rhi::ClearColorValue{value},
                                    rhi::SubresourceRange{rhi::ImageAspect::Color, 0, 1, layer, 1});
                            });
                    }
                    return image;
                };
            const auto irradiance = createEnv("Irradiance", {.2F, .4F, .6F, 1}, true, false),
                       specular = createEnv("Specular", {.1F, .1F, .1F, 1}, true, false),
                       brdf = createEnv("BRDF", {.5F, .1F, 0, 1}, false, false),
                       sky = createEnv("Sky", {.5F, .25F, .125F, 1}, true, true);
            inputs.environment = render::LightingEnvironmentInputs{irradiance, specular, brdf, 0};
            inputs.skybox = sky;
            inputs.environmentRotation = mode == 5 ? glm::half_pi<float>() : 0.F;
            render::ViewDesc view{};
            view.renderExtent = {16, 16};
            view.output.extent = {16, 16};
            view.output.format = rhi::Format::Rgba8Unorm;
            view.output.isSrgbFormat = false;
            view.config.enableGpuCull = mode != 0;
            view.config.exposureEV = mode == 4 ? -1.F : 0.F;
            view.config.debugView =
                mode == 2 ? render::DebugViewMode::BaseColor : render::DebugViewMode::Final;
            view.output.image = *outputImage;
            view.output.finalLayout = rhi::ImageLayout::TransferSrc;
            auto result = renderer->renderView(view, inputs);
            INFO((result ? "pipeline declared" : result.error().message));
            REQUIRE(result);
            CHECK(result->gpuCulled == (mode != 0));
            // Both GPU cull and CPU cull route through indirect command buffers on capable GPUs.
            CHECK(result->visible.has_value());
            CHECK(result->shadowVisible.has_value());
            auto readback = graph.importBuffer(
                "Readback",
                dev.buffers(),
                *rb,
                {},
                render::RgBufferSyncState{rhi::PipelineStage::Host, rhi::AccessFlags::HostRead});
            struct Copy {
                render::RgTransferTexture hdr, color;
                render::RgTransferBuffer buffer, counts, commands, shadowCounts, shadowCommands;
            };
            const bool full = mode != 2, gpu = mode != 0;
            graph.addTransferPass<Copy>(
                "PipelineReadback",
                [&](render::TransferPassBuilder& b, Copy& d) {
                    d.color = b.readTexture(result->color);
                    if (full) {
                        d.hdr = b.readTexture(result->hdr);
                    }
                    d.buffer = b.writeBuffer(readback).token;
                    if (gpu) {
                        d.counts = b.readBuffer(result->visible->counts);
                        if (mode != 3) {
                            d.commands = b.readBuffer(result->visible->commands);
                        }
                        if (full) {
                            d.shadowCounts = b.readBuffer(result->shadowVisible->counts);
                            if (mode != 3) {
                                d.shadowCommands = b.readBuffer(result->shadowVisible->commands);
                            }
                        }
                    }
                },
                [=](render::TransferContext& ctx, const Copy& d) {
                    const rhi::BufferImageCopyRegion hdr{
                        0, 0, 0, rhi::ImageAspect::Color, 0, 0, 1, {0, 0, 0}, {16, 16, 1}},
                        color{2048, 0, 0, rhi::ImageAspect::Color, 0, 0, 1, {0, 0, 0}, {16, 16, 1}};
                    if (full) {
                        ctx.copyImageToBuffer(d.hdr, d.buffer, std::span{&hdr, 1u});
                    }
                    ctx.copyImageToBuffer(d.color, d.buffer, std::span{&color, 1u});
                    if (gpu) {
                        const rhi::BufferCopyRegion countsRegion{0, 3072, 8};
                        ctx.copyBuffer(d.counts, d.buffer, std::span{&countsRegion, 1u});
                        if (mode != 3) {
                            const rhi::BufferCopyRegion commandsRegion{0, 3080, 20};
                            ctx.copyBuffer(d.commands, d.buffer, std::span{&commandsRegion, 1u});
                        }
                        if (full) {
                            const rhi::BufferCopyRegion shadowCountsRegion{0, 3100, 8};
                            ctx.copyBuffer(
                                d.shadowCounts, d.buffer, std::span{&shadowCountsRegion, 1u});
                            if (mode != 3) {
                                const rhi::BufferCopyRegion shadowCommandsRegion{0, 3108, 20};
                                ctx.copyBuffer(
                                    d.shadowCommands,
                                    d.buffer,
                                    std::span{&shadowCommandsRegion, 1u});
                            }
                        }
                    }
                });
            REQUIRE(graph.compile());
            if (!full) {
                CHECK_FALSE(graph.textureLifetime(result->hdr).alive);
                CHECK_FALSE(graph.textureLifetime(result->shadow).alive);
                CHECK_FALSE(graph.textureLifetime(sky).alive);
            }
            auto sp = renderer->endFrame();
            REQUIRE(sp);
            scene->onSubmitted(*sp);
            REQUIRE(dev.queues().wait(*sp));
            REQUIRE(dev.buffers().invalidate(*rb));
            std::vector<std::byte> bytes(4096);
            REQUIRE(dev.buffers().read(*rb, 0, bytes));
            Capture capture{};
            capture.color.assign(bytes.begin() + 2048, bytes.begin() + 3072);
            if (full) {
                capture.hdr.assign(bytes.begin(), bytes.begin() + 2048);
            }
            if (full) {
                const std::array<float, 3> expected = mode == 5
                                                          ? std::array<float, 3>{0, 1, 0}
                                                          : std::array<float, 3>{.5F, .25F, .125F};
                for (std::size_t c = 0; c < 3; ++c) {
                    std::uint16_t bits;
                    std::memcpy(&bits, bytes.data() + ((1 * 16 + 1) * 4 + c) * 2, 2);
                    CHECK(std::fabs(render::halfToFloat(bits) - expected[c]) < .002F);
                }
            }
            if (gpu) {
                std::array<std::uint32_t, 2> counts{};
                render::SceneDrawCommand command{};
                std::memcpy(counts.data(), bytes.data() + 3072, 8);
                CHECK(counts[0] == 1);
                CHECK(counts[1] == (mode == 3 ? 0u : 1u));
                if (mode != 3) {
                    std::memcpy(&command, bytes.data() + 3080, 20);
                    CHECK(command.firstInstance == 0);
                }
                if (full) {
                    std::memcpy(counts.data(), bytes.data() + 3100, 8);
                    CHECK(counts[0] == 1);
                    CHECK(counts[1] == (mode == 3 ? 0u : 1u));
                    if (mode != 3) {
                        std::memcpy(&command, bytes.data() + 3108, 20);
                        CHECK(command.firstInstance == 1);
                    }
                }
            }
            captures.push_back(std::move(capture));
        }
        CHECK(captures[0] == captures[1]);
        CHECK(captures[1].hdr == captures[4].hdr);
        CHECK(captures[1].color != captures[4].color);
        if (heapReference.empty()) {
            heapReference = captures;
        } else {
            CHECK(heapReference == captures);
        }
        REQUIRE(renderer->close());
        renderer.reset();
        scene.reset();
        REQUIRE(dev.images().destroy(*outputImage));
        for (auto b : buffers) {
            REQUIRE(dev.buffers().destroy(b));
        }
        REQUIRE(dev.buffers().destroy(*rb));
        h.closeAndVerifyClean();
    }
}

TEST_CASE(
    "Scene candidates batch GPU uploads, detect in-place texture edits and roll back safely",
    "[render-deferred-pbr-ibl-shadow-pixel-parity]") {
    auto h = RgGpuHarness::open("scene-owner", rhi::BindingBackendPreference::Auto);
    auto& dev = *h.device;
    const auto baseline = dev.binding().activeSlotCount(rhi::BindlessKind::SampledImage);
    auto mesh = std::make_shared<ar::assets::StaticMesh>();
    mesh->vertices = {
        {{-.5F, -.5F, .5F}, {0, 0}}, {{.5F, -.5F, .5F}, {1, 0}}, {{0, .5F, .5F}, {.5F, 1}}};
    mesh->indices = {0, 1, 2};
    mesh->width = mesh->height = 1;
    mesh->rgba = {128, 64, 192, 255};
    mesh->material.normalTexture = ar::assets::TexturePixels{1u, 1u, {128, 128, 255, 255}};
    mesh->material.emissiveTexture = ar::assets::TexturePixels{1u, 1u, {255, 128, 0, 255}};
    render::StaticRenderInput input{};
    render::StaticDraw draw{};
    draw.objectId = 42;
    draw.mesh = mesh;
    const glm::mat4 identity{1.F};
    std::memcpy(draw.modelMatrix.data(), &identity, 64);
    input.draws.push_back(draw);
    draw.objectId = 43;
    draw.castShadows = false;
    input.draws.push_back(draw);

    // Geometry is staged on Graphics; all 3 new textures settle in one AsyncUploader flush.
    // Instance/material slot copies are deferred to the atomic frame transaction.
    render::detail::resetUploadFlushCountForTesting();
    auto first = render::RenderWorld::create(dev, input);
    INFO((first ? "scene uploaded" : first.error().message));
    REQUIRE(first);
    CHECK(render::detail::uploadFlushCountForTesting() == 1u);
    CHECK((*first)->instances().size() == 2);
    CHECK((*first)->instances(true).size() == 1);
    CHECK((*first)->objectIds()[0] == 42);
    CHECK(dev.binding().activeSlotCount(rhi::BindlessKind::SampledImage) == baseline + 3);

    // Material-factor-only edit reuses geometry and all textures (zero resource upload flushes).
    auto retryInput = input;
    retryInput.draws[0].materialOverride = render::MaterialOverride{};
    retryInput.draws[0].materialOverride->baseColorFactor = {.5F, .5F, .5F, 1};
    render::detail::resetUploadFlushCountForTesting();
    auto second = render::RenderWorld::create(dev, retryInput, *first);
    INFO((second ? "scene updated" : second.error().message));
    REQUIRE(second);
    CHECK(render::detail::uploadFlushCountForTesting() == 0u);
    CHECK(dev.binding().activeSlotCount(rhi::BindlessKind::SampledImage) == baseline + 3);

    // Mutating pixel contents in-place under the SAME StaticMesh pointer must invalidate the
    // fingerprint cache and upload a fresh texture slot instead of reusing stale pixels.
    mesh->rgba = {32, 224, 96, 255};
    auto mutated = render::RenderWorld::create(dev, retryInput, *second);
    REQUIRE(mutated);
    CHECK(dev.binding().activeSlotCount(rhi::BindlessKind::SampledImage) == baseline + 4);
    mutated->reset();
    CHECK(dev.binding().activeSlotCount(rhi::BindlessKind::SampledImage) == baseline + 3);

    // Candidate rollback via private test hook leaves zero queued uploads and preserves old scene.
    auto failingInput = retryInput;
    auto replacement = std::make_shared<ar::assets::StaticMesh>(*mesh);
    replacement->rgba = {16, 192, 64, 255};
    for (auto& item : failingInput.draws) {
        item.mesh = replacement;
    }
    render::detail::failNextSceneUploadForTesting();
    auto rejected = render::RenderWorld::create(dev, failingInput, *second);
    REQUIRE_FALSE(rejected);
    CHECK(rejected.error().category == core::ErrorCategory::InitializationFailed);
    CHECK(rejected.error().message == "Injected candidate scene upload failure");
    CHECK(dev.uploader().queuedUploadCount() == 0u);
    CHECK(dev.binding().activeSlotCount(rhi::BindlessKind::SampledImage) == baseline + 3);
    CHECK((*second)->objectIds()[0] == 42);

    auto retry = render::RenderWorld::create(dev, failingInput, *second);
    REQUIRE(retry);
    retry->reset();
    CHECK(dev.binding().activeSlotCount(rhi::BindlessKind::SampledImage) == baseline + 3);

    auto invalid = input;
    invalid.draws[0].mesh.reset();
    CHECK_FALSE(render::RenderWorld::create(dev, invalid, *second));
    first->reset();
    second->reset();
    h.closeAndVerifyClean();
}

TEST_CASE(
    "Renderer releases recording captures before cancelling or closing frame arenas",
    "[render-deferred-pbr-ibl-shadow-pixel-parity]") {
    auto h = RgGpuHarness::open("renderer-recording-lifetime", rhi::BindingBackendPreference::Auto);
    auto created = render::Renderer::create(*h.device, fs::path(AR_TEST_SHADER_DIR));
    REQUIRE(created);
    auto renderer = std::move(*created);
    struct Data {};
    for (int i = 0; i < 4; ++i) {
        REQUIRE(renderer->prepareFrame());
        auto capture = std::make_shared<int>(i);
        std::weak_ptr<int> weak = capture;
        renderer->graph().addTransferPass<Data>(
            "BorrowedCapture",
            [](render::TransferPassBuilder& b, Data&) { b.markSideEffect(); },
            [capture](render::TransferContext&, const Data&) {});
        capture.reset();
        CHECK_FALSE(weak.expired());
        renderer->cancelFrame();
        CHECK(weak.expired());
    }
    REQUIRE(renderer->prepareFrame());
    auto capture = std::make_shared<int>(9);
    std::weak_ptr<int> weak = capture;
    renderer->graph().addTransferPass<Data>(
        "ClosingCapture",
        [](render::TransferPassBuilder& b, Data&) { b.markSideEffect(); },
        [capture](render::TransferContext&, const Data&) {});
    capture.reset();
    REQUIRE(renderer->close());
    CHECK(weak.expired());
    CHECK_FALSE(renderer->prepareFrame());
    renderer.reset();
    h.closeAndVerifyClean();
}

TEST_CASE(
    "Renderer shares samplers across formats, supports EditorViewport overlay-only composite, "
    "preserves emissiveAo clear=1, exposes GPU timings and cleans up on DeviceLost close",
    "[render-deferred-pbr-ibl-shadow-pixel-parity]") {
    auto h = RgGpuHarness::open("renderer-arch-upgrade", rhi::BindingBackendPreference::Auto);
    auto& dev = *h.device;
    const auto baselineSamplers = dev.binding().activeSlotCount(rhi::BindlessKind::Sampler);

    auto created = render::Renderer::create(dev, fs::path(AR_TEST_SHADER_DIR));
    REQUIRE(created);
    auto renderer = std::move(*created);

    // Preparing 3 distinct output formats must register the five shared samplers (including
    // material anisotropy) once.
    REQUIRE(renderer->prepareOutput(rhi::Format::Rgba8Unorm));
    CHECK(dev.binding().activeSlotCount(rhi::BindlessKind::Sampler) == baselineSamplers + 5u);
    REQUIRE(renderer->prepareOutput(rhi::Format::Rgba8Srgb));
    REQUIRE(renderer->prepareOutput(rhi::Format::Bgra8Srgb));
    CHECK(dev.binding().activeSlotCount(rhi::BindlessKind::Sampler) == baselineSamplers + 5u);

    auto makeImage = [&](rhi::Format fmt, rhi::ImageUsage usage) {
        rhi::ImageDesc d{};
        d.format = fmt;
        d.width = 16u;
        d.height = 16u;
        d.usage = usage;
        auto img = dev.images().create(d);
        REQUIRE(img);
        return *img;
    };
    const auto viewportColor = makeImage(
        rhi::Format::Rgba8Unorm,
        rhi::ImageUsage::ColorAttachment | rhi::ImageUsage::Sampled | rhi::ImageUsage::TransferSrc);
    const auto swapSim = makeImage(
        rhi::Format::Rgba8Srgb, rhi::ImageUsage::ColorAttachment | rhi::ImageUsage::TransferSrc);

    auto mesh = std::make_shared<ar::assets::StaticMesh>();
    mesh->vertices = {
        {{-.8F, -.8F, .5F}, {0, 0}}, {{.8F, -.8F, .5F}, {1, 0}}, {{0, .8F, .5F}, {.5F, 1}}};
    mesh->indices = {0, 1, 2};
    mesh->normals = {{0, 0, -1}, {0, 0, -1}, {0, 0, -1}};
    mesh->width = mesh->height = 1u;
    mesh->rgba = {255, 255, 255, 255};
    mesh->material.baseColorFactor = {.8F, .2F, .1F, 1.F};
    mesh->material.metallicFactor = 0.F;
    mesh->material.roughnessFactor = .5F;
    mesh->material.emissiveFactor = {.2F, .1F, .05F};
    render::StaticRenderInput source{};
    render::StaticDraw draw{};
    draw.objectId = 1u;
    draw.mesh = mesh;
    const glm::mat4 identity{1.F};
    std::memcpy(draw.modelMatrix.data(), &identity, 64u);
    source.draws.push_back(draw);
    auto scene = render::RenderWorld::create(dev, source);
    REQUIRE(scene);

    gpu::LightGpu light{};
    light.directionAndIntensity = {0, 0, -1, 4};
    light.colorAndShadowBias = {1, 1, 1, 0};
    light.lightViewProj = identity;
    light.envParams = {0, 0, 0, 1};
    auto lightBuf = dev.buffers().create(
        {sizeof(light), rhi::BufferUsage::StorageBuffer, rhi::MemoryDomain::CpuToGpu});
    REQUIRE(lightBuf);
    REQUIRE(dev.buffers().write(*lightBuf, 0u, std::as_bytes(std::span{&light, 1u})));

    // Overlay quad covering the right half [8..16, 0..16] of the simulated Swapchain.
    const std::array<render::OverlayVertex, 4> ovVerts{{
        {8.F, 0.F, 0.F, 0.F, 0xFFFFFFFFu},
        {16.F, 0.F, 1.F, 0.F, 0xFFFFFFFFu},
        {16.F, 16.F, 1.F, 1.F, 0xFFFFFFFFu},
        {8.F, 16.F, 0.F, 1.F, 0xFFFFFFFFu},
    }};
    const std::array<std::uint16_t, 6> ovIndices{0u, 1u, 2u, 0u, 2u, 3u};
    auto ovVb = dev.buffers().create(
        {sizeof(ovVerts), rhi::BufferUsage::VertexBuffer, rhi::MemoryDomain::CpuToGpu});
    auto ovIb = dev.buffers().create(
        {sizeof(ovIndices), rhi::BufferUsage::IndexBuffer, rhi::MemoryDomain::CpuToGpu});
    REQUIRE(ovVb);
    REQUIRE(ovIb);
    REQUIRE(dev.buffers().write(*ovVb, 0u, std::as_bytes(std::span{ovVerts})));
    REQUIRE(dev.buffers().write(*ovIb, 0u, std::as_bytes(std::span{ovIndices})));

    auto readbackBuf =
        dev.buffers().create({4096u, rhi::BufferUsage::TransferDst, rhi::MemoryDomain::GpuToCpu});
    REQUIRE(readbackBuf);

    // Frame 1: EditorViewport mode — View 1 renders 3D scene to ViewportColor (no overlay), View 2
    // clears Swapchain via renderOverlay() and samples ViewportColor into right half. Also verify
    // emissiveAo background alpha is cleared to 1.0 (legacy GBuffer parity).
    REQUIRE(renderer->prepareFrame());
    auto& graph = renderer->graph();
    const render::RgBufferSyncState host{rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite};
    const auto mainRef = render::cpuCullReference((*scene)->instances(), identity, 1u);
    auto done = dev.queues().refreshCompletedValues();
    REQUIRE(done);
    auto worldFrame = (*scene)->prepareFrame(dev.frameClock().currentFrameSlot(), {}, *done);
    REQUIRE(worldFrame);
    auto geom = worldFrame->import(graph, dev, mainRef.commands, {}, 1u);

    render::RenderPipelineInputs sceneInputs{};
    sceneInputs.geometry = geom.main;
    sceneInputs.light = graph.importBuffer("Light", dev.buffers(), *lightBuf, host);

    render::ViewDesc vpView{};
    vpView.renderExtent = {16u, 16u};
    vpView.output.image = viewportColor;
    vpView.output.format = rhi::Format::Rgba8Unorm;
    vpView.output.extent = {16u, 16u};
    vpView.output.finalLayout = rhi::ImageLayout::ShaderReadOnly;
    vpView.output.isSrgbFormat = false;
    vpView.config.enableShadows = false;
    vpView.config.enableIbl = false;
    vpView.config.enableSkybox = false;
    vpView.config.enableOverlay = false;
    vpView.config.enableGpuCull = false; // Exercises CPU-cull indirect path too.
    vpView.camera.view = vpView.camera.proj = vpView.camera.viewProj = vpView.camera.invViewProj =
        identity;

    auto sceneOut = renderer->renderView(vpView, sceneInputs);
    REQUIRE(sceneOut);
    CHECK_FALSE(sceneOut->gpuCulled);
    CHECK(sceneOut->visible.has_value());

    const std::array<render::OverlayTextureBinding, 1> ovTex{
        render::OverlayTextureBinding{sceneOut->color, true}};
    const std::array<render::OverlayPassDrawCommand, 1> ovCmd{
        render::OverlayPassDrawCommand{0u, 6u, 0, 8, 0, 8u, 16u, 0u}};
    render::OverlayPassInputs ovInputs{};
    ovInputs.vertexBuffer = graph.importBuffer("OvVb", dev.buffers(), *ovVb, host);
    ovInputs.indexBuffer = graph.importBuffer("OvIb", dev.buffers(), *ovIb, host);
    ovInputs.textures = ovTex;
    ovInputs.drawData = {16.F, 16.F, ovVerts, ovIndices, ovCmd};

    render::RenderOutputTarget swapTarget{};
    swapTarget.image = swapSim;
    swapTarget.format = rhi::Format::Rgba8Srgb;
    swapTarget.extent = {16u, 16u};
    swapTarget.finalLayout = rhi::ImageLayout::TransferSrc;
    swapTarget.isSrgbFormat = true;
    swapTarget.clearBeforeOverlay = true;
    auto composed = renderer->renderOverlay(swapTarget, ovInputs);
    REQUIRE(composed);

    struct CopyData {
        render::RgTransferTexture swapImg;
        render::RgTransferTexture emissiveAoImg;
        render::RgTransferBuffer dst;
    };
    auto rbRg = graph.importBuffer(
        "Readback",
        dev.buffers(),
        *readbackBuf,
        {},
        render::RgBufferSyncState{rhi::PipelineStage::Host, rhi::AccessFlags::HostRead});
    graph.addTransferPass<CopyData>(
        "EditorCompositeReadback",
        [&](render::TransferPassBuilder& b, CopyData& d) {
            d.swapImg = b.readTexture(*composed);
            d.emissiveAoImg = b.readTexture(sceneOut->gbuffer.emissiveAo);
            d.dst = b.writeBuffer(rbRg).token;
        },
        [](render::TransferContext& ctx, const CopyData& d) {
            const rhi::BufferImageCopyRegion swapReg{
                0u, 0u, 0u, rhi::ImageAspect::Color, 0u, 0u, 1u, {0, 0, 0}, {16u, 16u, 1u}};
            const rhi::BufferImageCopyRegion aoReg{
                1024u, 0u, 0u, rhi::ImageAspect::Color, 0u, 0u, 1u, {0, 0, 0}, {16u, 16u, 1u}};
            ctx.copyImageToBuffer(d.swapImg, d.dst, std::span{&swapReg, 1u});
            ctx.copyImageToBuffer(d.emissiveAoImg, d.dst, std::span{&aoReg, 1u});
        });

    auto sp1 = renderer->endFrame();
    REQUIRE(sp1);
    (*scene)->onSubmitted(*sp1);
    worldFrame->scene.reset();
    worldFrame->environment.reset();
    REQUIRE(dev.queues().wait(*sp1));
    REQUIRE(dev.buffers().invalidate(*readbackBuf));
    std::vector<std::byte> bytes(4096u);
    REQUIRE(dev.buffers().read(*readbackBuf, 0u, bytes));

    // Left pixel (x=2, y=8) must be cleared black; right pixel (x=12, y=8) must show lit triangle.
    const auto swapPixel = [&](std::size_t x, std::size_t y) {
        const std::size_t off = (y * 16u + x) * 4u;
        return std::array<std::uint8_t, 4>{
            std::to_integer<std::uint8_t>(bytes[off + 0u]),
            std::to_integer<std::uint8_t>(bytes[off + 1u]),
            std::to_integer<std::uint8_t>(bytes[off + 2u]),
            std::to_integer<std::uint8_t>(bytes[off + 3u])};
    };
    const auto leftPx = swapPixel(2u, 8u);
    const auto rightPx = swapPixel(12u, 8u);
    CHECK(leftPx[0] == 0u);
    CHECK(leftPx[1] == 0u);
    CHECK(leftPx[2] == 0u);
    CHECK(rightPx[0] > 40u);

    // Background pixel (x=0, y=0) of emissiveAo must have alpha == 1.0f (legacy GBuffer parity).
    std::uint16_t aoHalfBits = 0u;
    std::memcpy(&aoHalfBits, bytes.data() + 1024u + 6u, sizeof(aoHalfBits));
    CHECK(std::fabs(render::halfToFloat(aoHalfBits) - 1.0F) < 1e-3F);

    if (dev.caps().graphicsSupportsTimestamps) {
        const auto& timings = renderer->harvestGpuTimings();
        CHECK(timings.available);
        CHECK_FALSE(timings.passes.empty());
    }

    // Frame 2: 0x0 collapsed EditorViewport (Overlay-only, no renderView) + QueueWait forwarding.
    REQUIRE(renderer->prepareFrame());
    render::OverlayPassInputs emptyOv{};
    emptyOv.vertexBuffer = graph.importBuffer("OvVb2", dev.buffers(), *ovVb, host);
    emptyOv.indexBuffer = graph.importBuffer("OvIb2", dev.buffers(), *ovIb, host);
    emptyOv.drawData = {16.F, 16.F, ovVerts, ovIndices, {}};
    REQUIRE(renderer->renderOverlay(swapTarget, emptyOv));
    const std::array<rhi::QueueWait, 1> waits{
        rhi::QueueWait{*sp1, rhi::PipelineStage::AllCommands}};
    auto sp2 = renderer->endFrame(nullptr, waits);
    REQUIRE(sp2);
    REQUIRE(dev.queues().wait(*sp2));

    // Simulate DeviceLost queue wait failure inside Renderer::close(): must still release all
    // shared samplers, graph callbacks, pipelines, and slots so Device closes with zero leaks.
    render::detail::failNextRendererCloseWaitForTesting();
    auto closed = renderer->close();
    REQUIRE_FALSE(closed);
    CHECK(closed.error().category == core::ErrorCategory::OutputFailed);
    CHECK(dev.binding().activeSlotCount(rhi::BindlessKind::Sampler) == baselineSamplers);
    CHECK_FALSE(renderer->prepareFrame());
    CHECK(renderer->close().has_value());

    renderer.reset();
    scene->reset();
    REQUIRE(dev.images().destroy(viewportColor));
    REQUIRE(dev.images().destroy(swapSim));
    REQUIRE(dev.buffers().destroy(*lightBuf));
    REQUIRE(dev.buffers().destroy(*ovVb));
    REQUIRE(dev.buffers().destroy(*ovIb));
    REQUIRE(dev.buffers().destroy(*readbackBuf));
    h.closeAndVerifyClean();
}

TEST_CASE(
    "GBufferPass and ShadowPass execute batched known-count indirect draws and reject overflow",
    "[render-deferred-pbr-ibl-shadow-pixel-parity]") {
    auto h = RgGpuHarness::open("batched-known-indirect", rhi::BindingBackendPreference::Auto);
    auto& dev = *h.device;
    render::PassPrepareContext prep(dev);
    REQUIRE(prep.shaders().loadManifest(fs::path(AR_TEST_SHADER_DIR)));

    render::GBufferPass gbuffer;
    render::ShadowPass shadow;
    REQUIRE(gbuffer.prepare(prep));
    REQUIRE(shadow.prepare(prep));

    auto mesh = std::make_shared<ar::assets::StaticMesh>();
    mesh->vertices = {
        {{-.5F, -.5F, .5F}, {0, 0}}, {{.5F, -.5F, .5F}, {1, 0}}, {{0, .5F, .5F}, {.5F, 1}}};
    mesh->indices = {0, 1, 2};
    mesh->normals = {{0, 0, -1}, {0, 0, -1}, {0, 0, -1}};
    mesh->width = mesh->height = 1u;
    mesh->rgba = {255, 255, 255, 255};
    render::StaticRenderInput source{};
    render::StaticDraw draw{};
    draw.objectId = 1u;
    draw.mesh = mesh;
    const glm::mat4 identity{1.F};
    std::memcpy(draw.modelMatrix.data(), &identity, 64u);
    source.draws.push_back(draw);
    auto scene = render::RenderWorld::create(dev, source);
    REQUIRE(scene);

    gpu::FrameGpu frame{};
    frame.view = frame.proj = frame.viewProj = frame.invViewProj = identity;
    auto frameBuf = dev.buffers().create(
        {sizeof(frame), rhi::BufferUsage::StorageBuffer, rhi::MemoryDomain::CpuToGpu});
    REQUIRE(frameBuf);
    REQUIRE(dev.buffers().write(*frameBuf, 0u, std::as_bytes(std::span{&frame, 1u})));

    const render::SceneDrawCommand cmd{3u, 1u, 0u, 0, 0u};
    auto cmdBuf = dev.buffers().create(
        {sizeof(cmd), rhi::BufferUsage::IndirectBuffer, rhi::MemoryDomain::CpuToGpu});
    REQUIRE(cmdBuf);
    REQUIRE(dev.buffers().write(*cmdBuf, 0u, std::as_bytes(std::span{&cmd, 1u})));

    core::FrameLinearArena arena;
    render::RenderGraph graph;
    graph.reset(arena);
    const render::RgBufferSyncState host{rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite};
    auto done = dev.queues().refreshCompletedValues();
    REQUIRE(done);
    auto worldFrame = (*scene)->prepareFrame(0, {}, *done);
    REQUIRE(worldFrame);
    auto geom = worldFrame->import(graph, dev, {}, {}, 1u);
    geom.main.frame = graph.importBuffer("Frame", dev.buffers(), *frameBuf, host);
    geom.main.indirect = render::GpuCullOutputs{
        graph.importBuffer("KnownIndirect", dev.buffers(), *cmdBuf, host), {}};
    geom.main.capacity = 1u;
    // Reject indirectDrawCount > capacity explicitly.
    geom.main.indirectDrawCount = 2u;
    CHECK_FALSE(gbuffer.addToGraph(graph, geom.main, {8u, 8u}));

    // Valid batched drawIndexedIndirect path (counts omitted -> exercises drawIndexedIndirect).
    geom.main.indirectDrawCount = 1u;
    geom.casters.indirect = geom.main.indirect;
    geom.casters.capacity = 1u;
    geom.casters.indirectDrawCount = 1u;
    render::DirectionalShadowView lightView{};
    lightView.resolution = render::kMinShadowResolution;
    std::memcpy(lightView.lightViewProj.data(), &identity, 64u);
    auto shadowOut = shadow.addToGraph(graph, geom.casters, lightView);
    REQUIRE(shadowOut);
    auto gbOut = gbuffer.addToGraph(graph, geom.main, {8u, 8u});
    REQUIRE(gbOut);

    struct KeepAlive {
        render::RgTransferTexture depth;
        render::RgTransferTexture shadowDepth;
    };
    graph.addTransferPass<KeepAlive>(
        "KeepAlive",
        [&](render::TransferPassBuilder& b, KeepAlive& d) {
            d.depth = b.readTexture(gbOut->depth);
            d.shadowDepth = b.readTexture(*shadowOut);
            b.markSideEffect();
        },
        [](render::TransferContext&, const KeepAlive&) {});

    REQUIRE(graph.compile());
    auto cmdCtx = dev.createCommandContext();
    REQUIRE(cmdCtx);
    render::TransientBindingCache bindingCache;
    REQUIRE(dev.beginFrame());
    auto sp = graph.executeAndSubmit(dev, **cmdCtx, bindingCache);
    REQUIRE(sp);
    dev.endFrame(*sp);
    (*scene)->onSubmitted(*sp);
    worldFrame->scene.reset();
    worldFrame->environment.reset();
    REQUIRE(dev.queues().wait(*sp));

    bindingCache.clear(dev.binding());
    gbuffer.release(dev.binding());
    shadow.release(dev.binding());
    cmdCtx->reset();
    scene->reset();
    REQUIRE(dev.buffers().destroy(*frameBuf));
    REQUIRE(dev.buffers().destroy(*cmdBuf));
    h.closeAndVerifyClean();
}

TEST_CASE(
    "SharedSamplers tracks bindingEpoch across rebuilds and FXAA/Bloom reject stale epochs",
    "[render-graph-gpu-exec-and-rollback]") {
    for (auto backend :
         {rhi::BindingBackendPreference::Auto, rhi::BindingBackendPreference::DescriptorSet13}) {
        auto harness = RgGpuHarness::open(
            backend == rhi::BindingBackendPreference::Auto ? "samplers-epoch-heap"
                                                           : "samplers-epoch-set",
            backend);
        auto& device = *harness.device;
        render::PassPrepareContext baseCtx(device);
        REQUIRE(baseCtx.shaders().loadManifest(fs::path(AR_TEST_SHADER_DIR)).has_value());

        render::SharedSamplers shared;
        REQUIRE(shared.prepare(baseCtx).has_value());
        REQUIRE(shared.valid());
        const std::uint64_t epoch1 = shared.bindingEpoch();
        REQUIRE(epoch1 != 0u);
        const render::SharedSamplerSlots slots1 = shared.slots();

        // Repeated prepare is idempotent: preserves slots and epoch without duplicate registration.
        REQUIRE(shared.prepare(baseCtx).has_value());
        CHECK(shared.bindingEpoch() == epoch1);
        CHECK(shared.slots().linearClamp == slots1.linearClamp);

        render::PassPrepareContext sharedCtx1 = baseCtx.withSharedSamplers(shared.slots());
        render::FxaaPass fxaa;
        render::BloomPass bloom;
        REQUIRE(fxaa.prepare(sharedCtx1, rhi::Format::Rgba8Unorm).has_value());
        CHECK_FALSE(bloom.prepare(baseCtx));
        REQUIRE(bloom.prepare(sharedCtx1).has_value());

        // Rebuild shared samplers -> strictly newer bindingEpoch; repeated release is idempotent.
        shared.release(device.binding());
        shared.release(device.binding());
        CHECK_FALSE(shared.valid());
        CHECK(shared.bindingEpoch() == 0u);
        REQUIRE(shared.prepare(baseCtx).has_value());
        const std::uint64_t epoch2 = shared.bindingEpoch();
        CHECK(epoch2 > epoch1);

        // Using epoch2 blackboard against passes still prepared on epoch1 must fail cleanly
        // without mutating blackboard outputs.
        core::FrameLinearArena arena(64u * 1024u, core::MemoryTag::RenderWorld);
        render::RenderGraph graph;
        graph.reset(arena);
        render::RgTextureDesc hdrDesc{};
        hdrDesc.width = 16u;
        hdrDesc.height = 16u;
        hdrDesc.format = rhi::Format::Rgba16Float;
        render::RgTextureDesc ldrDesc{};
        ldrDesc.width = 16u;
        ldrDesc.height = 16u;
        ldrDesc.format = rhi::Format::Rgba8Unorm;

        render::FrameBlackboard staleBb{};
        staleBb.samplers = shared.slots(); // epoch2 != epoch1
        staleBb.post.hdrSceneColor = graph.createTexture("EpochHdr", hdrDesc);
        staleBb.post.ldrTonemapped = graph.createTexture("EpochLdr", ldrDesc);
        const render::RgTexture fxaaTarget = graph.createTexture("EpochOut", ldrDesc);

        render::PostProcessSettings pp{};
        pp.bloom.enabled = true;
        pp.bloom.intensity = 0.5F;
        const auto bloomRejected = bloom.addToGraph(
            graph, {staleBb.post.hdrSceneColor, staleBb.samplers.bindingEpoch}, pp.bloom);
        REQUIRE_FALSE(bloomRejected.has_value());
        CHECK(bloomRejected.error().category == core::ErrorCategory::InvalidState);
        CHECK_FALSE(staleBb.post.bloom.valid());

        const render::RgTexture ldrBefore = staleBb.post.ldrTonemapped;
        const auto fxaaRejected =
            fxaa.addToGraph(graph, staleBb.post.ldrTonemapped, fxaaTarget, {}, staleBb.samplers);
        REQUIRE_FALSE(fxaaRejected.has_value());
        CHECK(fxaaRejected.error().category == core::ErrorCategory::InvalidState);
        CHECK(staleBb.post.ldrTonemapped == ldrBefore);

        // Zero-epoch / released blackboard samplers must also be rejected (not bypassed).
        render::FrameBlackboard zeroEpochBb = staleBb;
        zeroEpochBb.samplers.bindingEpoch = 0u;
        CHECK_FALSE(bloom
                        .addToGraph(
                            graph,
                            {zeroEpochBb.post.hdrSceneColor, zeroEpochBb.samplers.bindingEpoch},
                            pp.bloom)
                        .has_value());
        CHECK_FALSE(
            fxaa.addToGraph(
                    graph, zeroEpochBb.post.ldrTonemapped, fxaaTarget, {}, zeroEpochBb.samplers)
                .has_value());
        zeroEpochBb.samplers = {}; // released empty slots
        CHECK_FALSE(bloom
                        .addToGraph(
                            graph,
                            {zeroEpochBb.post.hdrSceneColor, zeroEpochBb.samplers.bindingEpoch},
                            pp.bloom)
                        .has_value());
        CHECK_FALSE(
            fxaa.addToGraph(
                    graph, zeroEpochBb.post.ldrTonemapped, fxaaTarget, {}, zeroEpochBb.samplers)
                .has_value());

        // Re-preparing passes against epoch2 restores normal registration.
        render::PassPrepareContext sharedCtx2 = baseCtx.withSharedSamplers(shared.slots());
        REQUIRE(fxaa.prepare(sharedCtx2, rhi::Format::Rgba8Unorm).has_value());
        REQUIRE(bloom.prepare(sharedCtx2).has_value());
        // Failed preparation must not invalidate the previous set of three pipelines.
        CHECK_FALSE(bloom.prepare(baseCtx));
        const auto disabled = bloom.addToGraph(graph, {{}, epoch2}, {});
        REQUIRE(disabled);
        CHECK_FALSE(disabled->bloom.valid());
        CHECK(disabled->mipLevels == 0u);
        render::BloomSettings invalid{};
        invalid.mipCount = 9u;
        CHECK_FALSE(bloom.addToGraph(graph, {{}, epoch2}, invalid));
        const auto wrongFormat =
            bloom.addToGraph(graph, {staleBb.post.ldrTonemapped, epoch2}, pp.bloom);
        REQUIRE_FALSE(wrongFormat);
        CHECK(wrongFormat.error().category == core::ErrorCategory::InvalidArguments);
        CHECK_FALSE(graph.hasSetupError());
        const auto chain = bloom.addToGraph(
            graph, {staleBb.post.hdrSceneColor, staleBb.samplers.bindingEpoch}, pp.bloom);
        REQUIRE(chain);
        CHECK(chain->bloom.valid());
        // A separate pyramid, one write per down level and one add per finer level.
        CHECK(chain->bloom.id != staleBb.post.hdrSceneColor.id);
        CHECK(chain->mipLevels == 4u);
        CHECK(chain->bloom.version == 2u * chain->mipLevels - 1u);
        CHECK_FALSE(staleBb.post.bloom.valid());
        REQUIRE(fxaa.addToGraph(graph, staleBb.post.ldrTonemapped, fxaaTarget, {}, staleBb.samplers)
                    .has_value());

        graph.clear();
        bloom.release();
        fxaa.release(device.binding());
        shared.release(device.binding());
        harness.closeAndVerifyClean();
    }
}

TEST_CASE(
    "TransparentForward and OitAccumulation share TransparentBindings validation boundaries",
    "[render-graph-gpu-exec-and-rollback]") {
    auto harness =
        RgGpuHarness::open("transparent-bindings-validation", rhi::BindingBackendPreference::Auto);
    auto& device = *harness.device;
    render::PassPrepareContext baseCtx(device);
    REQUIRE(baseCtx.shaders().loadManifest(fs::path(AR_TEST_SHADER_DIR)).has_value());

    render::SharedSamplers shared;
    REQUIRE(shared.prepare(baseCtx).has_value());
    render::PassPrepareContext sharedCtx = baseCtx.withSharedSamplers(shared.slots());

    render::TransparentForwardPass sortedPass;
    REQUIRE(sortedPass.prepare(sharedCtx).has_value());

    render::OitAccumulationPass oitPass;
    const bool oitSupported = render::evaluateOitSupport(device.caps()).supported;
    if (oitSupported) {
        REQUIRE(oitPass.prepare(sharedCtx).has_value());
    }

    core::FrameLinearArena arena(256u * 1024u, core::MemoryTag::RenderWorld);
    render::RenderGraph graph;

    auto buildBaseline = [&]() {
        arena.reset();
        graph.reset(arena);

        render::RgTextureDesc hdrDesc{};
        hdrDesc.width = 16u;
        hdrDesc.height = 16u;
        hdrDesc.format = rhi::Format::Rgba16Float;

        render::RgTextureDesc depthDesc{};
        depthDesc.width = 16u;
        depthDesc.height = 16u;
        depthDesc.format = rhi::Format::D32Sfloat;

        render::RgTextureDesc cubeDesc{};
        cubeDesc.type = rhi::ImageType::ImageCube;
        cubeDesc.width = 8u;
        cubeDesc.height = 8u;
        cubeDesc.arrayLayers = 6u;
        cubeDesc.format = rhi::Format::Rgba16Float;

        render::RgTextureDesc lutDesc{};
        lutDesc.width = 8u;
        lutDesc.height = 8u;
        lutDesc.format = rhi::Format::Rg16Float;

        render::TransparentForwardInputs base{};
        base.hdr = graph.createTexture("BaseHdr", hdrDesc);
        base.depth = graph.createTexture("BaseDepth", depthDesc);
        base.geometry.vertices = graph.createBuffer(
            "Verts", render::RgBufferDesc{3u * sizeof(render::PackedStaticVertex)});
        base.geometry.indices =
            graph.createBuffer("Idxs", render::RgBufferDesc{3u * sizeof(std::uint32_t)});
        base.geometry.instances =
            graph.createBuffer("Insts", render::RgBufferDesc{3u * sizeof(gpu::InstanceGpu)});
        base.geometry.materials =
            graph.createBuffer("Mats", render::RgBufferDesc{3u * sizeof(gpu::MaterialGpu)});
        base.geometry.frame =
            graph.createBuffer("Frame", render::RgBufferDesc{sizeof(gpu::FrameGpu)});
        base.geometry.materialTextures =
            graph.importBindlessGroup("MatTextures", device.images(), {});
        base.geometry.vertexCount = 3u;
        base.geometry.indexCount = 3u;
        base.geometry.instanceCount = 3u;
        base.geometry.materialCount = 3u;
        base.light = graph.createBuffer("Light", render::RgBufferDesc{sizeof(gpu::LightGpu)});
        base.localLights = graph.createBuffer(
            "LocalLights",
            render::RgBufferDesc{std::uint64_t{gpu::kMaxLocalLights} * sizeof(gpu::LocalLightGpu)});
        base.shadow = graph.createTexture("Shadow", depthDesc);
        base.environment = render::LightingEnvironmentInputs{
            graph.createTexture("Irradiance", cubeDesc),
            graph.createTexture("Specular", cubeDesc),
            graph.createTexture("BrdfLut", lutDesc),
            0.25F};
        return base;
    };

    const std::array<render::TransparentDraw, 3> mixedDraws{{
        {render::SceneDrawCommand{3u, 1u, 0u, 0, 0u},
         0u,
         3.0F,
         render::TransparentPipelineKind::SingleSidedCcw},
        {render::SceneDrawCommand{3u, 1u, 0u, 0, 1u},
         1u,
         2.0F,
         render::TransparentPipelineKind::SingleSidedCw},
        {render::SceneDrawCommand{3u, 1u, 0u, 0, 2u},
         2u,
         1.0F,
         render::TransparentPipelineKind::DoubleSided},
    }};

    auto makeOitInputs = [](const render::TransparentForwardInputs& src) {
        render::OitAccumInputs out{};
        out.depth = src.depth;
        out.geometry = src.geometry;
        out.draws = src.sortedDraws;
        out.light = src.light;
        out.localLights = src.localLights;
        out.localLightCount = src.localLightCount;
        out.shadow = src.shadow;
        out.environment = src.environment;
        out.receiverDepthBias = src.receiverDepthBias;
        out.pcfRadiusTexels = src.pcfRadiusTexels;
        return out;
    };

    // 1. Empty draw list skips pass registration cleanly (OIT creates no transient targets).
    {
        auto in = buildBaseline();
        in.sortedDraws = {};
        auto sortedRes = sortedPass.addToGraph(graph, in);
        REQUIRE(sortedRes.has_value());
        CHECK(*sortedRes == in.hdr);
        if (oitSupported) {
            auto oitRes = oitPass.addToGraph(graph, makeOitInputs(in));
            REQUIRE(oitRes.has_value());
            CHECK_FALSE(oitRes->accum.valid());
            CHECK_FALSE(oitRes->revealage.valid());
        }
    }

    // 2. Valid boundary combinations: 0 local lights, max local lights, shadow/IBL absent, mixed
    // double-sided.
    for (int variant = 0; variant < 4; ++variant) {
        auto in = buildBaseline();
        in.sortedDraws = mixedDraws;
        if (variant == 0) {
            in.localLightCount = 0u;
            in.localLights = {};
        } else if (variant == 1) {
            in.localLightCount = gpu::kMaxLocalLights;
        } else if (variant == 2) {
            in.shadow = std::nullopt;
            in.environment = std::nullopt;
        } else {
            in.shadow = std::nullopt;
        }
        REQUIRE(sortedPass.addToGraph(graph, in).has_value());
        if (oitSupported) {
            auto oitRes = oitPass.addToGraph(graph, makeOitInputs(in));
            REQUIRE(oitRes.has_value());
            CHECK(oitRes->accum.valid());
            CHECK(oitRes->revealage.valid());
        }
    }

    // 3. Invalid inputs must be rejected by both Sorted and OIT via shared validateTransparent().
    auto checkBothReject = [&](auto&& mutator) {
        auto in = buildBaseline();
        in.sortedDraws = mixedDraws;
        mutator(in);
        CHECK_FALSE(sortedPass.addToGraph(graph, in).has_value());
        if (oitSupported) {
            CHECK_FALSE(oitPass.addToGraph(graph, makeOitInputs(in)).has_value());
        }
    };

    checkBothReject([](auto& in) { in.localLightCount = gpu::kMaxLocalLights + 1u; });
    checkBothReject([&](auto& in) {
        in.localLightCount = 2u;
        in.localLights =
            graph.createBuffer("TinyLights", render::RgBufferDesc{sizeof(gpu::LocalLightGpu)});
    });
    checkBothReject([](auto& in) { in.shadow = in.hdr; });                  // non-D32Sfloat shadow
    checkBothReject([](auto& in) { in.environment->irradiance = in.hdr; }); // non-cube IBL
    checkBothReject([](auto& in) { in.environment->brdf = in.depth; });     // depth format LUT
    checkBothReject([](auto& in) {
        in.environment->rotationRadians = std::numeric_limits<float>::quiet_NaN();
    });
    checkBothReject([](auto& in) { in.receiverDepthBias = -0.01F; });
    checkBothReject([](auto& in) { in.pcfRadiusTexels = std::numeric_limits<float>::infinity(); });

    const std::array<render::TransparentDraw, 1> outOfRangeIndex{{
        {render::SceneDrawCommand{4u, 1u, 0u, 0, 0u},
         0u,
         1.0F,
         render::TransparentPipelineKind::DoubleSided},
    }};
    checkBothReject([&](auto& in) { in.sortedDraws = outOfRangeIndex; });

    const std::array<render::TransparentDraw, 1> outOfRangeInstance{{
        {render::SceneDrawCommand{3u, 1u, 0u, 0, 3u},
         0u,
         1.0F,
         render::TransparentPipelineKind::SingleSidedCcw},
    }};
    checkBothReject([&](auto& in) { in.sortedDraws = outOfRangeInstance; });

    graph.clear();
    if (oitSupported) {
        oitPass.release(device.binding());
    }
    sortedPass.release(device.binding());
    shared.release(device.binding());
    harness.closeAndVerifyClean();
}

TEST_CASE(
    "Single FullscreenEffectPass instance supports two distinct same-frame registrations without "
    "overwriting PassData or mutating blackboard on failure",
    "[render-graph-gpu-exec-and-rollback]") {
    for (auto backend :
         {rhi::BindingBackendPreference::Auto, rhi::BindingBackendPreference::DescriptorSet13}) {
        auto harness = RgGpuHarness::open(
            backend == rhi::BindingBackendPreference::Auto ? "shaderlab-multi-heap"
                                                           : "shaderlab-multi-set",
            backend);
        auto& device = *harness.device;
        render::PassPrepareContext baseCtx(device);
        REQUIRE(baseCtx.shaders().loadManifest(fs::path(AR_TEST_SHADER_DIR)).has_value());

        render::SharedSamplers shared;
        REQUIRE(shared.prepare(baseCtx).has_value());
        render::PassPrepareContext sharedCtx = baseCtx.withSharedSamplers(shared.slots());

        render::ShaderLabPass labPass;
        REQUIRE(labPass.prepare(sharedCtx).has_value());

        constexpr std::uint32_t kWidth = 4u;
        constexpr std::uint32_t kHeight = 4u;
        constexpr std::size_t kPixelCount = kWidth * kHeight;
        constexpr std::size_t kByteSize = kPixelCount * 4u * sizeof(std::uint16_t);

        auto rbA = device.buffers().create(
            {kByteSize, rhi::BufferUsage::TransferDst, rhi::MemoryDomain::GpuToCpu});
        auto rbB = device.buffers().create(
            {kByteSize, rhi::BufferUsage::TransferDst, rhi::MemoryDomain::GpuToCpu});
        REQUIRE(rbA);
        REQUIRE(rbB);

        core::FrameLinearArena arena(128u * 1024u, core::MemoryTag::RenderWorld);
        render::RenderGraph graph;
        render::TransientBindingCache cache;
        auto command = device.createCommandContext();
        REQUIRE(command);

        REQUIRE(device.beginFrame());
        arena.reset();
        graph.reset(arena);

        render::RgTextureDesc hdrDesc{};
        hdrDesc.width = kWidth;
        hdrDesc.height = kHeight;
        hdrDesc.format = rhi::Format::Rgba16Float;

        render::RgTexture srcA = graph.createTexture("LabSrcA", hdrDesc);
        render::RgTexture srcB = graph.createTexture("LabSrcB", hdrDesc);
        const render::RgTexture dstA = graph.createTexture("LabDstA", hdrDesc);
        const render::RgTexture dstB = graph.createTexture("LabDstB", hdrDesc);

        // Clear srcA = (0.8, 0.2, 0.1, 1.0) and srcB = (0.1, 0.6, 0.9, 1.0).
        struct ClearData {};
        graph.addRasterPass<ClearData>(
            "ClearLabSources",
            [&](render::RasterPassBuilder& b, ClearData&) {
                srcA = b.writeColor(
                    0u,
                    srcA,
                    rhi::LoadOp::Clear,
                    rhi::StoreOp::Store,
                    rhi::ClearColorValue{{0.8F, 0.2F, 0.1F, 1.0F}});
                srcB = b.writeColor(
                    1u,
                    srcB,
                    rhi::LoadOp::Clear,
                    rhi::StoreOp::Store,
                    rhi::ClearColorValue{{0.1F, 0.6F, 0.9F, 1.0F}});
            },
            [](render::RasterContext&, const ClearData&) {});

        // Registration 1: bright-side 2.0x gain (threshold 0.0 -> all pixels take bright branch).
        render::ShaderLabParams paramsA{};
        paramsA.enabled = true;
        paramsA.values = {0.0F, 2.0F, 0.0F, 0.0F, 0.0F, 0.0F, 0.0F, 0.0F};
        auto outA = labPass.addToGraph(graph, srcA, dstA, paramsA, shared.slots());
        REQUIRE(outA.has_value());

        // Registration 2 on the SAME pass instance in the SAME frame: dim-side 0.5x scale.
        render::ShaderLabParams paramsB{};
        paramsB.enabled = true;
        paramsB.values = {10.0F, 1.0F, 0.5F, 0.0F, 0.0F, 0.0F, 0.0F, 0.0F};
        auto outB = labPass.addToGraph(graph, srcB, dstB, paramsB, shared.slots());
        REQUIRE(outB.has_value());

        auto importRbA = graph.importBuffer(
            "LabRbA",
            device.buffers(),
            *rbA,
            {},
            render::RgBufferSyncState{rhi::PipelineStage::Host, rhi::AccessFlags::HostRead});
        auto importRbB = graph.importBuffer(
            "LabRbB",
            device.buffers(),
            *rbB,
            {},
            render::RgBufferSyncState{rhi::PipelineStage::Host, rhi::AccessFlags::HostRead});
        struct CopyPair {
            render::RgTransferTexture texA, texB;
            render::RgTransferBuffer bufA, bufB;
        };
        graph.addTransferPass<CopyPair>(
            "ReadLabOutputs",
            [&](render::TransferPassBuilder& b, CopyPair& d) {
                d.texA = b.readTexture(*outA);
                d.texB = b.readTexture(*outB);
                d.bufA = b.writeBuffer(importRbA).token;
                d.bufB = b.writeBuffer(importRbB).token;
            },
            [](render::TransferContext& ctx, const CopyPair& d) {
                const rhi::BufferImageCopyRegion region{
                    0u,
                    0u,
                    0u,
                    rhi::ImageAspect::Color,
                    0u,
                    0u,
                    1u,
                    {0, 0, 0},
                    {kWidth, kHeight, 1u}};
                ctx.copyImageToBuffer(d.texA, d.bufA, std::span{&region, 1u});
                ctx.copyImageToBuffer(d.texB, d.bufB, std::span{&region, 1u});
            });

        REQUIRE(graph.compile().has_value());
        auto sp = graph.executeAndSubmit(device, **command, cache);
        REQUIRE(sp.has_value());
        device.endFrame(*sp);
        REQUIRE(device.queues().wait(*sp).has_value());

        auto readPixel0 = [&](rhi::BufferHandle buf) {
            REQUIRE(device.buffers().invalidate(buf).has_value());
            std::array<std::uint16_t, 4> halfs{};
            REQUIRE(device.buffers()
                        .read(buf, 0u, std::as_writable_bytes(std::span{halfs}))
                        .has_value());
            return std::array<float, 4>{
                render::halfToFloat(halfs[0]),
                render::halfToFloat(halfs[1]),
                render::halfToFloat(halfs[2]),
                render::halfToFloat(halfs[3])};
        };

        const auto pxA = readPixel0(*rbA);
        const auto pxB = readPixel0(*rbB);
        CHECK(std::fabs(pxA[0] - 1.6F) < 0.01F);
        CHECK(std::fabs(pxA[1] - 0.4F) < 0.01F);
        CHECK(std::fabs(pxA[2] - 0.2F) < 0.01F);
        CHECK(std::fabs(pxB[0] - 0.05F) < 0.01F);
        CHECK(std::fabs(pxB[1] - 0.30F) < 0.01F);
        CHECK(std::fabs(pxB[2] - 0.45F) < 0.01F);

        // Verify blackboard remains untouched on registration failure (stale sampler epoch).
        arena.reset();
        graph.reset(arena);
        render::FrameBlackboard bb{};
        bb.samplers = shared.slots();
        bb.samplers.bindingEpoch += 1u; // stale epoch mismatch
        bb.post.hdrSceneColor = graph.createTexture("UnchangedHdr", hdrDesc);
        const render::RgTexture before = bb.post.hdrSceneColor;
        const auto failed = labPass.addToGraph(graph, bb.post.hdrSceneColor, paramsA, bb.samplers);
        REQUIRE_FALSE(failed.has_value());
        CHECK(bb.post.hdrSceneColor == before);

        graph.clear();
        cache.clear(device.binding());
        command->reset();
        REQUIRE(device.buffers().destroy(*rbA).has_value());
        REQUIRE(device.buffers().destroy(*rbB).has_value());
        labPass.release();
        shared.release(device.binding());
        shared.release(device.binding()); // idempotent release without double unregister
        harness.closeAndVerifyClean();
    }
}

#ifdef AR_ENABLE_TEST_HOOKS
TEST_CASE(
    "RenderPipeline short-circuits prepare, rolls back on failure, and preserves prior formats",
    "[render-graph-gpu-exec-and-rollback]") {
    auto harness =
        RgGpuHarness::open("rg-pipeline-prepare-rollback", rhi::BindingBackendPreference::Auto);
    auto& device = *harness.device;
    REQUIRE(device.shaders().loadManifest(fs::path(AR_TEST_SHADER_DIR)).has_value());

    render::PassPrepareContext ctx(device);
    render::RenderPipeline pipeline;

    // Retry on the same pipeline after failures at every preparation boundary.
    for (const char* step :
         {"Cull",
          "Shadow",
          "GBuffer",
          "Lighting",
          "Skybox",
          "TransparentForward",
          "ShaderLab",
          "Gtao",
          "Bloom"}) {
        CAPTURE(step);
        render::detail::failNextPipelinePrepareStepForTesting(step);
        auto failedCore = pipeline.prepare(ctx, rhi::Format::Rgba8Unorm);
        REQUIRE_FALSE(failedCore.has_value());
        CHECK_FALSE(pipeline.isOutputPrepared(rhi::Format::Rgba8Unorm));
    }

    // 2. OIT composite failure degrades OIT cleanly while allowing core + first output format.
    render::detail::failNextPipelinePrepareStepForTesting("OitComposite");
    REQUIRE(pipeline.prepare(ctx, rhi::Format::Rgba8Unorm).has_value());
    CHECK(pipeline.isOutputPrepared(rhi::Format::Rgba8Unorm));
    CHECK_FALSE(pipeline.oitSupport().supported);

    // 3. Failure while preparing a second output format does not pollute the first format.
    render::detail::failNextPipelinePrepareStepForTesting("Fxaa");
    auto failedSecond = pipeline.prepare(ctx, rhi::Format::Bgra8Unorm);
    CHECK_FALSE(failedSecond.has_value());
    CHECK(pipeline.isOutputPrepared(rhi::Format::Rgba8Unorm));
    CHECK_FALSE(pipeline.isOutputPrepared(rhi::Format::Bgra8Unorm));

    // 4. Retry second format succeeds and full release clears all formats.
    REQUIRE(pipeline.prepare(ctx, rhi::Format::Bgra8Unorm).has_value());
    CHECK(pipeline.isOutputPrepared(rhi::Format::Bgra8Unorm));

    pipeline.release(device.binding());
    CHECK_FALSE(pipeline.isOutputPrepared(rhi::Format::Rgba8Unorm));
    CHECK_FALSE(pipeline.isOutputPrepared(rhi::Format::Bgra8Unorm));
    harness.closeAndVerifyClean();
}
#endif

TEST_CASE(
    "Late resize reculls the prepared scene without replacing its uploaded world or camera pose",
    "[render-graph-gpu-exec-and-rollback]") {
    auto h = RgGpuHarness::open("view-resize", rhi::BindingBackendPreference::Auto);
    {
        auto mesh = std::make_shared<ar::assets::StaticMesh>();
        mesh->vertices = {
            {{.6F, -.5F, .5F}, {0, 0}}, {{.9F, -.5F, .5F}, {1, 0}}, {{.75F, .5F, .5F}, {.5F, 1}}};
        mesh->indices = {0, 1, 2};
        mesh->width = mesh->height = 1;
        mesh->rgba = {255, 255, 255, 255};
        render::StaticRenderInput source{};
        render::StaticDraw draw{};
        draw.objectId = 1;
        draw.mesh = mesh;
        const glm::mat4 identity{1.F};
        std::memcpy(draw.modelMatrix.data(), &identity, sizeof(identity));
        source.draws.push_back(draw);
        auto world = render::RenderWorld::create(*h.device, source);
        REQUIRE(world);
        render::ViewWorkInput input{};
        input.renderExtent = {200u, 100u};
        input.useGpuCull = false;
        input.indirectCapacity = 1u;
        auto renderer = render::Renderer::create(*h.device, fs::path(AR_TEST_SHADER_DIR));
        REQUIRE(renderer);
        render::PreparedView stale;
        std::uint32_t slot = 0;
        {
            auto opened = render::RenderFrame::begin(**renderer);
            REQUIRE(opened);
            auto frame = std::move(*opened);
            opened->cancel();
            REQUIRE((*renderer)->activeFrameSlot());
            CHECK_FALSE(opened->submit());
            // Raw API calls cannot release or submit the scope's slot.
            CHECK_FALSE((*renderer)->endFrame());
            (*renderer)->cancelFrame();
            CHECK_FALSE((*renderer)->close());
            REQUIRE((*renderer)->activeFrameSlot());
            CHECK_FALSE(render::RenderFrame::begin(**renderer));
            CHECK_FALSE(frame.prepareView(input));
            REQUIRE(frame.prepareWorld(**world, input));
            CHECK_FALSE(frame.prepareWorld(**world, input));
            slot = frame.slot().slotIndex;
            const auto light = frame.worldFrame()->light;
            auto main = frame.prepareView(input);
            REQUIRE(main);
            REQUIRE(main->draws().mainCpuDraws.size() == 1u);
            auto second = input;
            second.viewId = 1;
            second.lighting.intensity += 1.F;
            CHECK_FALSE(frame.prepareView(second));
            second.lighting = input.lighting;
            auto preview = frame.prepareView(second);
            REQUIRE(preview);
            auto resized = input.camera;
            resized.proj[0][0] = 2.F;
            resized.viewProj = resized.proj;
            resized.invViewProj[0][0] = .5F;
            auto moved = resized;
            moved.view[3][0] = 1.F;
            CHECK_FALSE(frame.resizeProjection(*preview, moved, {100u, 100u}));
            CHECK_FALSE(frame.resizeProjection(*preview, resized, {0u, 100u}));
            CHECK(preview->draws().mainCpuDraws.size() == 1u);
            CHECK(preview->input().renderExtent.width == 200u);
            REQUIRE(frame.resizeProjection(*preview, resized, {100u, 100u}));
            CHECK(preview->draws().mainCpuDraws.empty());
            CHECK(preview->stats().visibleCount == 0u);
            const auto view = preview->describe({});
            CHECK(view.camera.viewProj[0][0] == 2.F);
            CHECK(view.renderExtent.width == 100u);
            CHECK(main->draws().mainCpuDraws.size() == 1u);
            CHECK(frame.worldFrame()->light == light);
            CHECK_FALSE(frame.appendSceneView({}, stale));
            stale = std::move(*main);
            CHECK_FALSE(frame.resizeProjection(*main, input.camera, input.renderExtent));
            REQUIRE(frame.resizeProjection(stale, input.camera, input.renderExtent));
        }
        CHECK_FALSE((*renderer)->activeFrameSlot());
        REQUIRE((*world)->waitForSlot(slot));
        bool reused = false;
        for (std::uint32_t i = 0; i <= h.device->frameClock().maxFramesInFlight(); ++i) {
            auto next = render::RenderFrame::begin(**renderer);
            REQUIRE(next);
            if (next->slot().slotIndex != slot) {
                continue;
            }
            REQUIRE(next->prepareWorld(**world, input));
            CHECK_FALSE(next->resizeProjection(stale, input.camera, input.renderExtent));
            const auto rejected = next->appendSceneView({}, stale);
            REQUIRE_FALSE(rejected);
            CHECK(rejected.error().category == core::ErrorCategory::InvalidState);
            reused = true;
            next->cancel();
            next->cancel();
            CHECK_FALSE(next->submit());
            break;
        }
        CHECK(reused);
        REQUIRE((*world)->waitForSlot(slot));
        // Both views are registered in the same graph and submitted once. The first view's
        // CPU vectors are destroyed before recording, exercising graph-owned draw snapshots.
        REQUIRE((*renderer)->prepareOutput(rhi::Format::Rgba8Unorm));
        rhi::ImageDesc desc{};
        desc.format = rhi::Format::Rgba8Unorm;
        desc.width = desc.height = 16u;
        desc.usage = rhi::ImageUsage::ColorAttachment | rhi::ImageUsage::TransferSrc;
        auto left = h.device->images().create(desc);
        auto right = h.device->images().create(desc);
        REQUIRE(left);
        REQUIRE(right);
        auto frame = render::RenderFrame::begin(**renderer);
        REQUIRE(frame);
        input.renderExtent = {16u, 16u};
        input.debugView = render::DebugViewMode::BaseColor;
        REQUIRE(frame->prepareWorld(**world, input));
        for (std::uint32_t id = 0; id < 2; ++id) {
            input.viewId = id;
            input.camera.proj[0][0] = id ? 2.F : 1.F;
            input.camera.viewProj = input.camera.proj;
            input.camera.invViewProj[0][0] = id ? .5F : 1.F;
            auto view = frame->prepareView(input);
            REQUIRE(view);
            CHECK(view->draws().mainCpuDraws.size() == (id ? 0u : 1u));
            const render::RenderOutputTarget target{
                id ? *right : *left,
                desc.format,
                {16u, 16u},
                rhi::ImageLayout::TransferSrc,
                false,
                false};
            const auto added = frame->appendSceneView(target, *view);
            INFO((added ? "view registered" : added.error().message));
            REQUIRE(added);
        }
        const auto submitted = frame->submit();
        INFO((submitted ? "both views submitted" : submitted.error().message));
        REQUIRE(submitted);
        CHECK_FALSE(frame->submit());
        CHECK_FALSE(frame->worldFrame());
        REQUIRE(h.device->queues().wait(*submitted));
        REQUIRE(h.device->images().destroy(*left));
        REQUIRE(h.device->images().destroy(*right));
        REQUIRE((*renderer)->close());
    }
    h.closeAndVerifyClean();
}
