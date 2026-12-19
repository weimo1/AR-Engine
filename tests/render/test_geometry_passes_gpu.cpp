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
#include "passes/geometry/GBufferPass.h"
#include "passes/geometry/GpuCullPass.h"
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
    "Autonomous GPU cull agrees with CPU reference with bounded indirect writes",
    "[render-gpu-vs-cpu-cull-parity]") {
    for (auto backend :
         {rhi::BindingBackendPreference::Auto, rhi::BindingBackendPreference::DescriptorSet13}) {
        auto harness = RgGpuHarness::open(
            backend == rhi::BindingBackendPreference::Auto ? "scene-cull-heap" : "scene-cull-set",
            backend);
        auto& device = *harness.device;
        render::PassPrepareContext prepare(device);
        REQUIRE(prepare.shaders().loadManifest(fs::path(AR_TEST_SHADER_DIR)).has_value());
        render::GpuCullPass cull;
        REQUIRE(cull.prepare(prepare).has_value());

        ar::gpu::InstanceGpu visible{};
        visible.modelMatrix = glm::mat4{1.0F};
        visible.boundsMin = {-0.25F, -0.25F, 0.25F, 0.0F};
        visible.boundsMax = {0.25F, 0.25F, 0.75F, 0.0F};
        visible.indexCount = 3u;
        visible.firstIndex = 2u;
        visible.vertexOffset = -1;
        auto outside = visible;
        outside.modelMatrix[3].x = 3.0F;
        auto tangent = visible;
        tangent.modelMatrix[3].x = 1.25F;
        const std::array instances{visible, outside, tangent};
        ar::gpu::FrameGpu frame{};
        frame.viewProj = glm::mat4{1.0F};

        const auto makeBuffer =
            [&](std::uint64_t size, rhi::BufferUsage usage, rhi::MemoryDomain memory) {
                auto made = device.buffers().create(rhi::BufferDesc{size, usage, memory});
                REQUIRE(made.has_value());
                return *made;
            };
        const auto instanceBuffer = makeBuffer(
            sizeof(instances), rhi::BufferUsage::StorageBuffer, rhi::MemoryDomain::CpuToGpu);
        const auto frameBuffer =
            makeBuffer(sizeof(frame), rhi::BufferUsage::StorageBuffer, rhi::MemoryDomain::CpuToGpu);
        const auto readback = makeBuffer(
            8u + 3u * sizeof(render::SceneDrawCommand),
            rhi::BufferUsage::TransferDst,
            rhi::MemoryDomain::GpuToCpu);
        REQUIRE(device.buffers()
                    .write(instanceBuffer, 0u, std::as_bytes(std::span{instances}))
                    .has_value());
        REQUIRE(device.buffers()
                    .write(frameBuffer, 0u, std::as_bytes(std::span{&frame, 1u}))
                    .has_value());
        auto context = device.createCommandContext(rhi::QueueType::Graphics);
        REQUIRE(context.has_value());
        core::FrameLinearArena arena(256u * 1024u, core::MemoryTag::RenderWorld);
        render::RenderGraph graph;
        render::TransientBindingCache bindings;
        for (const bool emptyView : {false, true}) {
            frame.viewProj = glm::mat4{1.0F};
            if (emptyView) {
                frame.viewProj[3].x = 6.0F;
            }
            REQUIRE(device.buffers()
                        .write(frameBuffer, 0u, std::as_bytes(std::span{&frame, 1u}))
                        .has_value());
            for (const std::uint32_t count : {3u, 0u}) {
                for (const std::uint32_t capacity : {3u, 1u, 0u}) {
                    CAPTURE(backend, count, capacity);
                    REQUIRE(device.beginFrame().has_value());
                    arena.reset();
                    graph.reset(arena);
                    const render::RgBufferSyncState hostWrite{
                        rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite};
                    const auto rgInstances = graph.importBuffer(
                        "Instances", device.buffers(), instanceBuffer, hostWrite);
                    const auto rgFrame =
                        graph.importBuffer("Frame", device.buffers(), frameBuffer, hostWrite);
                    const auto rgReadback = graph.importBuffer(
                        "Readback",
                        device.buffers(),
                        readback,
                        {},
                        render::RgBufferSyncState{
                            rhi::PipelineStage::Host, rhi::AccessFlags::HostRead});
                    const auto output = cull.addToGraph(
                        graph, render::GpuCullInputs{rgInstances, rgFrame, count, capacity});
                    REQUIRE(output.has_value());
                    struct CopyData {
                        render::RgTransferBuffer commands;
                        render::RgTransferBuffer counts;
                        render::RgTransferBuffer readback;
                    };
                    static_cast<void>(graph.addTransferPass<CopyData>(
                        "CullReadback",
                        [&](render::TransferPassBuilder& builder, CopyData& data) {
                            data.commands = builder.readBuffer(output->commands);
                            data.counts = builder.readBuffer(output->counts);
                            data.readback = builder.writeBuffer(rgReadback).token;
                        },
                        [capacity](render::TransferContext& ctx, const CopyData& data) {
                            const rhi::BufferCopyRegion countsCopy{0u, 0u, 8u};
                            ctx.copyBuffer(data.counts, data.readback, std::span{&countsCopy, 1u});
                            if (capacity != 0u) {
                                const rhi::BufferCopyRegion commandsCopy{
                                    0u, 8u, capacity * sizeof(render::SceneDrawCommand)};
                                ctx.copyBuffer(
                                    data.commands, data.readback, std::span{&commandsCopy, 1u});
                            }
                        }));
                    REQUIRE(graph.compile().has_value());
                    auto submitted = graph.executeAndSubmit(device, **context, bindings);
                    REQUIRE(submitted.has_value());
                    device.endFrame(*submitted);
                    REQUIRE(device.queues().wait(*submitted).has_value());
                    REQUIRE(device.buffers().invalidate(readback).has_value());
                    std::array<std::uint32_t, 2> counts{};
                    REQUIRE(device.buffers()
                                .read(readback, 0u, std::as_writable_bytes(std::span{counts}))
                                .has_value());
                    const auto reference = render::cpuCullReference(
                        std::span{instances}.first(count), frame.viewProj, capacity);
                    CHECK(counts[0] == reference.visibleCount);
                    REQUIRE(counts[1] == reference.commands.size());
                    std::vector<render::SceneDrawCommand> commands(counts[1]);
                    if (!commands.empty()) {
                        REQUIRE(device.buffers()
                                    .read(readback, 8u, std::as_writable_bytes(std::span{commands}))
                                    .has_value());
                    }
                    std::vector<std::uint32_t> ids;
                    for (const auto& command : commands) {
                        CHECK(command.indexCount == visible.indexCount);
                        CHECK(command.instanceCount == 1u);
                        CHECK(command.firstIndex == visible.firstIndex);
                        CHECK(command.vertexOffset == visible.vertexOffset);
                        CHECK((command.firstInstance == 0u || command.firstInstance == 2u));
                        ids.push_back(command.firstInstance);
                    }
                    std::ranges::sort(ids);
                    CHECK(std::adjacent_find(ids.begin(), ids.end()) == ids.end());
                    if (capacity >= reference.visibleCount) {
                        std::vector<std::uint32_t> expectedIds;
                        for (const auto& expected : reference.commands) {
                            expectedIds.push_back(expected.firstInstance);
                        }
                        std::ranges::sort(expectedIds);
                        CHECK(ids == expectedIds);
                    }
                }
            }
        }
        // Verify GpuCullPass input contracts and checked registration failure propagation.
        {
            render::GpuCullPass unprepared;
            arena.reset();
            graph.reset(arena);
            const auto unprepErr = unprepared.addToGraph(graph, {});
            REQUIRE_FALSE(unprepErr);
            CHECK(unprepErr.error().category == core::ErrorCategory::InvalidState);

            const auto okFrame = graph.createBuffer("Frame", {sizeof(gpu::FrameGpu)});
            const auto shortInstances =
                graph.createBuffer("ShortInstances", {sizeof(gpu::InstanceGpu) - 4u});
            const auto okInstances =
                graph.createBuffer("OkInstances", {sizeof(gpu::InstanceGpu) * 2u});

            // Instance prefix too small -> InvalidArguments naming instances.
            const auto shortErr =
                cull.addToGraph(graph, render::GpuCullInputs{shortInstances, okFrame, 1u, 1u});
            REQUIRE_FALSE(shortErr);
            CHECK(shortErr.error().category == core::ErrorCategory::InvalidArguments);
            CHECK(shortErr.error().message.find("GpuCullPass.instances") != std::string::npos);

            // Zero instances still requires a valid instances buffer handle.
            const auto zeroInvalidErr =
                cull.addToGraph(graph, render::GpuCullInputs{render::RgBuffer{}, okFrame, 0u, 0u});
            REQUIRE_FALSE(zeroInvalidErr);
            CHECK(zeroInvalidErr.error().category == core::ErrorCategory::InvalidArguments);

            // Cross-graph handle is rejected.
            core::FrameLinearArena otherArena(64u * 1024u, core::MemoryTag::RenderWorld);
            render::RenderGraph otherGraph;
            otherGraph.reset(otherArena);
            const auto foreignFrame =
                otherGraph.createBuffer("ForeignFrame", {sizeof(gpu::FrameGpu)});
            const auto foreignErr =
                cull.addToGraph(graph, render::GpuCullInputs{okInstances, foreignFrame, 1u, 1u});
            REQUIRE_FALSE(foreignErr);
            CHECK(foreignErr.error().category == core::ErrorCategory::InvalidArguments);

            // Zero instances with valid handle succeeds.
            CHECK(cull.addToGraph(graph, render::GpuCullInputs{okInstances, okFrame, 0u, 0u})
                      .has_value());
            graph.clear();
        }
        REQUIRE(device.waitIdle().has_value());
        bindings.clear(device.binding());
        REQUIRE(device.buffers().destroy(instanceBuffer).has_value());
        REQUIRE(device.buffers().destroy(frameBuffer).has_value());
        REQUIRE(device.buffers().destroy(readback).has_value());
        harness.closeAndVerifyClean();
    }
}

TEST_CASE(
    "Autonomous GBuffer matches direct and indirect geometry in every attachment",
    "[render-gbuffer-direct-indirect-parity]") {
    std::vector<std::byte> heapReference;
    for (auto backend :
         {rhi::BindingBackendPreference::Auto, rhi::BindingBackendPreference::DescriptorSet13}) {
        auto harness = RgGpuHarness::open(
            backend == rhi::BindingBackendPreference::Auto ? "gbuffer-heap" : "gbuffer-set",
            backend);
        auto& device = *harness.device;
        if (backend == rhi::BindingBackendPreference::Auto) {
            REQUIRE(device.binding().backend() == rhi::BindingBackend::DescriptorHeap14);
        }
        render::PassPrepareContext prepare(device);
        REQUIRE(prepare.shaders().loadManifest(fs::path(AR_TEST_SHADER_DIR)).has_value());
        render::GBufferPass pass;
        render::GpuCullPass cull;
        REQUIRE(pass.prepare(prepare).has_value());
        REQUIRE(cull.prepare(prepare).has_value());
        constexpr std::uint32_t width = 16u;
        constexpr std::uint64_t pixels = width * width;
        constexpr std::array<std::uint64_t, 5> offsets{
            0u, pixels * 4u, pixels * 12u, pixels * 14u, pixels * 22u};
        constexpr std::uint64_t byteCount = pixels * 26u;

        const std::array<render::PackedStaticVertex, 3> vertices{
            {{{-0.8F, -0.8F, 0.5F}, {0.F, 0.F}, {0.F, 0.6F, 0.8F}},
             {{0.8F, -0.8F, 0.5F}, {1.F, 0.F}, {0.F, 0.6F, 0.8F}},
             {{0.F, 0.8F, 0.5F}, {0.5F, 1.F}, {0.F, 0.6F, 0.8F}}}};
        const std::array<std::uint32_t, 3> indices{0u, 1u, 2u};
        ar::gpu::InstanceGpu nearObject{};
        nearObject.modelMatrix = glm::mat4{1.0F};
        nearObject.modelMatrix[2].z = 0.5F;
        nearObject.modelMatrix[3].z = 0.5F;
        nearObject.normalColumn0 = {1.F, 0.F, 0.F, 0.F};
        nearObject.normalColumn1 = {0.F, 1.F, 0.F, 0.F};
        nearObject.normalColumn2 = {0.F, 0.F, 2.F, 0.F};
        nearObject.boundsMin = {-0.8F, -0.8F, 0.5F, 0.F};
        nearObject.boundsMax = {0.8F, 0.8F, 0.5F, 0.F};
        nearObject.indexCount = 3u;
        auto farObject = nearObject;
        farObject.modelMatrix[3].z = 0.0F;
        farObject.materialIndex = 1u;
        auto outsideObject = nearObject;
        outsideObject.modelMatrix[3].x = 4.F;
        const std::array instances{nearObject, farObject, outsideObject};
        ar::gpu::FrameGpu frame{};
        frame.view = glm::mat4{1.F};
        frame.viewProj = glm::mat4{1.F};

        std::vector<rhi::BufferHandle> buffers;
        const auto buffer = [&](std::span<const std::byte> bytes, rhi::BufferUsage usage) {
            auto created = device.buffers().create(
                rhi::BufferDesc{bytes.size(), usage, rhi::MemoryDomain::CpuToGpu});
            REQUIRE(created.has_value());
            REQUIRE(device.buffers().write(*created, 0u, bytes).has_value());
            buffers.push_back(*created);
            return *created;
        };
        const auto vb = buffer(std::as_bytes(std::span{vertices}), rhi::BufferUsage::VertexBuffer);
        const auto ib = buffer(std::as_bytes(std::span{indices}), rhi::BufferUsage::IndexBuffer);
        const auto instancesBuffer =
            buffer(std::as_bytes(std::span{instances}), rhi::BufferUsage::StorageBuffer);
        const auto frameBuffer =
            buffer(std::as_bytes(std::span{&frame, 1u}), rhi::BufferUsage::StorageBuffer);
        const std::array<render::SceneDrawCommand, 2> sentinelCommands{
            render::SceneDrawCommand{3u, 1u, 0u, 0, 1u},
            render::SceneDrawCommand{3u, 1u, 0u, 0, 0u}};
        const std::array<std::uint32_t, 2> sentinelCounts{2u, 1u};
        const auto sentinelCommandBuffer =
            buffer(std::as_bytes(std::span{sentinelCommands}), rhi::BufferUsage::IndirectBuffer);
        const auto sentinelCountBuffer =
            buffer(std::as_bytes(std::span{sentinelCounts}), rhi::BufferUsage::IndirectBuffer);
        auto rb = device.buffers().create(
            rhi::BufferDesc{byteCount, rhi::BufferUsage::TransferDst, rhi::MemoryDomain::GpuToCpu});
        REQUIRE(rb.has_value());
        buffers.push_back(*rb);

        // Same encoded bytes have distinct color/data formats, preserving the E1a color contract.
        std::vector<rhi::ImageHandle> textures;
        std::vector<rhi::BindlessHandle> textureBindings;
        const std::array<std::uint8_t, 4> texel{128u, 64u, 192u, 255u};
        const auto upload = buffer(std::as_bytes(std::span{texel}), rhi::BufferUsage::TransferSrc);
        core::FrameLinearArena arena(512u * 1024u, core::MemoryTag::RenderWorld);
        render::RenderGraph graph;
        render::TransientBindingCache bindings;
        auto command = device.createCommandContext(rhi::QueueType::Graphics);
        REQUIRE(command.has_value());
        const render::RgBufferSyncState hostWrite{
            rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite};
        std::array<std::uint32_t, 2> textureSlots{};
        for (std::size_t i = 0u; i < textureSlots.size(); ++i) {
            rhi::ImageDesc desc{};
            desc.width = 1u;
            desc.height = 1u;
            desc.format = i == 0u ? rhi::Format::Rgba8Srgb : rhi::Format::Rgba8Unorm;
            desc.usage = rhi::ImageUsage::Sampled | rhi::ImageUsage::TransferDst;
            auto image = device.images().create(desc);
            REQUIRE(image.has_value());
            textures.push_back(*image);
            REQUIRE(device.beginFrame().has_value());
            arena.reset();
            graph.reset(arena);
            const auto source = graph.importBuffer("Texel", device.buffers(), upload, hostWrite);
            const auto target = graph.importTexture(
                "Texture", device.images(), *image, rhi::ImageLayout::ShaderReadOnly);
            struct Upload {
                render::RgTransferBuffer src;
                render::RgTransferTexture dst;
            };
            static_cast<void>(graph.addTransferPass<Upload>(
                "MaterialUpload",
                [&](render::TransferPassBuilder& b, Upload& d) {
                    d.src = b.readBuffer(source);
                    d.dst = b.writeTexture(target).token;
                },
                [](render::TransferContext& ctx, const Upload& d) {
                    const rhi::BufferImageCopyRegion region{
                        0u, 0u, 0u, rhi::ImageAspect::Color, 0u, 0u, 1u, {0, 0, 0}, {1u, 1u, 1u}};
                    ctx.copyBufferToImage(d.src, d.dst, std::span{&region, 1u});
                }));
            REQUIRE(graph.compile().has_value());
            auto submitted = graph.executeAndSubmit(device, **command, bindings);
            REQUIRE(submitted.has_value());
            device.endFrame(*submitted);
            REQUIRE(device.queues().wait(*submitted).has_value());
            auto view = device.images().createView(rhi::ImageViewDesc{*image});
            REQUIRE(view.has_value());
            auto registered = device.binding().registerSampledImage(*view);
            REQUIRE(registered.has_value());
            textureBindings.push_back(registered->handle);
            textureSlots[i] = registered->shaderIndex;
        }

        ar::gpu::MaterialGpu nearMaterial{};
        nearMaterial.baseColorFactor = {0.5F, 0.75F, 0.25F, 1.F};
        nearMaterial.emissiveFactorAndNormalScale = {0.05F, 0.1F, 0.2F, 1.F};
        nearMaterial.metallicRoughnessAoCutoff = {0.4F, 0.7F, 0.8F, 0.5F};
        nearMaterial.uvScaleOffset = {1.F, 1.F, 0.F, 0.F};
        nearMaterial.textureSlots0 = {textureSlots[0], textureSlots[1], 0u, textureSlots[0]};
        nearMaterial.textureSlots1.x = textureSlots[1];
        nearMaterial.flagsAndMeta.x = 2u | 4u; // textured emissive and AO
        auto farMaterial = nearMaterial;
        farMaterial.baseColorFactor = {1.F, 0.F, 0.F, 1.F};
        const std::array materials{nearMaterial, farMaterial};
        const auto materialsBuffer =
            buffer(std::as_bytes(std::span{materials}), rhi::BufferUsage::StorageBuffer);
        const auto reference = render::cpuCullReference(instances, frame.viewProj, 3u);
        REQUIRE(reference.commands.size() == 2u);

        const auto capture = [&](bool indirect,
                                 std::uint32_t capacity,
                                 bool sentinel,
                                 bool mutateAndDestroyDirectSource = false,
                                 bool emptyDirect = false) {
            REQUIRE(device.beginFrame().has_value());
            arena.reset();
            graph.reset(arena);
            render::SceneGeometryInputs geometry{};
            geometry.vertices = graph.importBuffer("Vertices", device.buffers(), vb, hostWrite);
            geometry.indices = graph.importBuffer("Indices", device.buffers(), ib, hostWrite);
            geometry.instances =
                graph.importBuffer("Instances", device.buffers(), instancesBuffer, hostWrite);
            geometry.materials =
                graph.importBuffer("Materials", device.buffers(), materialsBuffer, hostWrite);
            geometry.frame = graph.importBuffer("Frame", device.buffers(), frameBuffer, hostWrite);
            geometry.materialTextures =
                graph.importBindlessGroup("MaterialTextures", device.images(), textures);
            geometry.vertexCount = 3u;
            geometry.indexCount = 3u;
            geometry.instanceCount = 3u;
            geometry.materialCount = 2u;
            geometry.directDraws =
                emptyDirect
                    ? std::span<const render::SceneDrawCommand>{}
                    : (sentinel ? std::span{sentinelCommands}.first(1u)
                                : std::span<const render::SceneDrawCommand>{reference.commands});
            geometry.capacity = capacity;
            if (indirect && sentinel) {
                geometry.indirect = render::GpuCullOutputs{
                    graph.importBuffer(
                        "SentinelCommands", device.buffers(), sentinelCommandBuffer, hostWrite),
                    graph.importBuffer(
                        "SentinelCounts", device.buffers(), sentinelCountBuffer, hostWrite)};
            } else if (indirect) {
                auto culled = cull.addToGraph(
                    graph, {geometry.instances, geometry.frame, geometry.instanceCount, capacity});
                REQUIRE(culled.has_value());
                geometry.indirect = *culled;
            }
            auto invalid = geometry;
            invalid.instanceCount = 4u;
            CHECK_FALSE(pass.addToGraph(graph, invalid, {width, width}).has_value());
            invalid = geometry;
            invalid.materialCount = 0u;
            CHECK_FALSE(pass.addToGraph(graph, invalid, {width, width}).has_value());
            invalid = geometry;
            invalid.frame = {};
            CHECK_FALSE(pass.addToGraph(graph, invalid, {width, width}).has_value());
            if (geometry.indirect) {
                invalid = geometry;
                invalid.capacity = capacity + 4u;
                CHECK_FALSE(pass.addToGraph(graph, invalid, {width, width}).has_value());
            }
            const std::array badDraw{render::SceneDrawCommand{4u, 1u, 0u, 0, 0u}};
            invalid = geometry;
            invalid.indirect.reset();
            invalid.directDraws = badDraw;
            CHECK_FALSE(pass.addToGraph(graph, invalid, {width, width}).has_value());
            std::expected<render::GBufferOutputs, core::Error> output = std::unexpected(
                core::Error{core::ErrorCategory::InternalError, core::ErrorStage::Validation, ""});
            if (mutateAndDestroyDirectSource && !indirect) {
                {
                    std::vector<render::SceneDrawCommand> ephemeralDraws(
                        geometry.directDraws.begin(), geometry.directDraws.end());
                    geometry.directDraws = ephemeralDraws;
                    output = pass.addToGraph(graph, geometry, {width, width});
                    // Overwrite and destroy the caller's container immediately after addToGraph()
                    // to prove GBufferPass froze its direct draw commands into the graph arena.
                    for (auto& cmd : ephemeralDraws) {
                        cmd = render::SceneDrawCommand{999u, 99u, 999u, 99, 99u};
                    }
                    ephemeralDraws.clear();
                    ephemeralDraws.shrink_to_fit();
                }
                geometry.directDraws = {};
            } else {
                output = pass.addToGraph(graph, geometry, {width, width});
            }
            REQUIRE(output.has_value());
            if (!indirect && emptyDirect) {
                CHECK(graph.frameCopiedBytes() == 0u);
            }
            const auto readback = graph.importBuffer(
                "Readback",
                device.buffers(),
                *rb,
                {},
                render::RgBufferSyncState{rhi::PipelineStage::Host, rhi::AccessFlags::HostRead});
            struct Copy {
                std::array<render::RgTransferTexture, 5> source;
                render::RgTransferBuffer destination;
            };
            const std::array images{
                output->baseColor,
                output->normal,
                output->material,
                output->emissiveAo,
                output->depth};
            static_cast<void>(graph.addTransferPass<Copy>(
                "GBufferReadback",
                [&](render::TransferPassBuilder& b, Copy& d) {
                    for (std::size_t i = 0u; i < images.size(); ++i) {
                        d.source[i] = b.readTexture(images[i]);
                    }
                    d.destination = b.writeBuffer(readback).token;
                },
                [](render::TransferContext& ctx, const Copy& d) {
                    for (std::size_t i = 0u; i < d.source.size(); ++i) {
                        const rhi::BufferImageCopyRegion region{
                            offsets[i],
                            0u,
                            0u,
                            i == 4u ? rhi::ImageAspect::Depth : rhi::ImageAspect::Color,
                            0u,
                            0u,
                            1u,
                            {0, 0, 0},
                            {width, width, 1u}};
                        ctx.copyImageToBuffer(d.source[i], d.destination, std::span{&region, 1u});
                    }
                }));
            REQUIRE(graph.compile().has_value());
            auto submitted = graph.executeAndSubmit(device, **command, bindings);
            REQUIRE(submitted.has_value());
            device.endFrame(*submitted);
            REQUIRE(device.queues().wait(*submitted).has_value());
            REQUIRE(device.buffers().invalidate(*rb).has_value());
            std::vector<std::byte> result(byteCount);
            REQUIRE(device.buffers().read(*rb, 0u, result).has_value());
            return result;
        };

        const auto direct = capture(false, 3u, false);
        CHECK(capture(false, 3u, false, true, false) == direct);
        CHECK(capture(true, 3u, false) == direct);
        CHECK(capture(true, 2u, true) == capture(false, 2u, true));
        const auto empty = capture(true, 0u, false);
        CHECK(capture(false, 0u, false, false, true) == empty);
        // Tiny-arena allocation failure on GBuffer Direct rejects addToGraph without compiling or
        // submitting, and recovers cleanly after clear/reset.
        {
            arena.reset();
            graph.reset(arena);
            render::SceneGeometryInputs geometry{};
            geometry.vertices = graph.importBuffer("Vertices", device.buffers(), vb, hostWrite);
            geometry.indices = graph.importBuffer("Indices", device.buffers(), ib, hostWrite);
            geometry.instances =
                graph.importBuffer("Instances", device.buffers(), instancesBuffer, hostWrite);
            geometry.materials =
                graph.importBuffer("Materials", device.buffers(), materialsBuffer, hostWrite);
            geometry.frame = graph.importBuffer("Frame", device.buffers(), frameBuffer, hostWrite);
            geometry.materialTextures =
                graph.importBindlessGroup("MaterialTextures", device.images(), textures);
            geometry.vertexCount = 3u;
            geometry.indexCount = 3u;
            geometry.instanceCount = 3u;
            geometry.materialCount = 2u;
            geometry.directDraws = reference.commands;
            arena.setMaxBytes(arena.usedBytes() + sizeof(render::SceneDrawCommand));
            const auto failed = pass.addToGraph(graph, geometry, {width, width});
            REQUIRE_FALSE(failed.has_value());
            CHECK(failed.error().category == core::ErrorCategory::OutputFailed);
            CHECK(failed.error().message.find("GBuffer") != std::string::npos);
            CHECK(graph.hasSetupError());
            CHECK_FALSE(graph.compile().has_value());
            graph.clear();
            arena.setMaxBytes(0u);
            arena.reset();
            CHECK(capture(false, 3u, false, true, false) == direct);
        }
        // baseColor/normal/material and depth clear to zero; emissiveAo clears to (0, 0, 0, 1).
        const auto zeroRange = [&](std::size_t begin, std::size_t end) {
            return std::ranges::all_of(
                std::span(empty).subspan(begin, end - begin),
                [](std::byte b) { return b == std::byte{}; });
        };
        CHECK(zeroRange(0u, offsets[3]));
        CHECK(zeroRange(offsets[4], empty.size()));
        bool emissiveAoDefaultOne = true;
        for (std::size_t p = 0u; p < static_cast<std::size_t>(width) * width; ++p) {
            const std::size_t px = offsets[3] + p * 8u;
            std::uint16_t rgba[4]{};
            std::memcpy(rgba, empty.data() + px, sizeof(rgba));
            if (rgba[0] != 0u || rgba[1] != 0u || rgba[2] != 0u ||
                std::fabs(render::halfToFloat(rgba[3]) - 1.0F) >= 1e-3F) {
                emissiveAoDefaultOne = false;
                break;
            }
        }
        CHECK(emissiveAoDefaultOne);
        if (heapReference.empty()) {
            heapReference = direct;
        } else {
            CHECK(direct == heapReference);
        }

        const auto byte = [&](std::uint64_t offset) {
            return std::to_integer<unsigned>(direct[offset]);
        };
        // The unflipped projection and negative viewport place the broad triangle edge at
        // the bottom. Direct/indirect parity alone would miss a shared vertical flip.
        CHECK(byte((3u * width + 3u) * 4u) == 0u);
        CHECK(byte((12u * width + 3u) * 4u) > 0u);
        const std::uint64_t center = 8u * width + 8u;
        const auto srgb = [](float value) {
            return value <= 0.04045F ? value / 12.92F : std::pow((value + 0.055F) / 1.055F, 2.4F);
        };
        const std::array colorBytes{128.F, 64.F, 192.F};
        const std::array factors{0.5F, 0.75F, 0.25F};
        for (std::size_t i = 0u; i < 3u; ++i) {
            const auto expected =
                static_cast<int>(std::lround(srgb(colorBytes[i] / 255.F) * factors[i] * 255.F));
            CHECK(std::abs(static_cast<int>(byte(center * 4u + i)) - expected) <= 1);
        }
        CHECK(std::abs(static_cast<int>(byte(offsets[2] + center * 2u)) - 77) <= 1);
        CHECK(std::abs(static_cast<int>(byte(offsets[2] + center * 2u + 1u)) - 45) <= 1);
        CHECK(byte(center * 4u + 3u) == 255u);
        const auto half = [&](std::uint64_t offset) {
            std::uint16_t bits{};
            std::memcpy(&bits, direct.data() + offset, sizeof(bits));
            const auto exponent = (bits >> 10u) & 31u;
            const float mantissa = static_cast<float>(bits & 1023u);
            const float value =
                exponent == 0u
                    ? std::ldexp(mantissa, -24)
                    : std::ldexp(1.F + mantissa / 1024.F, static_cast<int>(exponent) - 15);
            return (bits & 0x8000u) ? -value : value;
        };
        CHECK(std::abs(half(offsets[1] + center * 8u + 2u) - 0.6F / std::sqrt(2.92F)) < 0.001F);
        CHECK(std::abs(half(offsets[1] + center * 8u + 4u) - 1.6F / std::sqrt(2.92F)) < 0.001F);
        CHECK(half(offsets[1] + center * 8u) == 0.F);
        const std::array emissiveFactors{0.05F, 0.1F, 0.2F};
        for (std::size_t i = 0u; i < 3u; ++i) {
            const auto expected = emissiveFactors[i] * srgb(colorBytes[i] / 255.F);
            CHECK(std::abs(half(offsets[3] + center * 8u + i * 2u) - expected) < 0.001F);
        }
        CHECK(
            std::abs(half(offsets[3] + center * 8u + 6u) - (0.2F + 0.8F * 128.F / 255.F)) < 0.001F);
        float depth{};
        std::memcpy(&depth, direct.data() + offsets[4] + center * 4u, sizeof(depth));
        CHECK(depth == 0.75F);
        for (std::size_t i = 0u; i < offsets.size(); ++i) {
            CHECK(byte(offsets[i]) == 0u);
        }

        REQUIRE(device.waitIdle().has_value());
        pass.release(device.binding());
        bindings.clear(device.binding());
        for (auto handle : textureBindings) {
            device.binding().unregister(handle);
        }
        for (auto image : textures) {
            REQUIRE(device.images().destroy(image).has_value());
        }
        for (auto handle : buffers) {
            REQUIRE(device.buffers().destroy(handle).has_value());
        }
        harness.closeAndVerifyClean();
    }
}

TEST_CASE(
    "Autonomous shadow depth uses standard Z, light-space culling and emitted indirect counts",
    "[render-shadow-depth-parity]") {
    std::vector<std::byte> heapReference;
    for (auto backend :
         {rhi::BindingBackendPreference::Auto, rhi::BindingBackendPreference::DescriptorSet13}) {
        auto h = RgGpuHarness::open(
            backend == rhi::BindingBackendPreference::Auto ? "shadow-heap" : "shadow-set", backend);
        auto& dev = *h.device;
        render::PassPrepareContext prep(dev);
        REQUIRE(prep.shaders().loadManifest(fs::path(AR_TEST_SHADER_DIR)));
        render::ShadowPass shadow;
        render::GpuCullPass cull;
        REQUIRE(shadow.prepare(prep));
        REQUIRE(cull.prepare(prep));
        const std::array<render::PackedStaticVertex, 3> vertices{
            {{{-.8F, -.8F, 0.F}}, {{.8F, -.8F, 0.F}}, {{0.F, .2F, 0.F}}}};
        const std::array<std::uint32_t, 3> indices{0, 1, 2};
        gpu::InstanceGpu far{};
        far.modelMatrix = glm::mat4{1.F};
        far.modelMatrix[3] = {2, 0, .6F, 1};
        far.boundsMin = {-.8F, -.8F, 0, 0};
        far.boundsMax = {.8F, .2F, 0, 0};
        far.indexCount = 3;
        auto near = far;
        near.modelMatrix[3].z = .2F;
        const std::array instances{far, near};
        gpu::FrameGpu frame{};
        frame.viewProj = glm::mat4{1.F};
        frame.viewProj[3].x = -2.F;
        render::DirectionalShadowView light{};
        light.resolution = 64;
        std::memcpy(light.lightViewProj.data(), &frame.viewProj, sizeof(frame.viewProj));
        CHECK(render::cpuCullReference(instances, glm::mat4{1.F}, 2).visibleCount == 0);
        const auto reference = render::cpuCullReference(instances, frame.viewProj, 2);
        REQUIRE(reference.commands.size() == 2);
        std::vector<rhi::BufferHandle> owned;
        const auto make = [&](std::span<const std::byte> bytes, rhi::BufferUsage usage) {
            auto buffer = dev.buffers().create(
                rhi::BufferDesc{bytes.size(), usage, rhi::MemoryDomain::CpuToGpu});
            REQUIRE(buffer);
            REQUIRE(dev.buffers().write(*buffer, 0, bytes));
            owned.push_back(*buffer);
            return *buffer;
        };
        const auto vb = make(std::as_bytes(std::span{vertices}), rhi::BufferUsage::VertexBuffer);
        const auto ib = make(std::as_bytes(std::span{indices}), rhi::BufferUsage::IndexBuffer);
        const auto inst =
            make(std::as_bytes(std::span{instances}), rhi::BufferUsage::StorageBuffer);
        const auto lightFrame =
            make(std::as_bytes(std::span{&frame, 1u}), rhi::BufferUsage::StorageBuffer);
        const std::array<render::SceneDrawCommand, 2> commands{{{3, 1, 0, 0, 0}, {3, 1, 0, 0, 1}}};
        const std::array<std::uint32_t, 2> oneCount{2, 1}, zeroCount{2, 0};
        const auto cmdBuffer =
            make(std::as_bytes(std::span{commands}), rhi::BufferUsage::IndirectBuffer);
        const auto one = make(std::as_bytes(std::span{oneCount}), rhi::BufferUsage::IndirectBuffer);
        const auto zero =
            make(std::as_bytes(std::span{zeroCount}), rhi::BufferUsage::IndirectBuffer);
        auto readback = dev.buffers().create(
            rhi::BufferDesc{
                64u * 64u * 4u, rhi::BufferUsage::TransferDst, rhi::MemoryDomain::GpuToCpu});
        REQUIRE(readback);
        core::FrameLinearArena arena;
        render::RenderGraph graph;
        render::TransientBindingCache cache;
        auto command = dev.createCommandContext();
        REQUIRE(command);
        const render::RgBufferSyncState host{rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite};
        const auto capture = [&](int mode) {
            REQUIRE(dev.beginFrame());
            arena.reset();
            graph.reset(arena);
            render::SceneGeometryInputs geometry{};
            geometry.vertices = graph.importBuffer("Vertices", dev.buffers(), vb, host);
            geometry.indices = graph.importBuffer("Indices", dev.buffers(), ib, host);
            geometry.instances = graph.importBuffer("Casters", dev.buffers(), inst, host);
            geometry.vertexCount = 3;
            geometry.indexCount = 3;
            geometry.instanceCount = 2;
            geometry.directDraws =
                mode == 6 ? std::span<const render::SceneDrawCommand>{reference.commands}.first(1)
                          : std::span<const render::SceneDrawCommand>{reference.commands};
            geometry.capacity = mode == 4 ? 0 : 2;
            if (mode == 5) {
                geometry.instanceCount = 0;
                geometry.directDraws = {};
            }
            if (mode == 1 || mode == 4) {
                auto view = graph.importBuffer("LightView", dev.buffers(), lightFrame, host);
                auto culled =
                    cull.addToGraph(graph, {geometry.instances, view, 2, geometry.capacity});
                REQUIRE(culled.has_value());
                geometry.indirect = *culled;
            } else if (mode == 2 || mode == 3) {
                geometry.indirect = render::GpuCullOutputs{
                    graph.importBuffer("Commands", dev.buffers(), cmdBuffer, host),
                    graph.importBuffer(
                        "EmittedCounts", dev.buffers(), mode == 2 ? one : zero, host)};
            }
            auto invalid = geometry;
            invalid.instanceCount = 3;
            CHECK_FALSE(shadow.addToGraph(graph, invalid, light));
            auto badView = light;
            badView.resolution = 0;
            CHECK_FALSE(shadow.addToGraph(graph, geometry, badView));
            badView = light;
            badView.lightViewProj[0] = std::numeric_limits<float>::infinity();
            CHECK_FALSE(shadow.addToGraph(graph, geometry, badView));
            if (mode == 0) {
                const std::array badDraw{render::SceneDrawCommand{4, 1, 0, 0, 0}};
                invalid = geometry;
                invalid.directDraws = badDraw;
                CHECK_FALSE(shadow.addToGraph(graph, invalid, light));
            }
            if (geometry.indirect) {
                invalid = geometry;
                invalid.capacity = 3;
                CHECK_FALSE(shadow.addToGraph(graph, invalid, light));
            }
            const auto depth = shadow.addToGraph(graph, geometry, light);
            REQUIRE(depth);
            auto rb = graph.importBuffer(
                "DepthReadback",
                dev.buffers(),
                *readback,
                {},
                render::RgBufferSyncState{rhi::PipelineStage::Host, rhi::AccessFlags::HostRead});
            struct Copy {
                render::RgTransferTexture depth;
                render::RgTransferBuffer rb;
            };
            graph.addTransferPass<Copy>(
                "ShadowDepthReadback",
                [&](render::TransferPassBuilder& b, Copy& data) {
                    data.depth = b.readTexture(*depth);
                    data.rb = b.writeBuffer(rb).token;
                },
                [](render::TransferContext& ctx, const Copy& data) {
                    const rhi::BufferImageCopyRegion region{
                        0, 0, 0, rhi::ImageAspect::Depth, 0, 0, 1, {0, 0, 0}, {64, 64, 1}};
                    ctx.copyImageToBuffer(data.depth, data.rb, std::span{&region, 1u});
                });
            REQUIRE(graph.compile());
            auto sp = graph.executeAndSubmit(dev, **command, cache);
            REQUIRE(sp);
            REQUIRE(dev.queues().wait(*sp));
            REQUIRE(dev.buffers().invalidate(*readback));
            std::vector<std::byte> bytes(64 * 64 * 4);
            REQUIRE(dev.buffers().read(*readback, 0, bytes));
            float front = 0, background = 0;
            std::memcpy(&front, bytes.data() + (16 * 64 + 32) * 4, 4);
            std::memcpy(&background, bytes.data() + (48 * 64 + 32) * 4, 4);
            const auto expected = mode == 2 || mode == 6 ? .6F : mode >= 3 ? 1.F : .2F;
            CHECK(std::fabs(front - expected) < 1e-6F);
            CHECK(background == 1.F);
            return bytes;
        };
        auto direct = capture(0);
        CHECK(capture(1) == direct);
        (void)capture(2);
        (void)capture(3);
        (void)capture(4);
        (void)capture(5);
        (void)capture(6);
        if (heapReference.empty()) {
            heapReference = direct;
        } else {
            CHECK(direct == heapReference);
        }
        shadow.release(dev.binding());
        cache.clear(dev.binding());
        command->reset();
        for (auto b : owned) {
            REQUIRE(dev.buffers().destroy(b));
        }
        REQUIRE(dev.buffers().destroy(*readback));
        h.closeAndVerifyClean();
    }
}

TEST_CASE(
    "Alpha Mask cutout parity across GBuffer, dual-variant ShadowPass, dynamic edits, and Set/Heap",
    "[render-alpha-mask-and-cutout-shadow-parity]") {
    constexpr std::uint32_t kSize = 64u;
    constexpr std::uint64_t kPlaneBytes = std::uint64_t{kSize} * kSize * 4u;
    constexpr std::uint64_t kReadbackBytes = kPlaneBytes * 3u;
    constexpr float kCutoffHalf = 128.F / 255.F;

    auto makeBandMesh = [](float yMin,
                           float yMax,
                           float z,
                           std::vector<std::uint8_t> rgba4x1,
                           ar::assets::AlphaMode alphaMode,
                           float alphaCutoff) {
        auto mesh = std::make_shared<ar::assets::StaticMesh>();
        mesh->vertices = {
            {{-1.F, yMin, z}, {0.F, 0.5F}},
            {{1.F, yMin, z}, {1.F, 0.5F}},
            {{1.F, yMax, z}, {1.F, 0.5F}},
            {{-1.F, yMax, z}, {0.F, 0.5F}}};
        mesh->indices = {0u, 1u, 2u, 0u, 2u, 3u};
        mesh->normals = {{0.F, 0.F, 1.F}, {0.F, 0.F, 1.F}, {0.F, 0.F, 1.F}, {0.F, 0.F, 1.F}};
        mesh->width = 4u;
        mesh->height = 1u;
        mesh->rgba = std::move(rgba4x1);
        mesh->material.alphaMode = alphaMode;
        mesh->material.alphaCutoff = alphaCutoff;
        mesh->material.metallicFactor = 0.F;
        mesh->material.roughnessFactor = 1.F;
        return mesh;
    };

    // 4-column deterministic alpha strip:
    //   col 0: alpha =   0/255 (<  128/255 -> discard)
    //   col 1: alpha = 127/255 (<  128/255 -> discard, strict '<' boundary)
    //   col 2: alpha = 128/255 (== 128/255 -> keep,    exact '>=' boundary)
    //   col 3: alpha = 255/255 (>  128/255 -> keep)
    const std::vector<std::uint8_t> kMaskStripRgba{
        255u, 64u, 64u, 0u, 64u, 255u, 64u, 127u, 64u, 128u, 255u, 128u, 255u, 255u, 64u, 255u};
    // Opaque band uses texAlpha = 0 everywhere to verify Opaque skips alpha clipping in both
    // GBuffer and the pure depth-only ShadowPass pipeline inside a mixed scene.
    const std::vector<std::uint8_t> kZeroAlphaRgba{
        255u, 0u, 255u, 0u, 255u, 0u, 255u, 0u, 255u, 0u, 255u, 0u, 255u, 0u, 255u, 0u};

    // Single shared mesh reused by two instances (Band A: castShadows=true at y=+0.675,
    // Band B: castShadows=false at y=0.0) so both genuinely share one GPU MaterialGpu row.
    const auto maskBandMesh = makeBandMesh(
        -0.20F, 0.20F, 0.30F, kMaskStripRgba, ar::assets::AlphaMode::Mask, kCutoffHalf);
    const auto opaqueBandC =
        makeBandMesh(-0.90F, -0.45F, 0.25F, kZeroAlphaRgba, ar::assets::AlphaMode::Opaque, 0.5F);

    constexpr std::array<std::uint32_t, 4> kColX{8u, 24u, 40u, 56u};
    // GBuffer uses negative-height viewport: yMain = (1 - ndcY) * 32.
    // ShadowPass uses positive-height viewport: yShadow = (1 + ndcY) * 32.
    constexpr std::uint32_t kMainRowA = 10u, kShadowRowA = 53u;
    constexpr std::uint32_t kMainRowB = 32u, kShadowRowB = 32u;
    constexpr std::uint32_t kMainRowC = 53u, kShadowRowC = 10u;

    std::vector<std::vector<std::byte>> heapCaptures;
    for (auto backend :
         {rhi::BindingBackendPreference::Auto, rhi::BindingBackendPreference::DescriptorSet13}) {
        auto h = RgGpuHarness::open(
            backend == rhi::BindingBackendPreference::Auto ? "alpha-mask-heap" : "alpha-mask-set",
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
        outDesc.debugName = "AlphaMaskOut";
        auto outputImage = dev.images().create(outDesc);
        REQUIRE(outputImage);

        gpu::LightGpu light{};
        light.directionAndIntensity = {0.F, 0.F, -1.F, 4.F};
        light.colorAndShadowBias = {1.F, 1.F, 1.F, 0.F};
        light.lightViewProj = glm::mat4{1.F};
        light.envParams = {0.F, 0.F, 0.F, 1.F};
        auto lightBuf = dev.buffers().create(
            {sizeof(light), rhi::BufferUsage::StorageBuffer, rhi::MemoryDomain::CpuToGpu});
        REQUIRE(lightBuf);
        REQUIRE(dev.buffers().write(*lightBuf, 0u, std::as_bytes(std::span{&light, 1u})));

        auto rb = dev.buffers().create(
            {kReadbackBytes, rhi::BufferUsage::TransferDst, rhi::MemoryDomain::GpuToCpu});
        REQUIRE(rb);

        const glm::mat4 identity{1.F};
        auto makeDraw = [&](std::uint64_t id,
                            float translateY,
                            std::shared_ptr<const ar::assets::StaticMesh> mesh,
                            bool castShadows,
                            std::uint32_t materialId,
                            std::optional<render::MaterialOverride> ov = std::nullopt) {
            render::StaticDraw d{};
            d.objectId = id;
            glm::mat4 model{1.F};
            model[3].y = translateY;
            std::memcpy(d.modelMatrix.data(), &model, 64u);
            d.mesh = std::move(mesh);
            d.castShadows = castShadows;
            d.materialId = materialId;
            d.materialOverride = ov;
            return d;
        };

        render::MaterialOverride maskOverride{};
        maskOverride.metallicFactor = 0.F;
        maskOverride.roughnessFactor = 1.F;
        maskOverride.alphaMode = render::AlphaMode::Mask;
        maskOverride.alphaCutoff = kCutoffHalf;

        render::StaticRenderInput input{};
        input.draws.push_back(makeDraw(1u, 0.675F, maskBandMesh, true, 10u, maskOverride));
        input.draws.push_back(makeDraw(2u, 0.0F, maskBandMesh, false, 10u, maskOverride));
        input.draws.push_back(makeDraw(3u, 0.0F, opaqueBandC, true, 20u, std::nullopt));

        auto worldRes = render::RenderWorld::create(dev, input);
        REQUIRE(worldRes);
        auto world = std::move(*worldRes);

        // Mixed scene caster split: 1 opaque caster (id=3), 1 mask caster (id=1); id=2 has
        // castShadows=false.
        CHECK(world->instances(false).size() == 3u);
        CHECK(world->instances(true).size() == 1u);
        CHECK(world->maskShadowInstances().size() == 1u);

        auto renderAndReadback = [&](bool useGpuCull, bool expectMaskShadowVisible) {
            REQUIRE((*renderer)->prepareFrame());
            const auto slot = dev.frameClock().currentFrameSlot();
            auto done = dev.queues().refreshCompletedValues();
            REQUIRE(done);
            auto worldFrame = world->prepareFrame(slot, {}, *done);
            REQUIRE(worldFrame);

            std::vector<render::SceneDrawCommand> mainDraws, shadowDraws, maskShadowDraws;
            if (!useGpuCull) {
                mainDraws =
                    render::cpuCullReference(world->instances(false), identity, 8u).commands;
                shadowDraws =
                    render::cpuCullReference(world->instances(true), identity, 8u).commands;
                maskShadowDraws =
                    render::cpuCullReference(world->maskShadowInstances(), identity, 8u).commands;
            }
            auto& graph = (*renderer)->graph();
            const render::RgBufferSyncState host{
                rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite};
            auto geom = worldFrame->import(graph, dev, mainDraws, shadowDraws, 8u, maskShadowDraws);

            render::RenderPipelineInputs pipeInputs{};
            pipeInputs.geometry = geom.main;
            pipeInputs.shadowCasters = geom.casters;
            if (geom.maskCasters.instanceCount != 0u) {
                pipeInputs.shadowMaskCasters = geom.maskCasters;
            }
            pipeInputs.light = graph.importBuffer("Light", dev.buffers(), *lightBuf, host);
            pipeInputs.shadowView.resolution = kSize;
            std::memcpy(pipeInputs.shadowView.lightViewProj.data(), &identity, 64u);

            render::ViewDesc view{};
            view.renderExtent = {kSize, kSize};
            view.output.extent = {kSize, kSize};
            view.output.format = rhi::Format::Rgba8Unorm;
            view.output.isSrgbFormat = false;
            view.output.image = *outputImage;
            view.output.finalLayout = rhi::ImageLayout::TransferSrc;
            view.config.enableGpuCull = useGpuCull;
            view.config.enableShadows = true;
            view.config.enableIbl = false;
            view.config.enableSkybox = false;
            view.config.enableOverlay = false;
            view.config.postProcess.bloom.enabled = false;
            view.config.postProcess.fxaa.enabled = false;

            auto out = (*renderer)->renderView(view, pipeInputs);
            INFO((out ? "rendered" : out.error().message));
            REQUIRE(out);
            CHECK(out->shadowMaskVisible.has_value() == expectMaskShadowVisible);

            auto readbackBuf = graph.importBuffer(
                "AlphaMaskReadback",
                dev.buffers(),
                *rb,
                {},
                render::RgBufferSyncState{rhi::PipelineStage::Host, rhi::AccessFlags::HostRead});
            struct Copy {
                render::RgTransferTexture mainDepth, shadowDepth, baseColor;
                render::RgTransferBuffer dst;
            };
            graph.addTransferPass<Copy>(
                "AlphaMaskReadbackPass",
                [&](render::TransferPassBuilder& b, Copy& d) {
                    d.mainDepth = b.readTexture(out->gbuffer.depth);
                    d.shadowDepth = b.readTexture(out->shadow);
                    d.baseColor = b.readTexture(out->gbuffer.baseColor);
                    d.dst = b.writeBuffer(readbackBuf).token;
                },
                [=](render::TransferContext& ctx, const Copy& d) {
                    const rhi::BufferImageCopyRegion rMain{
                        0u,
                        0u,
                        0u,
                        rhi::ImageAspect::Depth,
                        0u,
                        0u,
                        1u,
                        {0, 0, 0},
                        {kSize, kSize, 1u}};
                    const rhi::BufferImageCopyRegion rShadow{
                        kPlaneBytes,
                        0u,
                        0u,
                        rhi::ImageAspect::Depth,
                        0u,
                        0u,
                        1u,
                        {0, 0, 0},
                        {kSize, kSize, 1u}};
                    const rhi::BufferImageCopyRegion rBase{
                        kPlaneBytes * 2u,
                        0u,
                        0u,
                        rhi::ImageAspect::Color,
                        0u,
                        0u,
                        1u,
                        {0, 0, 0},
                        {kSize, kSize, 1u}};
                    ctx.copyImageToBuffer(d.mainDepth, d.dst, std::span{&rMain, 1u});
                    ctx.copyImageToBuffer(d.shadowDepth, d.dst, std::span{&rShadow, 1u});
                    ctx.copyImageToBuffer(d.baseColor, d.dst, std::span{&rBase, 1u});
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
            std::vector<std::byte> bytes(kReadbackBytes);
            REQUIRE(dev.buffers().read(*rb, 0u, bytes));
            return bytes;
        };

        auto sampleFloat = [](const std::vector<std::byte>& bytes,
                              std::uint64_t planeOffset,
                              std::uint32_t x,
                              std::uint32_t y) {
            float v = 0.F;
            std::memcpy(&v, bytes.data() + planeOffset + (std::uint64_t{y} * kSize + x) * 4u, 4u);
            return v;
        };

        std::vector<std::vector<std::byte>> backendCaptures;

        // Pass 1 (GPU cull, mixed Opaque + Mask, cutoff == 128/255):
        const auto pass1Gpu = renderAndReadback(true, true);
        backendCaptures.push_back(pass1Gpu);
        for (std::size_t c = 0u; c < 4u; ++c) {
            const bool expectKeep = (c >= 2u);
            const float mainA = sampleFloat(pass1Gpu, 0u, kColX[c], kMainRowA);
            const float shadowA = sampleFloat(pass1Gpu, kPlaneBytes, kColX[c], kShadowRowA);
            const float mainB = sampleFloat(pass1Gpu, 0u, kColX[c], kMainRowB);
            const float shadowB = sampleFloat(pass1Gpu, kPlaneBytes, kColX[c], kShadowRowB);
            const float mainC = sampleFloat(pass1Gpu, 0u, kColX[c], kMainRowC);
            const float shadowC = sampleFloat(pass1Gpu, kPlaneBytes, kColX[c], kShadowRowC);
            INFO("Pass1 col=" << c << " mainA=" << mainA << " shadowA=" << shadowA);
            // Main-view depth & shadow cutout parity for Mask caster A.
            CHECK((mainA > 0.01F) == expectKeep);
            CHECK((shadowA < 0.99F) == expectKeep);
            if (expectKeep) {
                CHECK(std::fabs(mainA - 0.30F) < 1e-3F);
                CHECK(std::fabs(shadowA - 0.30F) < 1e-3F);
            } else {
                CHECK(mainA == 0.F);
                CHECK(shadowA == 1.F);
            }
            // Non-casting Mask instance B: main-view cutout matches A, shadow depth stays clear
            // (1.0).
            CHECK((mainB > 0.01F) == expectKeep);
            CHECK(shadowB == 1.F);
            // Opaque caster C (texAlpha == 0): 100% solid in both GBuffer and pure depth
            // ShadowPass.
            CHECK(std::fabs(mainC - 0.25F) < 1e-3F);
            CHECK(std::fabs(shadowC - 0.25F) < 1e-3F);
        }

        // Pass 2 (CPU cull parity on exact same mixed scene):
        const auto pass2Cpu = renderAndReadback(false, true);
        CHECK(pass2Cpu == pass1Gpu);

        // Pass 3 (Dynamic cutoff edit: raise cutoff to 200/255 -> col 2 flips kept->discarded):
        maskOverride.alphaCutoff = 200.F / 255.F;
        render::StaticSceneDelta cutoffDelta{};
        cutoffDelta.upserts.push_back(makeDraw(1u, 0.675F, maskBandMesh, true, 10u, maskOverride));
        cutoffDelta.upserts.push_back(makeDraw(2u, 0.0F, maskBandMesh, false, 10u, maskOverride));
        REQUIRE(world->applyDelta(cutoffDelta));
        const auto pass3Cutoff = renderAndReadback(true, true);
        backendCaptures.push_back(pass3Cutoff);
        for (std::size_t c = 0u; c < 4u; ++c) {
            const bool expectKeep = (c == 3u);
            CHECK((sampleFloat(pass3Cutoff, 0u, kColX[c], kMainRowA) > 0.01F) == expectKeep);
            CHECK(
                (sampleFloat(pass3Cutoff, kPlaneBytes, kColX[c], kShadowRowA) < 0.99F) ==
                expectKeep);
            CHECK((sampleFloat(pass3Cutoff, 0u, kColX[c], kMainRowB) > 0.01F) == expectKeep);
            CHECK(sampleFloat(pass3Cutoff, kPlaneBytes, kColX[c], kShadowRowB) == 1.F);
        }

        // Pass 4 (Dynamic Mask -> Opaque toggle via shared material: all 4 columns solid, pure
        // depth-only ShadowPass):
        maskOverride.alphaMode = render::AlphaMode::Opaque;
        render::StaticSceneDelta toOpaqueDelta{};
        toOpaqueDelta.upserts.push_back(
            makeDraw(1u, 0.675F, maskBandMesh, true, 10u, maskOverride));
        toOpaqueDelta.upserts.push_back(makeDraw(2u, 0.0F, maskBandMesh, false, 10u, maskOverride));
        REQUIRE(world->applyDelta(toOpaqueDelta));
        CHECK(world->instances(true).size() == 2u);
        CHECK(world->maskShadowInstances().empty());
        const auto pass4Opaque = renderAndReadback(true, false);
        backendCaptures.push_back(pass4Opaque);
        for (std::size_t c = 0u; c < 4u; ++c) {
            CHECK(std::fabs(sampleFloat(pass4Opaque, 0u, kColX[c], kMainRowA) - 0.30F) < 1e-3F);
            CHECK(
                std::fabs(sampleFloat(pass4Opaque, kPlaneBytes, kColX[c], kShadowRowA) - 0.30F) <
                1e-3F);
        }

        // Pass 5 (Dynamic Opaque -> Mask + baseColorFactor.a * texAlpha + castShadows flip):
        // Factor alpha = 0.5, cutoff = 0.5 -> only col 3 (0.5 * 1.0 == 0.5 >= 0.5) survives!
        // Also enable castShadows on B and disable on A to verify dynamic shadow toggle.
        maskOverride.alphaMode = render::AlphaMode::Mask;
        maskOverride.baseColorFactor = {1.F, 1.F, 1.F, 0.5F};
        maskOverride.alphaCutoff = 0.5F;
        render::StaticSceneDelta backToMaskDelta{};
        backToMaskDelta.upserts.push_back(
            makeDraw(1u, 0.675F, maskBandMesh, false, 10u, maskOverride));
        backToMaskDelta.upserts.push_back(
            makeDraw(2u, 0.0F, maskBandMesh, true, 10u, maskOverride));
        REQUIRE(world->applyDelta(backToMaskDelta));
        CHECK(world->instances(true).size() == 1u);
        CHECK(world->maskShadowInstances().size() == 1u);
        const auto pass5Factor = renderAndReadback(true, true);
        backendCaptures.push_back(pass5Factor);
        for (std::size_t c = 0u; c < 4u; ++c) {
            const bool expectKeep = (c == 3u);
            CHECK((sampleFloat(pass5Factor, 0u, kColX[c], kMainRowA) > 0.01F) == expectKeep);
            CHECK(sampleFloat(pass5Factor, kPlaneBytes, kColX[c], kShadowRowA) == 1.F);
            CHECK((sampleFloat(pass5Factor, 0u, kColX[c], kMainRowB) > 0.01F) == expectKeep);
            CHECK(
                (sampleFloat(pass5Factor, kPlaneBytes, kColX[c], kShadowRowB) < 0.99F) ==
                expectKeep);
        }

        // Pass 6 (Untouched shared-material caster reclassification: edit ONLY id=1 to Opaque while
        // id=2 stays untouched with castShadows=true -> id=2 must automatically move from
        // maskCasters back into opaque casters!).
        maskOverride.alphaMode = render::AlphaMode::Opaque;
        render::StaticSceneDelta partialSharedDelta{};
        partialSharedDelta.upserts.push_back(
            makeDraw(1u, 0.675F, maskBandMesh, false, 10u, maskOverride));
        REQUIRE(world->applyDelta(partialSharedDelta));
        CHECK(world->instances(true).size() == 2u);
        CHECK(world->maskShadowInstances().empty());
        const auto pass6Reclassified = renderAndReadback(true, false);
        backendCaptures.push_back(pass6Reclassified);
        for (std::size_t c = 0u; c < 4u; ++c) {
            CHECK(
                std::fabs(sampleFloat(pass6Reclassified, 0u, kColX[c], kMainRowB) - 0.30F) < 1e-3F);
            CHECK(
                std::fabs(
                    sampleFloat(pass6Reclassified, kPlaneBytes, kColX[c], kShadowRowB) - 0.30F) <
                1e-3F);
        }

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
