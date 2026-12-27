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

#include "InstanceGpu.h"
#include "LightGpu.h"
#include "MaterialGpu.h"
#include "render/presentation/PresentationSpec.h"
#include "passes/geometry/GBufferPass.h"
#include "passes/geometry/GeometryDrawPlan.h"
#include "passes/lighting/DeferredLightingPass.h"
#include "passes/lighting/GtaoPass.h"
#include "passes/lighting/ShadowPass.h"
#include "passes/postprocess/FxaaPass.h"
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
    "GtaoPass produces corner occlusion, flat/background unity, direct/emissive isolation, "
    "zero-pass disable, odd-extent support, and Set/Heap parity",
    "[render-gtao-parity]") {
    using Sampling = render::GtaoSampling;
    std::array<std::vector<std::uint8_t>, 2> heapBudgets;
    std::array<std::vector<std::uint8_t>, 3> heapMipAo;
    std::array<std::vector<std::uint8_t>, 3> heapSmoothAo;
    std::array<std::vector<std::uint8_t>, 3> heapComputeMipAo;
    std::array<std::vector<std::uint8_t>, 3> heapComputeSmoothAo;
    std::vector<std::uint8_t> heapAo64;
    std::vector<std::uint8_t> heapAoOdd;

    for (auto backend :
         {rhi::BindingBackendPreference::Auto, rhi::BindingBackendPreference::DescriptorSet13}) {
        auto harness = RgGpuHarness::open(
            backend == rhi::BindingBackendPreference::Auto ? "gtao-heap" : "gtao-set", backend);
        auto& device = *harness.device;
        render::PassPrepareContext baseCtx(device);
        REQUIRE(baseCtx.shaders().loadManifest(fs::path(AR_TEST_SHADER_DIR)).has_value());

        render::SharedSamplers shared;
        REQUIRE(shared.prepare(baseCtx).has_value());
        render::PassPrepareContext sharedCtx = baseCtx.withSharedSamplers(shared.slots());

        render::GtaoPass gtaoPass;
        REQUIRE(gtaoPass.prepare(sharedCtx).has_value());
        render::DeferredLightingPass lightingPass;
        REQUIRE(lightingPass.prepare(sharedCtx).has_value());

        core::FrameLinearArena arena(256u * 1024u, core::MemoryTag::RenderWorld);
        render::RenderGraph graph;
        render::TransientBindingCache cache;
        auto command = device.createCommandContext();
        REQUIRE(command);

        struct Experiment {
            bool depthMips = false;
            render::GtaoDepthBackend depthBackend = render::GtaoDepthBackend::Raster;
            bool smoothLod = false;
            bool grayscale = false;
            bool raw = false;
        };
        auto runGtao = [&](std::uint32_t width,
                           std::uint32_t height,
                           bool enableGtao,
                           bool withDirectAndEmissive,
                           bool withIbl,
                           std::vector<std::uint8_t>& outAo,
                           std::vector<std::array<float, 4>>& outHdr,
                           Sampling sampling = Sampling::Baseline32,
                           Experiment experiment = {}) {
            const std::size_t pixelCount = std::size_t{width} * std::size_t{height};
            const float nearPlane = 0.1F;
            const float farPlane = 100.0F;
            const float aspect = static_cast<float>(width) / static_cast<float>(height);
            const glm::mat4 view{1.0F};
            const glm::mat4 proj =
                ar::core::perspectiveReverseZ(1.04719755F, aspect, nearPlane, farPlane);
            const glm::mat4 viewProj = proj * view;
            const glm::mat4 invViewProj = glm::inverse(viewProj);

            gpu::FrameGpu frameGpu{};
            frameGpu.view = view;
            frameGpu.proj = proj;
            frameGpu.viewProj = viewProj;
            frameGpu.invViewProj = invViewProj;
            frameGpu.viewportAndInvExtent = {
                static_cast<float>(width),
                static_cast<float>(height),
                1.0F / static_cast<float>(width),
                1.0F / static_cast<float>(height)};
            frameGpu.nearFarAndFlags = {nearPlane, farPlane, 1.0F, 0.0F};

            gpu::LightGpu lightGpu{};
            lightGpu.directionAndIntensity = {
                0.0F, 0.0F, 1.0F, withDirectAndEmissive ? 2.0F : 0.0F};
            lightGpu.colorAndShadowBias = {1.0F, 1.0F, 1.0F, 0.0F};
            lightGpu.envParams = {withIbl ? 1.0F : 0.0F, 0.0F, 0.0F, 1.0F};

            auto depthOf = [&](float zView) -> float {
                const glm::vec4 c = proj * glm::vec4(0.0F, 0.0F, zView, 1.0F);
                return c.z / c.w;
            };

            std::vector<float> depthData(pixelCount, 0.0F);
            std::vector<std::uint16_t> normalHalf(pixelCount * 4u, 0u);
            std::vector<std::uint8_t> baseData(pixelCount * 4u, 204u);
            std::vector<std::uint8_t> matData(pixelCount * 2u, 0u);
            std::vector<std::uint16_t> emissiveHalf(pixelCount * 4u, 0u);

            auto packF16 = [](float v) -> std::uint16_t {
                std::uint32_t bits = 0u;
                std::memcpy(&bits, &v, sizeof(bits));
                const std::uint32_t sign = (bits >> 16u) & 0x8000u;
                const std::int32_t exp =
                    static_cast<std::int32_t>((bits >> 23u) & 0xFFu) - 127 + 15;
                const std::uint32_t mant = bits & 0x7FFFFFu;
                if (exp <= 0) {
                    return static_cast<std::uint16_t>(sign);
                }
                if (exp >= 31) {
                    return static_cast<std::uint16_t>(sign | 0x7C00u);
                }
                return static_cast<std::uint16_t>(
                    sign | (static_cast<std::uint32_t>(exp) << 10u) | (mant >> 13u));
            };

            const std::uint32_t midX = width / 2u;
            // Both planes meet at the pixel boundary midX. Intersect each view ray
            // with z = -3 + slope * (x - creaseX), so changing aspect or resolution
            // preserves the wall angle and the normal used by the bilateral filter.
            constexpr float slope = 4.0F;
            const auto rayX = [&](float pixelX) {
                return (2.0F * pixelX / static_cast<float>(width) - 1.0F) / proj[0][0];
            };
            const float creaseX = 3.0F * rayX(static_cast<float>(midX));
            for (std::uint32_t y = 0u; y < height; ++y) {
                for (std::uint32_t x = 0u; x < width; ++x) {
                    const std::size_t idx = std::size_t{y} * width + x;
                    matData[idx * 2u + 0u] = 0u;                 // metallic = 0
                    matData[idx * 2u + 1u] = 200u;               // roughness ~ 0.78
                    emissiveHalf[idx * 4u + 3u] = packF16(1.0F); // material AO = 1
                    if (y < 4u) {
                        // Cleared sky background (Reverse-Z depth = 0).
                        depthData[idx] = 0.0F;
                        continue;
                    }
                    if (x < midX) {
                        depthData[idx] = depthOf(-3.0F);
                        normalHalf[idx * 4u + 0u] = packF16(0.0F);
                        normalHalf[idx * 4u + 1u] = packF16(0.0F);
                        normalHalf[idx * 4u + 2u] = packF16(1.0F);
                        normalHalf[idx * 4u + 3u] = packF16(1.0F);
                    } else {
                        const float rx = rayX(static_cast<float>(x) + 0.5F);
                        const float zView = -(3.0F + slope * creaseX) / (1.0F + slope * rx);
                        depthData[idx] = depthOf(zView);
                        const glm::vec3 n = glm::normalize(glm::vec3(-slope, 0.0F, 1.0F));
                        normalHalf[idx * 4u + 0u] = packF16(n.x);
                        normalHalf[idx * 4u + 1u] = packF16(n.y);
                        normalHalf[idx * 4u + 2u] = packF16(n.z);
                        normalHalf[idx * 4u + 3u] = packF16(1.0F);
                    }
                    if (withDirectAndEmissive && y >= height - 6u && x < 10u) {
                        emissiveHalf[idx * 4u + 0u] = packF16(3.0F);
                        emissiveHalf[idx * 4u + 1u] = packF16(1.5F);
                        emissiveHalf[idx * 4u + 2u] = packF16(0.5F);
                    }
                }
            }

            auto makeBuf = [&](std::size_t bytes, rhi::BufferUsage usage, rhi::MemoryDomain dom) {
                auto b = device.buffers().create({bytes, usage, dom});
                REQUIRE(b.has_value());
                return *b;
            };
            const auto frameBuf = makeBuf(
                sizeof(gpu::FrameGpu),
                rhi::BufferUsage::StorageBuffer | rhi::BufferUsage::UniformBuffer |
                    rhi::BufferUsage::TransferDst,
                rhi::MemoryDomain::CpuToGpu);
            const auto lightBuf = makeBuf(
                sizeof(gpu::LightGpu),
                rhi::BufferUsage::StorageBuffer | rhi::BufferUsage::UniformBuffer |
                    rhi::BufferUsage::TransferDst,
                rhi::MemoryDomain::CpuToGpu);
            const auto depthUp = makeBuf(
                depthData.size() * sizeof(float),
                rhi::BufferUsage::TransferSrc,
                rhi::MemoryDomain::CpuToGpu);
            const auto normUp = makeBuf(
                normalHalf.size() * sizeof(std::uint16_t),
                rhi::BufferUsage::TransferSrc,
                rhi::MemoryDomain::CpuToGpu);
            const auto baseUp = makeBuf(
                baseData.size(), rhi::BufferUsage::TransferSrc, rhi::MemoryDomain::CpuToGpu);
            const auto matUp =
                makeBuf(matData.size(), rhi::BufferUsage::TransferSrc, rhi::MemoryDomain::CpuToGpu);
            const auto emisUp = makeBuf(
                emissiveHalf.size() * sizeof(std::uint16_t),
                rhi::BufferUsage::TransferSrc,
                rhi::MemoryDomain::CpuToGpu);
            const auto aoRb =
                makeBuf(pixelCount, rhi::BufferUsage::TransferDst, rhi::MemoryDomain::GpuToCpu);
            const auto hdrRb = makeBuf(
                pixelCount * 4u * sizeof(std::uint16_t),
                rhi::BufferUsage::TransferDst,
                rhi::MemoryDomain::GpuToCpu);

            REQUIRE(device.buffers()
                        .write(frameBuf, 0u, std::as_bytes(std::span{&frameGpu, 1u}))
                        .has_value());
            REQUIRE(device.buffers()
                        .write(lightBuf, 0u, std::as_bytes(std::span{&lightGpu, 1u}))
                        .has_value());
            REQUIRE(device.buffers()
                        .write(depthUp, 0u, std::as_bytes(std::span{depthData}))
                        .has_value());
            REQUIRE(device.buffers()
                        .write(normUp, 0u, std::as_bytes(std::span{normalHalf}))
                        .has_value());
            REQUIRE(
                device.buffers().write(baseUp, 0u, std::as_bytes(std::span{baseData})).has_value());
            REQUIRE(
                device.buffers().write(matUp, 0u, std::as_bytes(std::span{matData})).has_value());
            REQUIRE(device.buffers()
                        .write(emisUp, 0u, std::as_bytes(std::span{emissiveHalf}))
                        .has_value());

            REQUIRE(device.beginFrame());
            arena.reset();
            graph.reset(arena);

            render::FrameBlackboard bb{};
            bb.samplers = shared.slots();
            bb.cameraFrameBuffer = graph.importBuffer(
                "FrameUbo",
                device.buffers(),
                frameBuf,
                {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});
            bb.directionalLightBuffer = graph.importBuffer(
                "LightUbo",
                device.buffers(),
                lightBuf,
                {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});

            render::RgTextureDesc depthDesc{};
            depthDesc.width = width;
            depthDesc.height = height;
            depthDesc.format = rhi::Format::D32Sfloat;
            render::RgTextureDesc normDesc{};
            normDesc.width = width;
            normDesc.height = height;
            normDesc.format = rhi::Format::Rgba16Float;
            render::RgTextureDesc baseDesc{};
            baseDesc.width = width;
            baseDesc.height = height;
            baseDesc.format = rhi::Format::Rgba8Unorm;
            render::RgTextureDesc matDesc{};
            matDesc.width = width;
            matDesc.height = height;
            matDesc.format = rhi::Format::Rg8Unorm;

            bb.gbuffer.depth = graph.createTexture("GbDepth", depthDesc);
            bb.gbuffer.normal = graph.createTexture("GbNorm", normDesc);
            bb.gbuffer.baseColor = graph.createTexture("GbBase", baseDesc);
            bb.gbuffer.material = graph.createTexture("GbMat", matDesc);
            bb.gbuffer.emissiveAo = graph.createTexture("GbEmisAo", normDesc);

            auto impDepthUp = graph.importBuffer(
                "DepthUp",
                device.buffers(),
                depthUp,
                {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});
            auto impNormUp = graph.importBuffer(
                "NormUp",
                device.buffers(),
                normUp,
                {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});
            auto impBaseUp = graph.importBuffer(
                "BaseUp",
                device.buffers(),
                baseUp,
                {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});
            auto impMatUp = graph.importBuffer(
                "MatUp",
                device.buffers(),
                matUp,
                {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});
            auto impEmisUp = graph.importBuffer(
                "EmisUp",
                device.buffers(),
                emisUp,
                {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});

            struct UploadGb {
                render::RgTransferBuffer bDepth, bNorm, bBase, bMat, bEmis;
                render::RgTransferTexture tDepth, tNorm, tBase, tMat, tEmis;
            };
            graph.addTransferPass<UploadGb>(
                "UploadSyntheticGBuffer",
                [&](render::TransferPassBuilder& b, UploadGb& d) {
                    d.bDepth = b.readBuffer(impDepthUp);
                    d.bNorm = b.readBuffer(impNormUp);
                    d.bBase = b.readBuffer(impBaseUp);
                    d.bMat = b.readBuffer(impMatUp);
                    d.bEmis = b.readBuffer(impEmisUp);
                    auto wD = b.writeTexture(
                        bb.gbuffer.depth,
                        render::RgSubresourceRange{rhi::ImageAspect::Depth, 0u, 1u, 0u, 1u});
                    bb.gbuffer.depth = wD.texture;
                    d.tDepth = wD.token;
                    auto wN = b.writeTexture(bb.gbuffer.normal);
                    bb.gbuffer.normal = wN.texture;
                    d.tNorm = wN.token;
                    auto wB = b.writeTexture(bb.gbuffer.baseColor);
                    bb.gbuffer.baseColor = wB.texture;
                    d.tBase = wB.token;
                    auto wM = b.writeTexture(bb.gbuffer.material);
                    bb.gbuffer.material = wM.texture;
                    d.tMat = wM.token;
                    auto wE = b.writeTexture(bb.gbuffer.emissiveAo);
                    bb.gbuffer.emissiveAo = wE.texture;
                    d.tEmis = wE.token;
                },
                [width, height](render::TransferContext& ctx, const UploadGb& d) {
                    const rhi::BufferImageCopyRegion depthReg{
                        0u,
                        0u,
                        0u,
                        rhi::ImageAspect::Depth,
                        0u,
                        0u,
                        1u,
                        {0, 0, 0},
                        {width, height, 1u}};
                    const rhi::BufferImageCopyRegion colorReg{
                        0u,
                        0u,
                        0u,
                        rhi::ImageAspect::Color,
                        0u,
                        0u,
                        1u,
                        {0, 0, 0},
                        {width, height, 1u}};
                    ctx.copyBufferToImage(d.bDepth, d.tDepth, std::span{&depthReg, 1u});
                    ctx.copyBufferToImage(d.bNorm, d.tNorm, std::span{&colorReg, 1u});
                    ctx.copyBufferToImage(d.bBase, d.tBase, std::span{&colorReg, 1u});
                    ctx.copyBufferToImage(d.bMat, d.tMat, std::span{&colorReg, 1u});
                    ctx.copyBufferToImage(d.bEmis, d.tEmis, std::span{&colorReg, 1u});
                });

            render::PostProcessSettings pp{};
            pp.gtao.enabled = enableGtao;
            pp.gtao.sampling = sampling;
            pp.gtao.depthMips = experiment.depthMips;
            pp.gtao.depthBackend = experiment.depthBackend;
            pp.gtao.smoothDepthLod = experiment.smoothLod;
            pp.gtao.debugVisualize = experiment.grayscale;
            pp.gtao.debugRaw = experiment.raw;
            pp.gtao.radiusMeters = 1.2F;
            pp.gtao.strength = 1.25F;
            pp.gtao.falloff = 0.5F;
            if (enableGtao) {
                // Both inputs are live graph handles but have the wrong layout.
                auto invalid = bb;
                invalid.cameraFrameBuffer = bb.directionalLightBuffer;
                auto shortFrame = gtaoPass.addToGraph(
                    graph,
                    render::GtaoInput{
                        .surface = render::SurfaceInput::fromHandles(
                            invalid.gbuffer.depth,
                            invalid.gbuffer.normal,
                            invalid.cameraFrameBuffer),
                        .settings = pp.gtao,
                        .bindingEpoch = invalid.samplers.bindingEpoch});
                REQUIRE_FALSE(shortFrame.has_value());
                CHECK(shortFrame.error().category == core::ErrorCategory::InvalidArguments);
                auto wrongFormat = bb;
                wrongFormat.gbuffer.normal = bb.gbuffer.baseColor;
                auto badNormal = gtaoPass.addToGraph(
                    graph,
                    render::GtaoInput{
                        .surface = render::SurfaceInput::fromHandles(
                            wrongFormat.gbuffer.depth,
                            wrongFormat.gbuffer.normal,
                            wrongFormat.cameraFrameBuffer),
                        .settings = pp.gtao,
                        .bindingEpoch = wrongFormat.samplers.bindingEpoch});
                REQUIRE_FALSE(badNormal.has_value());
                CHECK(badNormal.error().category == core::ErrorCategory::InvalidArguments);
                auto wrongExtentNormal =
                    graph.createTexture("WrongExtentNormal", makeColor2D(width / 2u, height / 2u));
                auto badExtent = gtaoPass.addToGraph(
                    graph,
                    render::GtaoInput{
                        .surface = render::SurfaceInput::fromHandles(
                            bb.gbuffer.depth, wrongExtentNormal, bb.cameraFrameBuffer),
                        .settings = pp.gtao,
                        .bindingEpoch = bb.samplers.bindingEpoch});
                REQUIRE_FALSE(badExtent.has_value());
                CHECK(badExtent.error().category == core::ErrorCategory::InvalidArguments);
                CHECK_FALSE(graph.hasSetupError());
            }
            auto aoTex = gtaoPass.addToGraph(
                graph,
                render::GtaoInput{
                    .surface = render::SurfaceInput::fromHandles(
                        bb.gbuffer.depth, bb.gbuffer.normal, bb.cameraFrameBuffer),
                    .settings = pp.gtao,
                    .bindingEpoch = bb.samplers.bindingEpoch});
            REQUIRE(aoTex.has_value());
            CHECK_FALSE(bb.post.screenSpaceAo.valid());
            bb.post.screenSpaceAo = *aoTex;
            if (!enableGtao) {
                CHECK_FALSE(aoTex->valid());
                CHECK_FALSE(bb.post.screenSpaceAo.valid());
            } else {
                CHECK(aoTex->valid());
                CHECK(bb.post.screenSpaceAo.valid());
            }

            std::optional<render::LightingEnvironmentInputs> envInputs;
            if (withIbl) {
                auto makeEnvTex = [&](const char* name, std::array<float, 4> col, bool cube) {
                    render::RgTextureDesc d{};
                    d.type = cube ? rhi::ImageType::ImageCube : rhi::ImageType::Image2D;
                    d.format = rhi::Format::Rgba16Float;
                    d.width = 4u;
                    d.height = 4u;
                    d.arrayLayers = cube ? 6u : 1u;
                    auto tex = graph.createTexture(name, d);
                    for (std::uint32_t layer = 0u; layer < d.arrayLayers; ++layer) {
                        struct ClearEnv {
                            render::RgTransferTexture image;
                        };
                        graph.addTransferPass<ClearEnv>(
                            name,
                            [&](render::TransferPassBuilder& b, ClearEnv& cd) {
                                auto w = b.writeTexture(
                                    tex, render::RgSubresourceRange::mip(0u, layer, 1u));
                                tex = w.texture;
                                cd.image = w.token;
                            },
                            [col, layer](render::TransferContext& ctx, const ClearEnv& cd) {
                                ctx.clearColorImage(
                                    cd.image,
                                    rhi::ClearColorValue{col},
                                    rhi::SubresourceRange{
                                        rhi::ImageAspect::Color, 0u, 1u, layer, 1u});
                            });
                    }
                    return tex;
                };
                envInputs = render::LightingEnvironmentInputs{
                    makeEnvTex("GtaoTestIrradiance", {1.0F, 1.0F, 1.0F, 1.0F}, true),
                    makeEnvTex("GtaoTestSpecular", {0.25F, 0.25F, 0.25F, 1.0F}, true),
                    makeEnvTex("GtaoTestBrdf", {0.5F, 0.1F, 0.0F, 1.0F}, false),
                    0.0F};
            }

            auto hdrTex = lightingPass.addToGraph(graph, bb, {width, height}, envInputs);
            REQUIRE(hdrTex.has_value());

            auto impAoRb = graph.importBuffer(
                "AoRb",
                device.buffers(),
                aoRb,
                {},
                render::RgBufferSyncState{rhi::PipelineStage::Host, rhi::AccessFlags::HostRead});
            auto impHdrRb = graph.importBuffer(
                "HdrRb",
                device.buffers(),
                hdrRb,
                {},
                render::RgBufferSyncState{rhi::PipelineStage::Host, rhi::AccessFlags::HostRead});
            struct ReadbackOut {
                render::RgTransferTexture ao, hdr;
                render::RgTransferBuffer bAo, bHdr;
                bool hasAo = false;
            };
            graph.addTransferPass<ReadbackOut>(
                "ReadbackGtaoAndHdr",
                [&](render::TransferPassBuilder& b, ReadbackOut& d) {
                    d.hasAo = bb.post.screenSpaceAo.valid();
                    if (d.hasAo) {
                        d.ao = b.readTexture(bb.post.screenSpaceAo);
                        d.bAo = b.writeBuffer(impAoRb).token;
                    }
                    d.hdr = b.readTexture(*hdrTex);
                    d.bHdr = b.writeBuffer(impHdrRb).token;
                },
                [width, height](render::TransferContext& ctx, const ReadbackOut& d) {
                    const rhi::BufferImageCopyRegion reg{
                        0u,
                        0u,
                        0u,
                        rhi::ImageAspect::Color,
                        0u,
                        0u,
                        1u,
                        {0, 0, 0},
                        {width, height, 1u}};
                    if (d.hasAo) {
                        ctx.copyImageToBuffer(d.ao, d.bAo, std::span{&reg, 1u});
                    }
                    ctx.copyImageToBuffer(d.hdr, d.bHdr, std::span{&reg, 1u});
                });

            auto stats = graph.compile();
            REQUIRE(stats.has_value());
            if (!withIbl) {
                if (!enableGtao) {
                    // Upload + DeferredLighting + Readback = 3 alive passes (zero GTAO passes).
                    CHECK(stats->alivePasses == 3u);
                } else {
                    // Upload + [depth passes] + GtaoMain + GtaoBlur + DeferredLighting + Readback.
                    const std::uint32_t depthPasses =
                        !experiment.depthMips
                            ? 0u
                            : (experiment.depthBackend == render::GtaoDepthBackend::Compute ? 1u
                                                                                            : 5u);
                    const std::uint32_t filteredPasses = 5u + depthPasses;
                    CHECK(
                        stats->alivePasses ==
                        filteredPasses - (experiment.grayscale && experiment.raw ? 1u : 0u));
                }
            }

            if (!withIbl && enableGtao && experiment.depthMips &&
                experiment.depthBackend == render::GtaoDepthBackend::Compute &&
                !experiment.grayscale) {
                // Upload -> depth pyramid -> evaluate -> bilateral filter -> lighting -> readback.
                const auto order = graph.alivePassOrder();
                REQUIRE(order.size() == 6u);
                std::uint32_t sampledMips = 0;
                for (const auto& b : graph.passImageBarriers(order[2])) {
                    if (!core::hasAny(b.srcAccess, rhi::AccessFlags::ShaderStorageWrite)) {
                        continue;
                    }
                    CHECK(core::hasAny(b.srcStage, rhi::PipelineStage::ComputeShader));
                    CHECK(core::hasAny(b.dstStage, rhi::PipelineStage::FragmentShader));
                    CHECK(core::hasAny(b.dstAccess, rhi::AccessFlags::ShaderSampledRead));
                    CHECK(b.newLayout == rhi::ImageLayout::ShaderReadOnly);
                    CHECK_FALSE(b.discardContents);
                    REQUIRE(b.range.baseMipLevel + b.range.levelCount <= 5u);
                    sampledMips |= ((1u << b.range.levelCount) - 1u) << b.range.baseMipLevel;
                }
                CHECK(sampledMips == 0x1fu);
                bool lightingReadsAo = false;
                for (const auto& b : graph.passImageBarriers(order[4])) {
                    if (b.textureId == aoTex->id) {
                        CHECK(core::hasAny(b.srcAccess, rhi::AccessFlags::ColorAttachmentWrite));
                        CHECK(core::hasAny(b.dstAccess, rhi::AccessFlags::ShaderSampledRead));
                        CHECK(core::hasAny(b.dstStage, rhi::PipelineStage::FragmentShader));
                        CHECK_FALSE(b.discardContents);
                        lightingReadsAo = true;
                    }
                }
                CHECK(lightingReadsAo);
            }

            auto sp = graph.executeAndSubmit(device, **command, cache);
            REQUIRE(sp.has_value());
            if (!withIbl) {
                const std::uint32_t expectedDispatches =
                    (enableGtao && experiment.depthMips &&
                     experiment.depthBackend == render::GtaoDepthBackend::Compute)
                        ? 1u
                        : 0u;
                CHECK((*command)->recordedDispatchCount() == expectedDispatches);
            }
            device.endFrame(*sp);
            REQUIRE(device.queues().wait(*sp).has_value());

            outAo.assign(pixelCount, 255u);
            if (enableGtao) {
                REQUIRE(device.buffers().invalidate(aoRb).has_value());
                REQUIRE(device.buffers()
                            .read(aoRb, 0u, std::as_writable_bytes(std::span{outAo}))
                            .has_value());
            }
            REQUIRE(device.buffers().invalidate(hdrRb).has_value());
            std::vector<std::uint16_t> hdrHalf(pixelCount * 4u);
            REQUIRE(device.buffers()
                        .read(hdrRb, 0u, std::as_writable_bytes(std::span{hdrHalf}))
                        .has_value());
            outHdr.resize(pixelCount);
            for (std::size_t i = 0u; i < pixelCount; ++i) {
                outHdr[i] = {
                    render::halfToFloat(hdrHalf[i * 4u + 0u]),
                    render::halfToFloat(hdrHalf[i * 4u + 1u]),
                    render::halfToFloat(hdrHalf[i * 4u + 2u]),
                    render::halfToFloat(hdrHalf[i * 4u + 3u])};
            }

            graph.clear();
            cache.clear(device.binding());
            for (auto b :
                 {frameBuf, lightBuf, depthUp, normUp, baseUp, matUp, emisUp, aoRb, hdrRb}) {
                REQUIRE(device.buffers().destroy(b).has_value());
            }
        };

        std::vector<std::uint8_t> aoOff, aoOn, aoOdd, aoIblOff, aoIblOn;
        std::vector<std::array<float, 4>> hdrOff, hdrOn, hdrOdd, hdrIblOff, hdrIblOn;
        runGtao(64u, 64u, false, true, false, aoOff, hdrOff);
        runGtao(64u, 64u, true, true, false, aoOn, hdrOn);
        runGtao(65u, 37u, true, false, false, aoOdd, hdrOdd);
        runGtao(64u, 64u, false, false, true, aoIblOff, hdrIblOff);
        runGtao(64u, 64u, true, false, true, aoIblOn, hdrIblOn);

        // Raw preview skips the blur. Leaving grayscale must restore the normal AO path.
        std::vector<std::uint8_t> previewAo;
        std::vector<std::array<float, 4>> previewHdr;
        auto renderPreview = [&](Experiment preview) {
            runGtao(
                64u, 64u, true, true, false, previewAo, previewHdr, Sampling::Baseline32, preview);
        };
        renderPreview({.grayscale = true, .raw = true});
        REQUIRE(previewAo.size() == 64u * 64u);
        CHECK(previewAo[64u + 10u] == 255u);
        CHECK_FALSE(std::ranges::equal(previewAo, aoOn));
        renderPreview({.raw = true});
        CHECK(std::ranges::equal(previewAo, aoOn));

        auto aoAt = [&](const std::vector<std::uint8_t>& buf,
                        std::uint32_t w,
                        std::uint32_t x,
                        std::uint32_t y) {
            return static_cast<float>(buf[std::size_t{y} * w + x]) / 255.0F;
        };

        // 1. Background pixels (y = 1) must be exact 1.0 (no dark fringe).
        CHECK(std::fabs(aoAt(aoOn, 64u, 10u, 1u) - 1.0F) < 1e-4F);
        CHECK(std::fabs(aoAt(aoOn, 64u, 32u, 1u) - 1.0F) < 1e-4F);

        // 2. Open flat wall far from corner approaches 1.0; concave crease is strongly occluded
        //    and recovers monotonically with distance from the corner.
        const float flatAo = aoAt(aoOn, 64u, 4u, 32u);
        const float midAo = aoAt(aoOn, 64u, 25u, 32u);
        const float cornerAo = aoAt(aoOn, 64u, 31u, 32u);
        INFO("flatAo=" << flatAo << " midAo=" << midAo << " cornerAo=" << cornerAo);
        CHECK(flatAo >= 0.90F);
        CHECK(cornerAo <= 0.82F);
        CHECK(cornerAo < flatAo - 0.15F);
        CHECK(cornerAo < midAo);
        CHECK(midAo < flatAo);

        for (auto budget : {Sampling::Baseline32, Sampling::Balanced18, Sampling::Radial16}) {
            CAPTURE(budget);
            std::vector<std::uint8_t> ao;
            std::vector<std::array<float, 4>> hdr;
            auto renderCrease = [&](auto& pixels, Experiment mode) {
                runGtao(65u, 37u, true, false, false, pixels, hdr, budget, mode);
            };
            renderCrease(ao, {.depthMips = true});
            REQUIRE(ao.size() == aoOdd.size());
            CHECK(aoAt(ao, 65u, 10u, 1u) == 1.0F);
            std::vector<std::uint8_t> lodZero;
            renderCrease(lodZero, {});
            REQUIRE(lodZero.size() == ao.size());
            const float flatBase = aoAt(lodZero, 65u, 4u, 18u);
            const float flatMip = aoAt(ao, 65u, 4u, 18u);
            CAPTURE(flatBase, flatMip);
            CHECK(flatBase > 0.90F);
            CHECK(std::abs(flatMip - flatBase) <= 1.0F / 255.0F);
            CHECK(aoAt(ao, 65u, 31u, 18u) < 0.95F);
            if (budget == Sampling::Baseline32) {
                CHECK_FALSE(std::ranges::equal(ao, aoOdd));
            }
            // Same scene and budget, only the depth LOD transition changes.
            std::vector<std::uint8_t> smooth;
            renderCrease(smooth, {.depthMips = true, .smoothLod = true});
            REQUIRE(smooth.size() == ao.size());
            CHECK(aoAt(smooth, 65u, 10u, 1u) == 1.0F);
            CHECK(std::abs(aoAt(smooth, 65u, 4u, 18u) - flatBase) <= 1.0F / 255.0F);
            CHECK(aoAt(smooth, 65u, 31u, 18u) < 0.95F);
            if (budget == Sampling::Baseline32) {
                CHECK_FALSE(std::ranges::equal(smooth, ao));
                std::vector<std::uint8_t> noPyramid;
                renderCrease(noPyramid, {.smoothLod = true});
                CHECK(std::ranges::equal(noPyramid, lodZero));
            }
            const auto compareBackend = [](auto& reference, const auto& pixels) {
                if (reference.empty()) {
                    reference = pixels;
                    return;
                }
                REQUIRE(reference.size() == pixels.size());
                for (std::size_t j = 0; j < pixels.size(); ++j) {
                    REQUIRE(std::abs(int(pixels[j]) - int(reference[j])) <= 1);
                }
            };
            compareBackend(heapMipAo[static_cast<std::size_t>(budget)], ao);
            compareBackend(heapSmoothAo[static_cast<std::size_t>(budget)], smooth);

            // Compute single-dispatch depth prefilter parity across all 3 budgets and fixed/smooth
            // LOD modes against both Raster and Set/Heap backends.
            if (gtaoPass.depthComputeSupport().supported) {
                std::vector<std::uint8_t> computeAo;
                std::vector<std::uint8_t> computeSmooth;
                renderCrease(
                    computeAo,
                    {.depthMips = true, .depthBackend = render::GtaoDepthBackend::Compute});
                renderCrease(
                    computeSmooth,
                    {.depthMips = true,
                     .depthBackend = render::GtaoDepthBackend::Compute,
                     .smoothLod = true});
                REQUIRE(computeAo.size() == ao.size());
                REQUIRE(computeSmooth.size() == smooth.size());
                int maxRasterComputeDiff = 0;
                int maxRasterComputeSmoothDiff = 0;
                for (std::size_t j = 0u; j < ao.size(); ++j) {
                    maxRasterComputeDiff =
                        (std::max)(maxRasterComputeDiff, std::abs(int(computeAo[j]) - int(ao[j])));
                    maxRasterComputeSmoothDiff =
                        (std::max)(maxRasterComputeSmoothDiff,
                                   std::abs(int(computeSmooth[j]) - int(smooth[j])));
                }
                CAPTURE(maxRasterComputeDiff, maxRasterComputeSmoothDiff);
                CHECK(maxRasterComputeDiff <= 1);
                CHECK(maxRasterComputeSmoothDiff <= 1);
                compareBackend(heapComputeMipAo[static_cast<std::size_t>(budget)], computeAo);
                compareBackend(
                    heapComputeSmoothAo[static_cast<std::size_t>(budget)], computeSmooth);
            }
        }

        // Change only sampling. A disconnected push field would repeat the baseline.
        constexpr std::array presets{Sampling::Balanced18, Sampling::Radial16};
        for (std::size_t i = 0; i < presets.size(); ++i) {
            CAPTURE(i);
            std::vector<std::uint8_t> ao;
            std::vector<std::array<float, 4>> hdr;
            runGtao(64u, 64u, true, true, false, ao, hdr, presets[i]);
            REQUIRE(ao.size() == aoOn.size());
            std::uint64_t absoluteError = 0u;
            for (std::size_t j = 0; j < ao.size(); ++j) {
                absoluteError += static_cast<std::uint64_t>(std::abs(int(ao[j]) - int(aoOn[j])));
            }
            const double meanDifference =
                static_cast<double>(absoluteError) / (255.0 * static_cast<double>(ao.size()));
            CAPTURE(meanDifference);
            CHECK(absoluteError > 0u);
            CHECK(aoAt(ao, 64u, 10u, 1u) == 1.0F);
            const float flat = aoAt(ao, 64u, 4u, 32u);
            const float mid = aoAt(ao, 64u, 25u, 32u);
            const float corner = aoAt(ao, 64u, 31u, 32u);
            CAPTURE(flat, mid, corner);
            CHECK(flat > 0.97F);
            CHECK(corner < flat - 0.15F);
            CHECK(corner < mid);
            CHECK(mid < flat);
            if (heapBudgets[i].empty()) {
                heapBudgets[i] = ao;
            } else {
                REQUIRE(ao.size() == heapBudgets[i].size());
                int maxDiff = 0;
                for (std::size_t j = 0; j < ao.size(); ++j) {
                    maxDiff = (std::max)(maxDiff, std::abs(int(ao[j]) - int(heapBudgets[i][j])));
                }
                CHECK(maxDiff <= 1);
            }
        }
        CHECK_FALSE(std::ranges::equal(heapBudgets[0], heapBudgets[1]));

        // 3. Direct directional light (without IBL) and pure emissive pixels are unaffected by
        // GTAO.
        const std::size_t flatIdx = std::size_t{32u} * 64u + 4u;
        const std::size_t cornerIdx = std::size_t{32u} * 64u + 31u;
        const std::size_t emissiveIdx = std::size_t{60u} * 64u + 4u;
        CHECK(std::fabs(hdrOn[cornerIdx][0] - hdrOff[cornerIdx][0]) < 1e-3F);
        CHECK(std::fabs(hdrOn[emissiveIdx][0] - hdrOff[emissiveIdx][0]) < 1e-3F);
        CHECK(std::fabs(hdrOn[emissiveIdx][1] - hdrOff[emissiveIdx][1]) < 1e-3F);

        // 3b. Indirect IBL lighting IS attenuated proportionally by GTAO at the corner,
        //     while the open flat wall remains unoccluded.
        REQUIRE(hdrIblOff[cornerIdx][0] > 0.05F);
        REQUIRE(hdrIblOff[flatIdx][0] > 0.05F);
        const float cornerIblRatio = hdrIblOn[cornerIdx][0] / hdrIblOff[cornerIdx][0];
        const float flatIblRatio = hdrIblOn[flatIdx][0] / hdrIblOff[flatIdx][0];
        INFO(
            "cornerIblRatio=" << cornerIblRatio << " cornerAo=" << cornerAo
                              << " flatIblRatio=" << flatIblRatio);
        CHECK(std::fabs(cornerIblRatio - cornerAo) < 0.05F);
        CHECK(cornerIblRatio < 0.80F);
        CHECK(flatIblRatio >= 0.95F);

        // 4. Odd extent (65x37) also produces valid corner occlusion and exact background = 1.0.
        CHECK(std::fabs(aoAt(aoOdd, 65u, 32u, 1u) - 1.0F) < 1e-4F);
        const float oddCorner = aoAt(aoOdd, 65u, 31u, 18u);
        const float oddFlat = aoAt(aoOdd, 65u, 4u, 18u);
        CAPTURE(oddCorner, oddFlat);
        CHECK(oddFlat >= 0.90F);
        CHECK(oddCorner < oddFlat - 0.10F);

        // 5. Heap 1.4 vs Set 1.3 pixel parity within 1/255.
        if (heapAo64.empty()) {
            heapAo64 = aoOn;
            heapAoOdd = aoOdd;
        } else {
            REQUIRE(aoOn.size() == heapAo64.size());
            int maxDiff64 = 0;
            for (std::size_t i = 0u; i < aoOn.size(); ++i) {
                maxDiff64 = (std::max)(maxDiff64, std::abs(int(aoOn[i]) - int(heapAo64[i])));
            }
            CHECK(maxDiff64 <= 1);
            REQUIRE(aoOdd.size() == heapAoOdd.size());
            int maxDiffOdd = 0;
            for (std::size_t i = 0u; i < aoOdd.size(); ++i) {
                maxDiffOdd = (std::max)(maxDiffOdd, std::abs(int(aoOdd[i]) - int(heapAoOdd[i])));
            }
            CHECK(maxDiffOdd <= 1);
        }

        command->reset();
        lightingPass.release(device.binding());
        gtaoPass.release();
        shared.release(device.binding());
        harness.closeAndVerifyClean();
    }
}

TEST_CASE(
    "GtaoPass handles tilted planes, detached occluder anti-halo, screen edges, and debug view",
    "[render-gtao-parity]") {
    for (auto backend :
         {rhi::BindingBackendPreference::Auto, rhi::BindingBackendPreference::DescriptorSet13}) {
        auto harness = RgGpuHarness::open(
            backend == rhi::BindingBackendPreference::Auto ? "gtao-quality-heap"
                                                           : "gtao-quality-set",
            backend);
        auto& device = *harness.device;
        render::PassPrepareContext baseCtx(device);
        REQUIRE(baseCtx.shaders().loadManifest(fs::path(AR_TEST_SHADER_DIR)).has_value());

        render::SharedSamplers shared;
        REQUIRE(shared.prepare(baseCtx).has_value());
        render::PassPrepareContext sharedCtx = baseCtx.withSharedSamplers(shared.slots());

        render::GtaoPass gtaoPass;
        REQUIRE(gtaoPass.prepare(sharedCtx).has_value());
        render::DeferredLightingPass lightingPass;
        REQUIRE(lightingPass.prepare(sharedCtx).has_value());

        core::FrameLinearArena arena(256u * 1024u, core::MemoryTag::RenderWorld);
        render::RenderGraph graph;
        render::TransientBindingCache cache;
        auto command = device.createCommandContext();
        REQUIRE(command);

        constexpr std::uint32_t kWidth = 64u;
        constexpr std::uint32_t kHeight = 64u;
        constexpr std::size_t kPixelCount = std::size_t{kWidth} * std::size_t{kHeight};
        constexpr float kNear = 0.1F;
        constexpr float kFar = 100.0F;
        const glm::mat4 view{1.0F};
        const glm::mat4 proj = ar::core::perspectiveReverseZ(1.04719755F, 1.0F, kNear, kFar);
        const glm::mat4 viewProj = proj * view;
        const glm::mat4 invViewProj = glm::inverse(viewProj);

        auto depthOf = [&](float zView) -> float {
            const glm::vec4 c = proj * glm::vec4(0.0F, 0.0F, zView, 1.0F);
            return c.z / c.w;
        };
        auto packF16 = [](float v) -> std::uint16_t {
            std::uint32_t bits = 0u;
            std::memcpy(&bits, &v, sizeof(bits));
            const std::uint32_t sign = (bits >> 16u) & 0x8000u;
            const std::int32_t exp = static_cast<std::int32_t>((bits >> 23u) & 0xFFu) - 127 + 15;
            const std::uint32_t mant = bits & 0x7FFFFFu;
            if (exp <= 0) {
                return static_cast<std::uint16_t>(sign);
            }
            if (exp >= 31) {
                return static_cast<std::uint16_t>(sign | 0x7C00u);
            }
            return static_cast<std::uint16_t>(
                sign | (static_cast<std::uint32_t>(exp) << 10u) | (mant >> 13u));
        };

        auto runScenario = [&](const std::vector<float>& depthData,
                               const std::vector<std::uint16_t>& normalHalf,
                               render::GtaoSampling budget,
                               bool debugVisualize,
                               std::vector<std::uint8_t>& outAo,
                               std::vector<std::array<float, 4>>& outHdr) {
            gpu::FrameGpu frameGpu{};
            frameGpu.view = view;
            frameGpu.proj = proj;
            frameGpu.viewProj = viewProj;
            frameGpu.invViewProj = invViewProj;
            frameGpu.viewportAndInvExtent = {
                float(kWidth), float(kHeight), 1.0F / float(kWidth), 1.0F / float(kHeight)};
            frameGpu.nearFarAndFlags = {kNear, kFar, 1.0F, 0.0F};

            gpu::LightGpu lightGpu{};
            lightGpu.directionAndIntensity = {0.0F, 0.0F, 1.0F, 3.0F};
            lightGpu.colorAndShadowBias = {1.0F, 0.5F, 0.25F, 0.0F};
            lightGpu.envParams = {0.0F, 0.0F, 0.0F, 1.0F};

            std::vector<std::uint8_t> baseData(kPixelCount * 4u, 200u);
            std::vector<std::uint8_t> matData(kPixelCount * 2u, 128u);
            std::vector<std::uint16_t> emissiveHalf(kPixelCount * 4u, 0u);
            for (std::size_t i = 0u; i < kPixelCount; ++i) {
                emissiveHalf[i * 4u + 0u] = packF16(2.0F);
                emissiveHalf[i * 4u + 3u] = packF16(1.0F);
            }

            auto makeBuf = [&](std::size_t bytes, rhi::BufferUsage usage, rhi::MemoryDomain dom) {
                auto b = device.buffers().create({bytes, usage, dom});
                REQUIRE(b.has_value());
                return *b;
            };
            const auto frameBuf = makeBuf(
                sizeof(gpu::FrameGpu),
                rhi::BufferUsage::StorageBuffer | rhi::BufferUsage::UniformBuffer |
                    rhi::BufferUsage::TransferDst,
                rhi::MemoryDomain::CpuToGpu);
            const auto lightBuf = makeBuf(
                sizeof(gpu::LightGpu),
                rhi::BufferUsage::StorageBuffer | rhi::BufferUsage::UniformBuffer |
                    rhi::BufferUsage::TransferDst,
                rhi::MemoryDomain::CpuToGpu);
            const auto depthUp = makeBuf(
                depthData.size() * sizeof(float),
                rhi::BufferUsage::TransferSrc,
                rhi::MemoryDomain::CpuToGpu);
            const auto normUp = makeBuf(
                normalHalf.size() * sizeof(std::uint16_t),
                rhi::BufferUsage::TransferSrc,
                rhi::MemoryDomain::CpuToGpu);
            const auto baseUp = makeBuf(
                baseData.size(), rhi::BufferUsage::TransferSrc, rhi::MemoryDomain::CpuToGpu);
            const auto matUp =
                makeBuf(matData.size(), rhi::BufferUsage::TransferSrc, rhi::MemoryDomain::CpuToGpu);
            const auto emisUp = makeBuf(
                emissiveHalf.size() * sizeof(std::uint16_t),
                rhi::BufferUsage::TransferSrc,
                rhi::MemoryDomain::CpuToGpu);
            const auto aoRb =
                makeBuf(kPixelCount, rhi::BufferUsage::TransferDst, rhi::MemoryDomain::GpuToCpu);
            const auto hdrRb = makeBuf(
                kPixelCount * 4u * sizeof(std::uint16_t),
                rhi::BufferUsage::TransferDst,
                rhi::MemoryDomain::GpuToCpu);

            REQUIRE(device.buffers()
                        .write(frameBuf, 0u, std::as_bytes(std::span{&frameGpu, 1u}))
                        .has_value());
            REQUIRE(device.buffers()
                        .write(lightBuf, 0u, std::as_bytes(std::span{&lightGpu, 1u}))
                        .has_value());
            REQUIRE(device.buffers()
                        .write(depthUp, 0u, std::as_bytes(std::span{depthData}))
                        .has_value());
            REQUIRE(device.buffers()
                        .write(normUp, 0u, std::as_bytes(std::span{normalHalf}))
                        .has_value());
            REQUIRE(
                device.buffers().write(baseUp, 0u, std::as_bytes(std::span{baseData})).has_value());
            REQUIRE(
                device.buffers().write(matUp, 0u, std::as_bytes(std::span{matData})).has_value());
            REQUIRE(device.buffers()
                        .write(emisUp, 0u, std::as_bytes(std::span{emissiveHalf}))
                        .has_value());

            REQUIRE(device.beginFrame());
            arena.reset();
            graph.reset(arena);

            render::FrameBlackboard bb{};
            bb.samplers = shared.slots();
            bb.cameraFrameBuffer = graph.importBuffer(
                "FrameUbo",
                device.buffers(),
                frameBuf,
                {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});
            bb.directionalLightBuffer = graph.importBuffer(
                "LightUbo",
                device.buffers(),
                lightBuf,
                {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});

            render::RgTextureDesc depthDesc{};
            depthDesc.width = kWidth;
            depthDesc.height = kHeight;
            depthDesc.format = rhi::Format::D32Sfloat;
            render::RgTextureDesc normDesc{};
            normDesc.width = kWidth;
            normDesc.height = kHeight;
            normDesc.format = rhi::Format::Rgba16Float;
            render::RgTextureDesc baseDesc{};
            baseDesc.width = kWidth;
            baseDesc.height = kHeight;
            baseDesc.format = rhi::Format::Rgba8Unorm;
            render::RgTextureDesc matDesc{};
            matDesc.width = kWidth;
            matDesc.height = kHeight;
            matDesc.format = rhi::Format::Rg8Unorm;

            bb.gbuffer.depth = graph.createTexture("GbDepth", depthDesc);
            bb.gbuffer.normal = graph.createTexture("GbNorm", normDesc);
            bb.gbuffer.baseColor = graph.createTexture("GbBase", baseDesc);
            bb.gbuffer.material = graph.createTexture("GbMat", matDesc);
            bb.gbuffer.emissiveAo = graph.createTexture("GbEmisAo", normDesc);

            auto impDepthUp = graph.importBuffer(
                "DepthUp",
                device.buffers(),
                depthUp,
                {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});
            auto impNormUp = graph.importBuffer(
                "NormUp",
                device.buffers(),
                normUp,
                {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});
            auto impBaseUp = graph.importBuffer(
                "BaseUp",
                device.buffers(),
                baseUp,
                {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});
            auto impMatUp = graph.importBuffer(
                "MatUp",
                device.buffers(),
                matUp,
                {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});
            auto impEmisUp = graph.importBuffer(
                "EmisUp",
                device.buffers(),
                emisUp,
                {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});

            struct UploadGb {
                render::RgTransferBuffer bDepth, bNorm, bBase, bMat, bEmis;
                render::RgTransferTexture tDepth, tNorm, tBase, tMat, tEmis;
            };
            graph.addTransferPass<UploadGb>(
                "UploadQualityGBuffer",
                [&](render::TransferPassBuilder& b, UploadGb& d) {
                    d.bDepth = b.readBuffer(impDepthUp);
                    d.bNorm = b.readBuffer(impNormUp);
                    d.bBase = b.readBuffer(impBaseUp);
                    d.bMat = b.readBuffer(impMatUp);
                    d.bEmis = b.readBuffer(impEmisUp);
                    auto wD = b.writeTexture(
                        bb.gbuffer.depth,
                        render::RgSubresourceRange{rhi::ImageAspect::Depth, 0u, 1u, 0u, 1u});
                    bb.gbuffer.depth = wD.texture;
                    d.tDepth = wD.token;
                    auto wN = b.writeTexture(bb.gbuffer.normal);
                    bb.gbuffer.normal = wN.texture;
                    d.tNorm = wN.token;
                    auto wB = b.writeTexture(bb.gbuffer.baseColor);
                    bb.gbuffer.baseColor = wB.texture;
                    d.tBase = wB.token;
                    auto wM = b.writeTexture(bb.gbuffer.material);
                    bb.gbuffer.material = wM.texture;
                    d.tMat = wM.token;
                    auto wE = b.writeTexture(bb.gbuffer.emissiveAo);
                    bb.gbuffer.emissiveAo = wE.texture;
                    d.tEmis = wE.token;
                },
                [](render::TransferContext& ctx, const UploadGb& d) {
                    const rhi::BufferImageCopyRegion depthReg{
                        0u,
                        0u,
                        0u,
                        rhi::ImageAspect::Depth,
                        0u,
                        0u,
                        1u,
                        {0, 0, 0},
                        {kWidth, kHeight, 1u}};
                    const rhi::BufferImageCopyRegion colorReg{
                        0u,
                        0u,
                        0u,
                        rhi::ImageAspect::Color,
                        0u,
                        0u,
                        1u,
                        {0, 0, 0},
                        {kWidth, kHeight, 1u}};
                    ctx.copyBufferToImage(d.bDepth, d.tDepth, std::span{&depthReg, 1u});
                    ctx.copyBufferToImage(d.bNorm, d.tNorm, std::span{&colorReg, 1u});
                    ctx.copyBufferToImage(d.bBase, d.tBase, std::span{&colorReg, 1u});
                    ctx.copyBufferToImage(d.bMat, d.tMat, std::span{&colorReg, 1u});
                    ctx.copyBufferToImage(d.bEmis, d.tEmis, std::span{&colorReg, 1u});
                });

            render::PostProcessSettings pp{};
            pp.gtao.enabled = true;
            pp.gtao.sampling = budget;
            pp.gtao.radiusMeters = 1.0F;
            pp.gtao.strength = 1.0F;
            pp.gtao.falloff = 0.65F;
            pp.gtao.debugVisualize = debugVisualize;
            auto aoTex = gtaoPass.addToGraph(
                graph,
                render::GtaoInput{
                    .surface = render::SurfaceInput::fromHandles(
                        bb.gbuffer.depth, bb.gbuffer.normal, bb.cameraFrameBuffer),
                    .settings = pp.gtao,
                    .bindingEpoch = bb.samplers.bindingEpoch});
            REQUIRE(aoTex.has_value());
            CHECK_FALSE(bb.post.screenSpaceAo.valid());
            bb.post.screenSpaceAo = *aoTex;
            auto hdrTex = lightingPass.addToGraph(
                graph, bb, {kWidth, kHeight}, std::nullopt, 0.002F, 1.0F, debugVisualize);
            REQUIRE(hdrTex.has_value());

            auto impAoRb = graph.importBuffer(
                "AoRb",
                device.buffers(),
                aoRb,
                {},
                render::RgBufferSyncState{rhi::PipelineStage::Host, rhi::AccessFlags::HostRead});
            auto impHdrRb = graph.importBuffer(
                "HdrRb",
                device.buffers(),
                hdrRb,
                {},
                render::RgBufferSyncState{rhi::PipelineStage::Host, rhi::AccessFlags::HostRead});
            struct ReadbackOut {
                render::RgTransferTexture ao, hdr;
                render::RgTransferBuffer bAo, bHdr;
            };
            graph.addTransferPass<ReadbackOut>(
                "ReadbackQuality",
                [&](render::TransferPassBuilder& b, ReadbackOut& d) {
                    d.ao = b.readTexture(bb.post.screenSpaceAo);
                    d.bAo = b.writeBuffer(impAoRb).token;
                    d.hdr = b.readTexture(*hdrTex);
                    d.bHdr = b.writeBuffer(impHdrRb).token;
                },
                [](render::TransferContext& ctx, const ReadbackOut& d) {
                    const rhi::BufferImageCopyRegion reg{
                        0u,
                        0u,
                        0u,
                        rhi::ImageAspect::Color,
                        0u,
                        0u,
                        1u,
                        {0, 0, 0},
                        {kWidth, kHeight, 1u}};
                    ctx.copyImageToBuffer(d.ao, d.bAo, std::span{&reg, 1u});
                    ctx.copyImageToBuffer(d.hdr, d.bHdr, std::span{&reg, 1u});
                });

            REQUIRE(graph.compile().has_value());
            auto sp = graph.executeAndSubmit(device, **command, cache);
            REQUIRE(sp.has_value());
            device.endFrame(*sp);
            REQUIRE(device.queues().wait(*sp).has_value());

            outAo.assign(kPixelCount, 0u);
            REQUIRE(device.buffers().invalidate(aoRb).has_value());
            REQUIRE(device.buffers()
                        .read(aoRb, 0u, std::as_writable_bytes(std::span{outAo}))
                        .has_value());
            REQUIRE(device.buffers().invalidate(hdrRb).has_value());
            std::vector<std::uint16_t> hdrHalf(kPixelCount * 4u);
            REQUIRE(device.buffers()
                        .read(hdrRb, 0u, std::as_writable_bytes(std::span{hdrHalf}))
                        .has_value());
            outHdr.resize(kPixelCount);
            for (std::size_t i = 0u; i < kPixelCount; ++i) {
                outHdr[i] = {
                    render::halfToFloat(hdrHalf[i * 4u + 0u]),
                    render::halfToFloat(hdrHalf[i * 4u + 1u]),
                    render::halfToFloat(hdrHalf[i * 4u + 2u]),
                    render::halfToFloat(hdrHalf[i * 4u + 3u])};
            }

            graph.clear();
            cache.clear(device.binding());
            for (auto b :
                 {frameBuf, lightBuf, depthUp, normUp, baseUp, matUp, emisUp, aoRb, hdrRb}) {
                REQUIRE(device.buffers().destroy(b).has_value());
            }
        };

        auto aoAt = [](const std::vector<std::uint8_t>& buf, std::uint32_t x, std::uint32_t y) {
            return static_cast<float>(buf[std::size_t{y} * kWidth + x]) / 255.0F;
        };

        for (auto budget :
             {render::GtaoSampling::Baseline32,
              render::GtaoSampling::Balanced18,
              render::GtaoSampling::Radial16}) {
            INFO("GTAO sampling preset " << static_cast<unsigned>(budget));
            // Scenario A: Open 45-degree tilted plane (normal = normalize(-1, 0, 1)) + sky band.
            // Verifies correct Jimenez slice normalization, zero self-occlusion, smooth plane-aware
            // bilateral filtering, screen edges, and isolated gtao.debugVisualize output.
            {
                std::vector<float> depthData(kPixelCount, 0.0F);
                std::vector<std::uint16_t> normalHalf(kPixelCount * 4u, 0u);
                const glm::vec3 n45 = glm::normalize(glm::vec3(-1.0F, 0.0F, 1.0F));
                for (std::uint32_t y = 0u; y < kHeight; ++y) {
                    for (std::uint32_t x = 0u; x < kWidth; ++x) {
                        const std::size_t idx = std::size_t{y} * kWidth + x;
                        if (y < 4u) {
                            depthData[idx] = 0.0F;
                            continue;
                        }
                        const float rx =
                            (2.0F * (static_cast<float>(x) + 0.5F) / float(kWidth) - 1.0F) /
                            proj[0][0];
                        // Plane: -x + z = -4.0 (normal = normalize(-1, 0, 1)), view ray x = -rx * z
                        // => z * (1.0 + rx) = -4.0.
                        const float zView = -4.0F / (1.0F + rx);
                        depthData[idx] = depthOf(zView);
                        normalHalf[idx * 4u + 0u] = packF16(n45.x);
                        normalHalf[idx * 4u + 1u] = packF16(n45.y);
                        normalHalf[idx * 4u + 2u] = packF16(n45.z);
                        normalHalf[idx * 4u + 3u] = packF16(1.0F);
                    }
                }
                std::vector<std::uint8_t> ao;
                std::vector<std::array<float, 4>> hdrDebug;
                runScenario(depthData, normalHalf, budget, true, ao, hdrDebug);

                // Open 45-degree plane remains unoccluded and smooth across interior & screen
                // edges.
                const float centerAo = aoAt(ao, 32u, 32u);
                const float leftEdgeAo = aoAt(ao, 0u, 32u);
                const float rightEdgeAo = aoAt(ao, 63u, 32u);
                const float bottomEdgeAo = aoAt(ao, 32u, 63u);
                CHECK(centerAo >= 0.94F);
                CHECK(leftEdgeAo >= 0.90F);
                CHECK(rightEdgeAo >= 0.90F);
                CHECK(bottomEdgeAo >= 0.90F);

                // Debug visualization outputs pure grayscale AO isolated from direct/emissive
                // lighting, and background pixels (y = 1) render exact white (1, 1, 1).
                const auto& bgPix = hdrDebug[std::size_t{1u} * kWidth + 32u];
                CHECK(std::fabs(bgPix[0] - 1.0F) < 1e-3F);
                CHECK(std::fabs(bgPix[1] - 1.0F) < 1e-3F);
                CHECK(std::fabs(bgPix[2] - 1.0F) < 1e-3F);
                const auto& fgPix = hdrDebug[std::size_t{32u} * kWidth + 32u];
                CHECK(std::fabs(fgPix[0] - centerAo) < 0.02F);
                CHECK(std::fabs(fgPix[1] - fgPix[0]) < 1e-3F);
                CHECK(std::fabs(fgPix[2] - fgPix[0]) < 1e-3F);
            }

            // Scenario B: Detached foreground occluder at z = -1.5 in front of a back wall at z =
            // -4.0 (separation 2.5m > radius 1.0m). Background wall adjacent to the silhouette must
            // not suffer a dark halo from the distant foreground object.
            {
                std::vector<float> depthData(kPixelCount, 0.0F);
                std::vector<std::uint16_t> normalHalf(kPixelCount * 4u, 0u);
                for (std::uint32_t y = 0u; y < kHeight; ++y) {
                    for (std::uint32_t x = 0u; x < kWidth; ++x) {
                        const std::size_t idx = std::size_t{y} * kWidth + x;
                        const bool inOccluder = (x >= 20u && x < 44u && y >= 20u && y < 44u);
                        depthData[idx] = depthOf(inOccluder ? -1.5F : -4.0F);
                        normalHalf[idx * 4u + 0u] = packF16(0.0F);
                        normalHalf[idx * 4u + 1u] = packF16(0.0F);
                        normalHalf[idx * 4u + 2u] = packF16(1.0F);
                        normalHalf[idx * 4u + 3u] = packF16(1.0F);
                    }
                }
                std::vector<std::uint8_t> ao;
                std::vector<std::array<float, 4>> hdr;
                runScenario(depthData, normalHalf, budget, false, ao, hdr);

                // Adjacent background wall pixels right outside the foreground silhouette (x=19,
                // x=44).
                CHECK(aoAt(ao, 19u, 32u) >= 0.95F);
                CHECK(aoAt(ao, 44u, 32u) >= 0.95F);
                CHECK(aoAt(ao, 32u, 19u) >= 0.95F);
                CHECK(aoAt(ao, 32u, 44u) >= 0.95F);
            }
        }
        command->reset();
        lightingPass.release(device.binding());
        gtaoPass.release();
        shared.release(device.binding());
        harness.closeAndVerifyClean();
    }
}

TEST_CASE(
    "GTAO depth pyramid preserves trailing texels and rejects near outliers",
    "[render-gtao-parity]") {
    for (auto backend :
         {rhi::BindingBackendPreference::Auto, rhi::BindingBackendPreference::DescriptorSet13}) {
        auto harness = RgGpuHarness::open(
            backend == rhi::BindingBackendPreference::Auto ? "ao-depth-heap" : "ao-depth-set",
            backend);
        auto& device = *harness.device;
        render::PassPrepareContext prep(device);
        REQUIRE(prep.shaders().loadManifest(fs::path(AR_TEST_SHADER_DIR)));
        render::GtaoDepthPass pass;
        REQUIRE(pass.prepare(prep));
        auto cmd = device.createCommandContext();
        REQUIRE(cmd);
        auto upload = device.buffers().create(
            {4096, rhi::BufferUsage::TransferSrc, rhi::MemoryDomain::CpuToGpu});
        auto camera = device.buffers().create(
            {sizeof(gpu::FrameGpu), rhi::BufferUsage::StorageBuffer, rhi::MemoryDomain::CpuToGpu});
        auto readback = device.buffers().create(
            {4096, rhi::BufferUsage::TransferDst, rhi::MemoryDomain::GpuToCpu});
        REQUIRE(upload);
        REQUIRE(camera);
        REQUIRE(readback);
        gpu::FrameGpu frame{};
        frame.view = glm::mat4(1.0F);
        frame.proj = ar::core::perspectiveReverseZ(1.0F, 1.0F, 0.1F, 100.0F);
        frame.invViewProj = glm::inverse(frame.proj);
        REQUIRE(device.buffers().write(*camera, 0, std::as_bytes(std::span{&frame, 1u})));
        core::FrameLinearArena arena;
        render::RenderGraph graph;
        render::TransientBindingCache cache;
        for (auto extent : {rhi::Extent2D{17, 9}, {1, 7}, {1, 1}, {2, 2}}) {
            const auto w = extent.width, h = extent.height;
            CAPTURE(w, h);
            // All sky except a near sample immediately before the final far sample.
            // Only the last texel of each reduced level may be nonzero.
            std::vector<float> depth(w * h, 0.0F);
            auto project = [&](float z) {
                auto clip = frame.proj * glm::vec4(0, 0, -z, 1);
                return clip.z / clip.w;
            };
            depth.back() = project(4.0F);
            const bool fade = w == 2;
            if (depth.size() > 1) {
                depth[depth.size() - 2] = project(fade ? 3.25F : 1.0F);
            }
            REQUIRE(device.buffers().write(*upload, 0, std::as_bytes(std::span{depth})));
            REQUIRE(device.beginFrame());
            arena.reset();
            graph.reset(arena);
            auto desc = makeColor2D(w, h);
            desc.format = rhi::Format::D32Sfloat;
            auto input = graph.createTexture("Depth", desc);
            const render::RgBufferSyncState host{
                rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite};
            auto src = graph.importBuffer("DepthUpload", device.buffers(), *upload, host);
            auto view = graph.importBuffer("Camera", device.buffers(), *camera, host);
            struct Copy {
                render::RgTransferTexture image;
                render::RgTransferBuffer buffer;
            };
            graph.addTransferPass<Copy>(
                "UploadDepth",
                [&](render::TransferPassBuilder& b, Copy& d) {
                    auto out = b.writeTexture(
                        input, render::RgSubresourceRange::all(rhi::ImageAspect::Depth));
                    d.image = out.token;
                    input = out.texture;
                    d.buffer = b.readBuffer(src);
                },
                [w, h](render::TransferContext& c, const Copy& d) {
                    const rhi::BufferImageCopyRegion r{
                        0, 0, 0, rhi::ImageAspect::Depth, 0, 0, 1, {0, 0, 0}, {w, h, 1}};
                    c.copyBufferToImage(d.buffer, d.image, std::span{&r, 1u});
                });
            CHECK_FALSE(pass.addToGraph(graph, input, view, 0.0F, 0.5F).has_value());
            auto result = pass.addToGraph(graph, input, view, 4.0F / 3.0F, 0.5F);
            REQUIRE(result);
            REQUIRE(result->levels == (w == 17 ? 5u : h == 7 ? 3u : w == 2 ? 2u : 1u));
            auto dst = graph.importBuffer(
                "Readback",
                device.buffers(),
                *readback,
                {},
                render::RgBufferSyncState{rhi::PipelineStage::Host, rhi::AccessFlags::HostRead});
            std::vector<float> expected;
            std::array<rhi::BufferImageCopyRegion, 5> regions{};
            for (std::uint32_t i = 0; i < result->levels; ++i) {
                const auto width = std::max(w >> i, 1u), height = std::max(h >> i, 1u);
                regions[i] = {
                    expected.size() * sizeof(float),
                    0,
                    0,
                    rhi::ImageAspect::Color,
                    i,
                    0,
                    1,
                    {0, 0, 0},
                    {width, height, 1}};
                expected.resize(expected.size() + width * height, 0.0F);
                // Radius 1: the 3.25 m tap gets weight 0.5 next to 4 m.
                expected.back() = fade && i > 0 ? 3.75F : 4.0F;
                if (i == 0 && depth.size() > 1) {
                    expected[depth.size() - 2] = fade ? 3.25F : 1.0F;
                }
            }
            graph.addTransferPass<Copy>(
                "ReadDepthMips",
                [&](render::TransferPassBuilder& b, Copy& d) {
                    d.image = b.readTexture(
                        result->viewDepth.rg(),
                        render::RgSubresourceRange::mipRange(0, result->levels, 0, 1));
                    d.buffer = b.writeBuffer(dst).token;
                },
                [regions, n = result->levels](render::TransferContext& c, const Copy& d) {
                    c.copyImageToBuffer(d.image, d.buffer, std::span{regions}.first(n));
                });
            REQUIRE(graph.compile());
            auto sp = graph.executeAndSubmit(device, **cmd, cache);
            REQUIRE(sp);
            device.endFrame(*sp);
            REQUIRE(device.queues().wait(*sp));
            REQUIRE(device.buffers().invalidate(*readback));
            std::vector<float> actual(expected.size());
            REQUIRE(device.buffers().read(*readback, 0, std::as_writable_bytes(std::span{actual})));
            for (std::size_t i = 0; i < actual.size(); ++i) {
                CAPTURE(i, actual[i], expected[i]);
                CHECK(std::abs(actual[i] - expected[i]) < 0.0001F);
            }
            graph.clear();
            cache.clear(device.binding());
        }
        pass.release();
        REQUIRE(device.buffers().destroy(*camera));
        REQUIRE(device.buffers().destroy(*upload));
        REQUIRE(device.buffers().destroy(*readback));
        cmd->reset();
        harness.closeAndVerifyClean();
    }
}

TEST_CASE(
    "BindingTrace captures GTAO depthSlot back to GBuffer.Depth across Heap 1.4 and Set 1.3 "
    "without changing disabled steady-state behavior",
    "[render-gtao-parity]") {
    constexpr std::uint32_t kWidth = 32u;
    constexpr std::uint32_t kHeight = 32u;
    constexpr std::size_t kPixels = std::size_t{kWidth} * std::size_t{kHeight};

    struct CapturedSemantics {
        std::string resourceName{};
        std::string usage{};
        rhi::Format format = rhi::Format::Undefined;
        rhi::Extent2D extent{};
        rhi::BindlessKind kind = rhi::BindlessKind::SampledImage;
        std::string shaderId{};
        std::string variantLabel{};
        std::vector<std::uint8_t> aoPixels{};
    };
    std::optional<CapturedSemantics> heapBaseline{};

    for (auto backend :
         {rhi::BindingBackendPreference::Auto, rhi::BindingBackendPreference::DescriptorSet13}) {
        auto harness = RgGpuHarness::open(
            backend == rhi::BindingBackendPreference::Auto ? "gtao-trace-heap" : "gtao-trace-set",
            backend);
        auto& device = *harness.device;
        render::PassPrepareContext baseCtx(device);
        REQUIRE(baseCtx.shaders().loadManifest(fs::path(AR_TEST_SHADER_DIR)).has_value());

        render::SharedSamplers shared;
        REQUIRE(shared.prepare(baseCtx).has_value());
        render::PassPrepareContext sharedCtx = baseCtx.withSharedSamplers(shared.slots());

        render::GtaoPass gtaoPass;
        REQUIRE(gtaoPass.prepare(sharedCtx).has_value());

        core::FrameLinearArena arena(256u * 1024u, core::MemoryTag::RenderWorld);
        render::RenderGraph graph;
        render::TransientBindingCache cache;
        auto command = device.createCommandContext();
        REQUIRE(command);

        const float nearPlane = 0.1F;
        const float farPlane = 100.0F;
        const glm::mat4 view{1.0F};
        const glm::mat4 proj =
            ar::core::perspectiveReverseZ(1.04719755F, 1.0F, nearPlane, farPlane);
        gpu::FrameGpu frameGpu{};
        frameGpu.view = view;
        frameGpu.proj = proj;
        frameGpu.viewProj = proj * view;
        frameGpu.invViewProj = glm::inverse(frameGpu.viewProj);
        frameGpu.viewportAndInvExtent = {
            static_cast<float>(kWidth),
            static_cast<float>(kHeight),
            1.0F / static_cast<float>(kWidth),
            1.0F / static_cast<float>(kHeight)};
        frameGpu.nearFarAndFlags = {nearPlane, farPlane, 1.0F, 0.0F};

        const auto depthVal = [&]() {
            const glm::vec4 c = proj * glm::vec4(0.0F, 0.0F, -2.0F, 1.0F);
            return c.z / c.w;
        }();
        std::vector<float> depthData(kPixels, depthVal);
        std::vector<std::uint16_t> normalHalf(kPixels * 4u, 0u);
        for (std::size_t i = 0u; i < kPixels; ++i) {
            normalHalf[i * 4u + 2u] = 0x3C00u; // +1.0 in IEEE 754 FP16
            normalHalf[i * 4u + 3u] = 0x3C00u;
        }

        auto makeBuf = [&](std::size_t bytes, rhi::BufferUsage usage, rhi::MemoryDomain dom) {
            auto b = device.buffers().create({bytes, usage, dom});
            REQUIRE(b.has_value());
            return *b;
        };
        const auto frameBuf = makeBuf(
            sizeof(gpu::FrameGpu),
            rhi::BufferUsage::StorageBuffer | rhi::BufferUsage::UniformBuffer |
                rhi::BufferUsage::TransferDst,
            rhi::MemoryDomain::CpuToGpu);
        const auto depthUp = makeBuf(
            depthData.size() * sizeof(float),
            rhi::BufferUsage::TransferSrc,
            rhi::MemoryDomain::CpuToGpu);
        const auto normUp = makeBuf(
            normalHalf.size() * sizeof(std::uint16_t),
            rhi::BufferUsage::TransferSrc,
            rhi::MemoryDomain::CpuToGpu);
        const auto aoRb =
            makeBuf(kPixels, rhi::BufferUsage::TransferDst, rhi::MemoryDomain::GpuToCpu);
        REQUIRE(device.buffers()
                    .write(frameBuf, 0u, std::as_bytes(std::span{&frameGpu, 1u}))
                    .has_value());
        REQUIRE(
            device.buffers().write(depthUp, 0u, std::as_bytes(std::span{depthData})).has_value());
        REQUIRE(
            device.buffers().write(normUp, 0u, std::as_bytes(std::span{normalHalf})).has_value());

        auto buildGtaoGraph = [&](render::RgTexture& outDepthHandle,
                                  render::RgTexture& outNormalHandle,
                                  render::RgBuffer& outFrameHandle) {
            arena.reset();
            graph.reset(arena);
            outFrameHandle = graph.importBuffer(
                "FrameCamera",
                device.buffers(),
                frameBuf,
                {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});
            const auto depthSrc = graph.importBuffer(
                "DepthUpload",
                device.buffers(),
                depthUp,
                {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});
            const auto normSrc = graph.importBuffer(
                "NormalUpload",
                device.buffers(),
                normUp,
                {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});
            const auto aoDst = graph.importBuffer(
                "AoReadback",
                device.buffers(),
                aoRb,
                {},
                render::RgBufferSyncState{rhi::PipelineStage::Host, rhi::AccessFlags::HostRead});

            render::RgTextureDesc dDesc{};
            dDesc.width = kWidth;
            dDesc.height = kHeight;
            dDesc.format = rhi::Format::D32Sfloat;
            outDepthHandle = graph.createTexture("GBuffer.Depth", dDesc);

            render::RgTextureDesc nDesc{};
            nDesc.width = kWidth;
            nDesc.height = kHeight;
            nDesc.format = rhi::Format::Rgba16Float;
            outNormalHandle = graph.createTexture("GBuffer.Normal", nDesc);

            struct UploadData {
                render::RgTransferBuffer dBuf, nBuf;
                render::RgTransferTexture dTex, nTex;
            };
            graph.addTransferPass<UploadData>(
                "UploadGBuffer",
                [&](render::TransferPassBuilder& b, UploadData& d) {
                    d.dBuf = b.readBuffer(depthSrc);
                    d.nBuf = b.readBuffer(normSrc);
                    auto dw = b.writeTexture(
                        outDepthHandle, render::RgSubresourceRange::all(rhi::ImageAspect::Depth));
                    auto nw = b.writeTexture(outNormalHandle);
                    d.dTex = dw.token;
                    d.nTex = nw.token;
                    outDepthHandle = dw.texture;
                    outNormalHandle = nw.texture;
                },
                [](render::TransferContext& c, const UploadData& d) {
                    const rhi::BufferImageCopyRegion dr{
                        0, 0, 0, rhi::ImageAspect::Depth, 0, 0, 1, {0, 0, 0}, {kWidth, kHeight, 1}};
                    const rhi::BufferImageCopyRegion nr{
                        0, 0, 0, rhi::ImageAspect::Color, 0, 0, 1, {0, 0, 0}, {kWidth, kHeight, 1}};
                    c.copyBufferToImage(d.dBuf, d.dTex, std::span{&dr, 1u});
                    c.copyBufferToImage(d.nBuf, d.nTex, std::span{&nr, 1u});
                });

            render::GtaoInput gtaoIn{};
            gtaoIn.surface =
                render::SurfaceInput::fromHandles(outDepthHandle, outNormalHandle, outFrameHandle);
            gtaoIn.settings.enabled = true;
            gtaoIn.settings.depthMips = true;
            gtaoIn.settings.smoothDepthLod = true;
            gtaoIn.bindingEpoch = shared.slots().bindingEpoch;
            auto aoTex = gtaoPass.addToGraph(graph, gtaoIn);
            REQUIRE(aoTex.has_value());

            struct ReadbackData {
                render::RgTransferTexture src;
                render::RgTransferBuffer dst;
            };
            graph.addTransferPass<ReadbackData>(
                "ReadbackAo",
                [&](render::TransferPassBuilder& b, ReadbackData& d) {
                    d.src = b.readTexture(*aoTex);
                    d.dst = b.writeBuffer(aoDst).token;
                },
                [](render::TransferContext& c, const ReadbackData& d) {
                    const rhi::BufferImageCopyRegion r{
                        0, 0, 0, rhi::ImageAspect::Color, 0, 0, 1, {0, 0, 0}, {kWidth, kHeight, 1}};
                    c.copyImageToBuffer(d.src, d.dst, std::span{&r, 1u});
                });

            REQUIRE(graph.compile().has_value());
        };

        // 1. Disabled trace: zero snapshots captured and baseline AO output recorded.
        render::BindingTraceSession trace{};
        graph.setBindingTrace(&trace);
        std::vector<std::uint8_t> aoDisabled(kPixels, 0u);
        {
            render::RgTexture dTex{}, nTex{};
            render::RgBuffer fBuf{};
            REQUIRE(device.beginFrame());
            buildGtaoGraph(dTex, nTex, fBuf);
            trace.setNextFrameContext(5u, 0u);
            auto sp = graph.executeAndSubmit(device, **command, cache);
            REQUIRE(sp.has_value());
            device.endFrame(*sp);
            REQUIRE(device.queues().wait(*sp).has_value());
            CHECK_FALSE(trace.latestSnapshot().has_value());
            REQUIRE(device.buffers().invalidate(aoRb).has_value());
            REQUIRE(device.buffers()
                        .read(aoRb, 0u, std::as_writable_bytes(std::span{aoDisabled}))
                        .has_value());
            graph.clear();
        }

        // 2. Enabled trace filtered to frame 7 / slot 1 / passes containing "Gtao":
        //    frame 6 must NOT capture.
        trace.setFilter(
            render::BindingTraceFilter{
                .enabled = true,
                .frameIndex = 7u,
                .frameSlot = 1u,
                .passNameFilter = "Gtao",
            });
        {
            render::RgTexture dTex{}, nTex{};
            render::RgBuffer fBuf{};
            REQUIRE(device.beginFrame());
            buildGtaoGraph(dTex, nTex, fBuf);
            trace.setNextFrameContext(6u, 1u);
            auto sp = graph.executeAndSubmit(device, **command, cache);
            REQUIRE(sp.has_value());
            device.endFrame(*sp);
            REQUIRE(device.queues().wait(*sp).has_value());
            CHECK_FALSE(trace.latestSnapshot().has_value());
            graph.clear();
        }

        // 3. Matching frame 7 / slot 1: capture & reverse-lookup GtaoMain.depthSlot ->
        // GBuffer.Depth.
        std::vector<std::uint8_t> aoTraced(kPixels, 0u);
        {
            render::RgTexture dTex{}, nTex{};
            render::RgBuffer fBuf{};
            REQUIRE(device.beginFrame());
            buildGtaoGraph(dTex, nTex, fBuf);
            trace.setNextFrameContext(7u, 1u);
            auto sp = graph.executeAndSubmit(device, **command, cache);
            REQUIRE(sp.has_value());
            device.endFrame(*sp);
            REQUIRE(device.queues().wait(*sp).has_value());

            REQUIRE(device.buffers().invalidate(aoRb).has_value());
            REQUIRE(device.buffers()
                        .read(aoRb, 0u, std::as_writable_bytes(std::span{aoTraced}))
                        .has_value());
            CHECK(aoTraced == aoDisabled);

            REQUIRE(trace.latestSnapshot().has_value());
            const auto& snap = *trace.latestSnapshot();
            CHECK(snap.frameIndex == 7u);
            CHECK(snap.frameSlot == 1u);
            CHECK(snap.commitState == render::BindingTraceCommitState::Submitted);
            CHECK(snap.submitPoint.value == sp->value);
            CHECK(snap.backend == device.binding().backend());

            const auto* gtaoMain = snap.findPass("GtaoMain");
            REQUIRE(gtaoMain != nullptr);
            CHECK(gtaoMain->shaderId == "render_gtao_mips.frag");
            CHECK(gtaoMain->variantLabel == "AR_GTAO_DEPTH_MIPS");
            CHECK(gtaoMain->commitState == render::BindingTraceCommitState::Submitted);
            REQUIRE(gtaoMain->pushConstantBytes.size() == sizeof(gpu::RenderGtaoPushParams));
            CHECK(gtaoMain->pushSummary.find("out=32x32") != std::string::npos);

            gpu::RenderGtaoPushParams capturedPush{};
            std::memcpy(&capturedPush, gtaoMain->pushConstantBytes.data(), sizeof(capturedPush));

            const auto* depthEntry = snap.findBinding("GtaoMain", "depthSlot");
            REQUIRE(depthEntry != nullptr);
            CHECK(depthEntry->resourceUsage == "Depth2D");
            CHECK(depthEntry->rgResourceName == "GBuffer.Depth");
            CHECK(depthEntry->rgResourceId == dTex.id);
            CHECK(depthEntry->rgVersion == dTex.version);
            CHECK(depthEntry->isTexture);
            CHECK(depthEntry->textureFormat == rhi::Format::D32Sfloat);
            CHECK(depthEntry->textureExtent.width == kWidth);
            CHECK(depthEntry->textureExtent.height == kHeight);
            CHECK(depthEntry->subresourceRange.baseMipLevel == 0u);
            CHECK(depthEntry->subresourceRange.levelCount == 1u);
            CHECK(depthEntry->physicalResourceRaw != 0u);
            CHECK(depthEntry->physicalViewRaw != 0u);
            CHECK(depthEntry->bindlessKind == rhi::BindlessKind::SampledImage);
            CHECK(depthEntry->cpuHandleGeneration != 0u);
            CHECK(depthEntry->shaderIndex == capturedPush.depthSlot);
            CHECK(capturedPush.smoothDepthLod == 1u);
            CHECK(gtaoMain->pushSummary.find("smoothLod=1") != std::string::npos);

            const auto* normalEntry = snap.findBinding("GtaoMain", "normalSlot");
            REQUIRE(normalEntry != nullptr);
            CHECK(normalEntry->resourceUsage == "Color2D");
            CHECK(normalEntry->rgResourceName == "GBuffer.Normal");
            CHECK(normalEntry->textureFormat == rhi::Format::Rgba16Float);
            CHECK(normalEntry->shaderIndex == capturedPush.normalSlot);

            const auto* frameEntry = snap.findBinding("GtaoMain", "frameSlot");
            REQUIRE(frameEntry != nullptr);
            CHECK(frameEntry->resourceUsage == "ReadBuffer");
            CHECK(frameEntry->rgResourceName == "FrameCamera");
            CHECK(frameEntry->isBuffer);
            CHECK(frameEntry->bindlessKind == rhi::BindlessKind::StorageBuffer);
            CHECK(frameEntry->bufferSize >= sizeof(gpu::FrameGpu));
            CHECK(frameEntry->shaderIndex == capturedPush.frameSlot);

            const auto* mipEntry = snap.findBinding("GtaoMain", "mipDepthSlot");
            REQUIRE(mipEntry != nullptr);
            CHECK(mipEntry->rgResourceName == "Gtao.ViewDepth");
            CHECK(mipEntry->textureFormat == rhi::Format::R32Float);
            CHECK(mipEntry->textureMipLevels >= 2u);
            CHECK(mipEntry->shaderIndex == capturedPush.mipDepthSlot);

            CHECK(snap.findPass("GtaoBlur") != nullptr);
            CHECK(snap.findPass("GtaoDepth.0") != nullptr);

            const std::string report = snap.formatReport();
            CHECK(report.find("GtaoMain") != std::string::npos);
            CHECK(report.find("depthSlot") != std::string::npos);
            CHECK(report.find("GBuffer.Depth") != std::string::npos);
            CHECK(report.find("Submitted") != std::string::npos);

            if (!heapBaseline.has_value()) {
                heapBaseline = CapturedSemantics{
                    .resourceName = depthEntry->rgResourceName,
                    .usage = depthEntry->resourceUsage,
                    .format = depthEntry->textureFormat,
                    .extent = depthEntry->textureExtent,
                    .kind = depthEntry->bindlessKind,
                    .shaderId = gtaoMain->shaderId,
                    .variantLabel = gtaoMain->variantLabel,
                    .aoPixels = aoTraced,
                };
            } else {
                // Heap 1.4 vs Set 1.3: resource semantics & pixels match; numeric shaderIndex is
                // backend-specific and intentionally NOT required to be identical.
                CHECK(depthEntry->rgResourceName == heapBaseline->resourceName);
                CHECK(depthEntry->resourceUsage == heapBaseline->usage);
                CHECK(depthEntry->textureFormat == heapBaseline->format);
                CHECK(depthEntry->textureExtent == heapBaseline->extent);
                CHECK(depthEntry->bindlessKind == heapBaseline->kind);
                CHECK(gtaoMain->shaderId == heapBaseline->shaderId);
                CHECK(gtaoMain->variantLabel == heapBaseline->variantLabel);
                REQUIRE(aoTraced.size() == heapBaseline->aoPixels.size());
                int maxDiff = 0;
                for (std::size_t i = 0u; i < aoTraced.size(); ++i) {
                    maxDiff =
                        (std::max)(maxDiff,
                                   std::abs(int(aoTraced[i]) - int(heapBaseline->aoPixels[i])));
                }
                CHECK(maxDiff <= 1);
            }
            graph.clear();
        }

        // 4. Aborted receipt transitions the captured frame snapshot to Aborted.
        trace.setFilter(
            render::BindingTraceFilter{
                .enabled = true,
                .frameIndex = 8u,
                .frameSlot = 0u,
                .passNameFilter = "GtaoMain",
            });
        {
            render::RgTexture dTex{}, nTex{};
            render::RgBuffer fBuf{};
            REQUIRE(device.beginFrame());
            buildGtaoGraph(dTex, nTex, fBuf);
            trace.setNextFrameContext(8u, 0u);
            REQUIRE((*command)->begin().has_value());
            auto receipt = graph.execute(device, **command, cache);
            REQUIRE(receipt.has_value());
            REQUIRE(trace.latestSnapshot().has_value());
            CHECK(trace.latestSnapshot()->commitState == render::BindingTraceCommitState::Recorded);
            receipt->abort(device);
            (*command)->discard();
            device.endFrame(rhi::SyncPoint{});
            CHECK(trace.latestSnapshot()->frameIndex == 8u);
            CHECK(trace.latestSnapshot()->commitState == render::BindingTraceCommitState::Aborted);
            graph.clear();
        }

        // 5. Conservative receipt retirement (destroyed without explicit commit/abort when
        //    lastSubmitted is valid) MUST report ConservativelyRetired, NEVER Submitted.
        trace.setFilter(
            render::BindingTraceFilter{
                .enabled = true,
                .frameIndex = 9u,
                .frameSlot = 0u,
                .passNameFilter = "GtaoMain",
            });
        {
            render::RgTexture dTex{}, nTex{};
            render::RgBuffer fBuf{};
            REQUIRE(device.beginFrame());
            buildGtaoGraph(dTex, nTex, fBuf);
            trace.setNextFrameContext(9u, 0u);
            REQUIRE((*command)->begin().has_value());
            {
                auto unclosedReceipt = graph.execute(device, **command, cache);
                REQUIRE(unclosedReceipt.has_value());
                REQUIRE(trace.latestSnapshot().has_value());
                CHECK(
                    trace.latestSnapshot()->commitState ==
                    render::BindingTraceCommitState::Recorded);
                // Intentionally leave scope without commit() or abort() -> conservative retirement.
            }
            (*command)->discard();
            device.endFrame(rhi::SyncPoint{});
            REQUIRE(trace.latestSnapshot().has_value());
            CHECK(trace.latestSnapshot()->frameIndex == 9u);
            CHECK(
                trace.latestSnapshot()->commitState ==
                render::BindingTraceCommitState::ConservativelyRetired);
            CHECK(
                trace.latestSnapshot()->formatReport().find("ConservativelyRetired") !=
                std::string::npos);
            graph.clear();
        }

        // 6. BindingTraceSession lifetime safety: destroying the session after execute() and
        //    before commit(), abort(), move, destruction, or switching to a new session never
        //    dereferences dangling state and never interferes with GPU submission/retirement.
        {
            // 6a. Destroy session before explicit submit + commit().
            auto ephemeral = std::make_unique<render::BindingTraceSession>();
            ephemeral->setFilter({.enabled = true, .frameIndex = 10u, .passNameFilter = "Gtao"});
            ephemeral->setNextFrameContext(10u, 0u);
            graph.setBindingTrace(ephemeral.get());
            {
                render::RgTexture dTex{}, nTex{};
                render::RgBuffer fBuf{};
                REQUIRE(device.beginFrame());
                buildGtaoGraph(dTex, nTex, fBuf);
                REQUIRE((*command)->begin().has_value());
                auto receipt = graph.execute(device, **command, cache);
                REQUIRE(receipt.has_value());
                ephemeral.reset(); // Destroy trace session while receipt is still live!
                CHECK_FALSE(graph.hasBindingTrace());
                auto sp = (*command)->submit();
                REQUIRE(sp.has_value());
                receipt->commit(device, *sp);
                device.endFrame(*sp);
                REQUIRE(device.queues().wait(*sp).has_value());
                graph.clear();
            }

            // 6b. Destroy session before abort().
            ephemeral = std::make_unique<render::BindingTraceSession>();
            ephemeral->setFilter({.enabled = true, .frameIndex = 11u, .passNameFilter = "Gtao"});
            ephemeral->setNextFrameContext(11u, 0u);
            graph.setBindingTrace(ephemeral.get());
            {
                render::RgTexture dTex{}, nTex{};
                render::RgBuffer fBuf{};
                REQUIRE(device.beginFrame());
                buildGtaoGraph(dTex, nTex, fBuf);
                REQUIRE((*command)->begin().has_value());
                auto receipt = graph.execute(device, **command, cache);
                REQUIRE(receipt.has_value());
                ephemeral.reset();
                receipt->abort(device);
                (*command)->discard();
                device.endFrame(rhi::SyncPoint{});
                graph.clear();
            }

            // 6c. Destroy session, move-construct & move-assign receipt, then destroy
            // conservatively.
            ephemeral = std::make_unique<render::BindingTraceSession>();
            ephemeral->setFilter({.enabled = true, .frameIndex = 12u, .passNameFilter = "Gtao"});
            ephemeral->setNextFrameContext(12u, 0u);
            graph.setBindingTrace(ephemeral.get());
            {
                render::RgTexture dTex{}, nTex{};
                render::RgBuffer fBuf{};
                REQUIRE(device.beginFrame());
                buildGtaoGraph(dTex, nTex, fBuf);
                REQUIRE((*command)->begin().has_value());
                auto receiptA = graph.execute(device, **command, cache);
                REQUIRE(receiptA.has_value());
                ephemeral.reset();
                render::RgExecutionReceipt movedCtor{std::move(*receiptA)};
                render::RgExecutionReceipt movedAssign{};
                movedAssign = std::move(movedCtor);
                // Let movedAssign destruct conservatively with dead session.
            }
            (*command)->discard();
            device.endFrame(rhi::SyncPoint{});
            graph.clear();

            // 6d. Switching RenderGraph to a new session while an older receipt is live keeps both
            //     sessions completely isolated.
            render::BindingTraceSession oldSession{};
            render::BindingTraceSession newSession{};
            oldSession.setFilter({.enabled = true, .frameIndex = 13u, .passNameFilter = "Gtao"});
            oldSession.setNextFrameContext(13u, 0u);
            newSession.setFilter({.enabled = true, .frameIndex = 14u, .passNameFilter = "Gtao"});
            newSession.setNextFrameContext(14u, 0u);
            graph.setBindingTrace(&oldSession);
            {
                render::RgTexture dTex{}, nTex{};
                render::RgBuffer fBuf{};
                REQUIRE(device.beginFrame());
                buildGtaoGraph(dTex, nTex, fBuf);
                REQUIRE((*command)->begin().has_value());
                auto oldReceipt = graph.execute(device, **command, cache);
                REQUIRE(oldReceipt.has_value());
                graph.setBindingTrace(&newSession);
                oldReceipt->abort(device);
                (*command)->discard();
                device.endFrame(rhi::SyncPoint{});
                REQUIRE(oldSession.latestSnapshot().has_value());
                CHECK(
                    oldSession.latestSnapshot()->commitState ==
                    render::BindingTraceCommitState::Aborted);
                CHECK_FALSE(newSession.latestSnapshot().has_value());
                graph.clear();
            }
        }

        // 7. Dynamic temporary strings (label/shaderId/variantLabel/debugAlias) survive deferred
        //    recording & BindingTrace capture, while BindingTraceEntry::fieldName preserves the
        //    stable Shader push member name (never overwritten by debugAlias).
        {
            render::FullscreenProgram<gpu::RenderFxaaPushParams> dynFxaa{};
            {
                std::string dynShader = "render_fxaa.frag";
                std::string dynLabel = "DynFxaaProg";
                std::string dynVariant = "DYN_FXAA_VAR";
                auto prepared = render::prepareFullscreenStages(
                    sharedCtx,
                    {dynFxaa.stage(
                        dynShader,
                        rhi::Format::Rgba8Unorm,
                        {.label = dynLabel, .variantLabel = dynVariant})});
                REQUIRE(prepared.has_value());
                dynShader.assign(dynShader.size(), 'X');
                dynLabel.assign(dynLabel.size(), 'Y');
                dynVariant.assign(dynVariant.size(), 'Z');
            }

            render::BindingTraceSession dynTrace{};
            dynTrace.setFilter({.enabled = true, .frameIndex = 15u});
            dynTrace.setNextFrameContext(15u, 0u);
            graph.setBindingTrace(&dynTrace);

            REQUIRE(device.beginFrame());
            arena.reset();
            graph.reset(arena);
            {
                render::RenderContext ctx(graph, "DynTraceEffect");
                auto src =
                    ctx.createTexture({"LdrInput", rhi::Format::Rgba8Unorm, {kWidth, kHeight}});
                auto dst =
                    ctx.createTexture({"LdrOutput", rhi::Format::Rgba8Unorm, {kWidth, kHeight}});
                // Ensure src is initialized via clear-like transfer or fullscreen overwrite
                struct SeedData {
                    render::RgTransferBuffer s;
                    render::RgTransferTexture d;
                };
                const auto seedBuf = graph.importBuffer(
                    "SeedBuf",
                    device.buffers(),
                    depthUp,
                    {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});
                render::RgTexture seededSrc = src.current().rg();
                graph.addTransferPass<SeedData>(
                    "SeedLdr",
                    [&](render::TransferPassBuilder& b, SeedData& d) {
                        d.s = b.readBuffer(seedBuf);
                        auto w = b.writeTexture(seededSrc);
                        d.d = w.token;
                        seededSrc = w.texture;
                    },
                    [](render::TransferContext& c, const SeedData& d) {
                        const rhi::BufferImageCopyRegion r{
                            0,
                            0,
                            0,
                            rhi::ImageAspect::Color,
                            0,
                            0,
                            1,
                            {0, 0, 0},
                            {kWidth, kHeight, 1}};
                        c.copyBufferToImage(d.s, d.d, std::span{&r, 1u});
                    });

                auto draw = ctx.fullscreen(dynFxaa);
                {
                    std::string tmpPass = "DynamicFxaaPass";
                    std::string tmpAlias = "ldrSourceAlias";
                    draw.label(tmpPass);
                    draw.bindTexture(
                        &gpu::RenderFxaaPushParams::sourceSlot,
                        ctx.texture(seededSrc),
                        std::nullopt,
                        tmpAlias);
                    draw.bindSampler(
                        &gpu::RenderFxaaPushParams::samplerSlot, shared.slots().linearClamp);
                    tmpPass.assign(tmpPass.size(), '#');
                    tmpAlias.assign(tmpAlias.size(), '$');
                }
                draw.drawTo(dst.overwrite());
                REQUIRE_FALSE(ctx.failed());

                // Also reset dynFxaa BEFORE execute() to prove deferred recording does not borrow
                // strings from FullscreenProgram.
                dynFxaa.reset();

                const auto dstRg = dst.current().rg();
                graph.addTransferPass<SeedData>(
                    "PinDynOut",
                    [&](render::TransferPassBuilder& b, SeedData& d) {
                        b.markSideEffect();
                        d.d = b.readTexture(dstRg);
                    },
                    [](render::TransferContext&, const SeedData&) {});
                REQUIRE(graph.compile().has_value());
            }

            auto sp = graph.executeAndSubmit(device, **command, cache);
            REQUIRE(sp.has_value());
            device.endFrame(*sp);
            REQUIRE(device.queues().wait(*sp).has_value());

            REQUIRE(dynTrace.latestSnapshot().has_value());
            const auto& dSnap = *dynTrace.latestSnapshot();
            const auto* fxaaPass = dSnap.findPass("DynamicFxaaPass");
            REQUIRE(fxaaPass != nullptr);
            CHECK(fxaaPass->shaderId == "render_fxaa.frag");
            CHECK(fxaaPass->variantLabel == "DYN_FXAA_VAR");
            // Stable Shader field name ("sourceSlot") is preserved even when debugAlias is set!
            const auto* srcEntry = fxaaPass->findBinding("sourceSlot");
            REQUIRE(srcEntry != nullptr);
            CHECK(srcEntry->fieldName == "sourceSlot");
            CHECK(srcEntry->debugAlias == "ldrSourceAlias");
            CHECK(srcEntry->rgResourceName == "LdrInput");
            const std::string dynReport = dSnap.formatReport();
            CHECK(dynReport.find(".sourceSlot (alias=\"ldrSourceAlias\")") != std::string::npos);
            graph.clear();
        }

        // 8. Geometry pass BindingTrace coverage: real GBufferPass captures instancesSlot,
        //    materialsSlot, frameSlot, and samplerSlot with stable Shader field names.
        {
            render::GBufferPass gbufferPass;
            REQUIRE(gbufferPass.prepare(sharedCtx).has_value());

            std::array<render::PackedStaticVertex, 3> verts{};
            verts[0].position = {-0.5F, -0.5F, -2.0F};
            verts[1].position = {0.5F, -0.5F, -2.0F};
            verts[2].position = {0.0F, 0.5F, -2.0F};
            for (auto& v : verts) {
                v.normal = {0.0F, 0.0F, 1.0F};
            }
            std::array<std::uint32_t, 3> indices{0u, 1u, 2u};
            gpu::InstanceGpu inst{};
            inst.modelMatrix = glm::mat4{1.0F};
            inst.materialIndex = 0u;
            inst.indexCount = 3u;
            gpu::MaterialGpu mat{};
            mat.baseColorFactor = {1.0F, 1.0F, 1.0F, 1.0F};
            const render::SceneDrawCommand drawCmd{3u, 1u, 0u, 0, 0u};

            const auto vb = makeBuf(
                sizeof(verts),
                rhi::BufferUsage::VertexBuffer | rhi::BufferUsage::TransferDst,
                rhi::MemoryDomain::CpuToGpu);
            const auto ib = makeBuf(
                sizeof(indices),
                rhi::BufferUsage::IndexBuffer | rhi::BufferUsage::TransferDst,
                rhi::MemoryDomain::CpuToGpu);
            const auto instBuf = makeBuf(
                sizeof(inst),
                rhi::BufferUsage::StorageBuffer | rhi::BufferUsage::TransferDst,
                rhi::MemoryDomain::CpuToGpu);
            const auto matBuf = makeBuf(
                sizeof(mat),
                rhi::BufferUsage::StorageBuffer | rhi::BufferUsage::TransferDst,
                rhi::MemoryDomain::CpuToGpu);
            REQUIRE(device.buffers().write(vb, 0u, std::as_bytes(std::span{verts})).has_value());
            REQUIRE(device.buffers().write(ib, 0u, std::as_bytes(std::span{indices})).has_value());
            REQUIRE(device.buffers()
                        .write(instBuf, 0u, std::as_bytes(std::span{&inst, 1u}))
                        .has_value());
            REQUIRE(
                device.buffers().write(matBuf, 0u, std::as_bytes(std::span{&mat, 1u})).has_value());

            render::BindingTraceSession geomTrace{};
            geomTrace.setFilter({.enabled = true, .frameIndex = 16u});
            geomTrace.setNextFrameContext(16u, 0u);
            graph.setBindingTrace(&geomTrace);

            REQUIRE(device.beginFrame());
            arena.reset();
            graph.reset(arena);
            render::SceneGeometryInputs geomIn{};
            geomIn.vertices = graph.importBuffer(
                "GeomVB",
                device.buffers(),
                vb,
                {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});
            geomIn.indices = graph.importBuffer(
                "GeomIB",
                device.buffers(),
                ib,
                {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});
            geomIn.instances = graph.importBuffer(
                "SceneInstances",
                device.buffers(),
                instBuf,
                {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});
            geomIn.materials = graph.importBuffer(
                "SceneMaterials",
                device.buffers(),
                matBuf,
                {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});
            geomIn.frame = graph.importBuffer(
                "FrameCamera",
                device.buffers(),
                frameBuf,
                {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});
            geomIn.materialTextures =
                graph.importBindlessGroup("MaterialTextures", device.images(), {});
            geomIn.vertexCount = 3u;
            geomIn.indexCount = 3u;
            geomIn.instanceCount = 1u;
            geomIn.materialCount = 1u;
            geomIn.directDraws = std::span{&drawCmd, 1u};

            auto gbOut = gbufferPass.addToGraph(graph, geomIn, {kWidth, kHeight});
            REQUIRE(gbOut.has_value());
            render::GtaoInput gtaoFromGb{};
            gtaoFromGb.surface =
                render::SurfaceInput::fromHandles(gbOut->depth, gbOut->normal, geomIn.frame);
            gtaoFromGb.settings.enabled = true;
            gtaoFromGb.settings.depthMips = false;
            gtaoFromGb.bindingEpoch = shared.slots().bindingEpoch;
            auto aoFromGb = gtaoPass.addToGraph(graph, gtaoFromGb);
            REQUIRE(aoFromGb.has_value());

            struct PinData {
                render::RgTransferTexture t;
            };
            graph.addTransferPass<PinData>(
                "PinGtao",
                [&](render::TransferPassBuilder& b, PinData& d) {
                    b.markSideEffect();
                    d.t = b.readTexture(*aoFromGb);
                },
                [](render::TransferContext&, const PinData&) {});
            REQUIRE(graph.compile().has_value());

            auto sp = graph.executeAndSubmit(device, **command, cache);
            REQUIRE(sp.has_value());
            device.endFrame(*sp);
            REQUIRE(device.queues().wait(*sp).has_value());

            REQUIRE(geomTrace.latestSnapshot().has_value());
            const auto& gSnap = *geomTrace.latestSnapshot();
            const auto* gbSnap = gSnap.findPass("GBuffer");
            REQUIRE(gbSnap != nullptr);
            CHECK(gbSnap->shaderId == "render_scene_gbuffer.frag");
            CHECK(gbSnap->variantLabel == "GBUFFER");
            const auto* instEntry = gbSnap->findBinding("instancesSlot");
            const auto* matEntry = gbSnap->findBinding("materialsSlot");
            const auto* frameEntry = gbSnap->findBinding("frameSlot");
            const auto* sampEntry = gbSnap->findBinding("samplerSlot");
            REQUIRE(instEntry != nullptr);
            REQUIRE(matEntry != nullptr);
            REQUIRE(frameEntry != nullptr);
            REQUIRE(sampEntry != nullptr);
            CHECK(instEntry->rgResourceName == "SceneInstances");
            CHECK(matEntry->rgResourceName == "SceneMaterials");
            CHECK(frameEntry->rgResourceName == "FrameCamera");
            CHECK(sampEntry->bindlessKind == rhi::BindlessKind::Sampler);

            // Real GBufferPass -> GtaoPass reverse lookup: depthSlot -> "GBuffer.Depth"!
            const auto* gtaoDepthEntry = gSnap.findBinding("GtaoMain", "depthSlot");
            REQUIRE(gtaoDepthEntry != nullptr);
            CHECK(gtaoDepthEntry->rgResourceName == "GBuffer.Depth");

            graph.clear();

            // 9. Mixed ShadowPass (same-frame SHADOW_OPAQUE + SHADOW_MASK): verify same-name pass
            //    disambiguation by variantLabel and 0-based occurrence index on both backends.
            render::ShadowPass shadowPass;
            REQUIRE(shadowPass.prepare(sharedCtx).has_value());

            const auto maskInstBuf = makeBuf(
                sizeof(inst),
                rhi::BufferUsage::StorageBuffer | rhi::BufferUsage::TransferDst,
                rhi::MemoryDomain::CpuToGpu);
            const auto maskMatBuf = makeBuf(
                sizeof(mat),
                rhi::BufferUsage::StorageBuffer | rhi::BufferUsage::TransferDst,
                rhi::MemoryDomain::CpuToGpu);
            REQUIRE(device.buffers()
                        .write(maskInstBuf, 0u, std::as_bytes(std::span{&inst, 1u}))
                        .has_value());
            REQUIRE(device.buffers()
                        .write(maskMatBuf, 0u, std::as_bytes(std::span{&mat, 1u}))
                        .has_value());

            render::BindingTraceSession shadowTrace{};
            shadowTrace.setFilter({.enabled = true, .frameIndex = 17u, .passNameFilter = "Shadow"});
            shadowTrace.setNextFrameContext(17u, 0u);
            graph.setBindingTrace(&shadowTrace);

            REQUIRE(device.beginFrame());
            arena.reset();
            graph.reset(arena);
            const auto shadowVb = graph.importBuffer(
                "ShadowVB",
                device.buffers(),
                vb,
                {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});
            const auto shadowIb = graph.importBuffer(
                "ShadowIB",
                device.buffers(),
                ib,
                {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});
            const auto opaqueInstRg = graph.importBuffer(
                "OpaqueShadowInstances",
                device.buffers(),
                instBuf,
                {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});
            const auto maskInstRg = graph.importBuffer(
                "MaskShadowInstances",
                device.buffers(),
                maskInstBuf,
                {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});
            const auto maskMatRg = graph.importBuffer(
                "MaskShadowMaterials",
                device.buffers(),
                maskMatBuf,
                {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});
            const auto shadowMatGroup =
                graph.importBindlessGroup("ShadowMatTextures", device.images(), {});

            render::SceneGeometryInputs opaqueCasters{};
            opaqueCasters.vertices = shadowVb;
            opaqueCasters.indices = shadowIb;
            opaqueCasters.instances = opaqueInstRg;
            opaqueCasters.vertexCount = 3u;
            opaqueCasters.indexCount = 3u;
            opaqueCasters.instanceCount = 1u;
            opaqueCasters.directDraws = std::span{&drawCmd, 1u};

            render::SceneGeometryInputs maskCasters{};
            maskCasters.vertices = shadowVb;
            maskCasters.indices = shadowIb;
            maskCasters.instances = maskInstRg;
            maskCasters.materials = maskMatRg;
            maskCasters.materialTextures = shadowMatGroup;
            maskCasters.vertexCount = 3u;
            maskCasters.indexCount = 3u;
            maskCasters.instanceCount = 1u;
            maskCasters.materialCount = 1u;
            maskCasters.directDraws = std::span{&drawCmd, 1u};

            render::DirectionalShadowView shadowView{};
            shadowView.resolution = render::kMinShadowResolution;
            shadowView.lightViewProj = {
                1.0F,
                0.0F,
                0.0F,
                0.0F,
                0.0F,
                1.0F,
                0.0F,
                0.0F,
                0.0F,
                0.0F,
                1.0F,
                0.0F,
                0.0F,
                0.0F,
                0.0F,
                1.0F};

            auto shadowDepth = shadowPass.addToGraph(graph, opaqueCasters, shadowView, maskCasters);
            REQUIRE(shadowDepth.has_value());
            graph.addTransferPass<PinData>(
                "PinShadow",
                [&](render::TransferPassBuilder& b, PinData& d) {
                    b.markSideEffect();
                    d.t = b.readTexture(
                        *shadowDepth, render::RgSubresourceRange::all(rhi::ImageAspect::Depth));
                },
                [](render::TransferContext&, const PinData&) {});
            REQUIRE(graph.compile().has_value());

            auto shadowSp = graph.executeAndSubmit(device, **command, cache);
            REQUIRE(shadowSp.has_value());
            device.endFrame(*shadowSp);
            REQUIRE(device.queues().wait(*shadowSp).has_value());

            REQUIRE(shadowTrace.latestSnapshot().has_value());
            const auto& sSnap = *shadowTrace.latestSnapshot();
            CHECK(sSnap.countPasses("Shadow") == 2u);
            const auto* opaquePass = sSnap.findPassByVariant("Shadow", "SHADOW_OPAQUE");
            const auto* maskPass = sSnap.findPassByVariant("Shadow", "SHADOW_MASK");
            REQUIRE(opaquePass != nullptr);
            REQUIRE(maskPass != nullptr);
            CHECK(sSnap.findPassAt("Shadow", 0u) == opaquePass);
            CHECK(sSnap.findPassAt("Shadow", 1u) == maskPass);
            CHECK(sSnap.findPassAt("Shadow", 2u) == nullptr);
            CHECK(sSnap.findPassByVariant("Shadow", "UNKNOWN") == nullptr);

            const auto* opaqueInstEntry =
                sSnap.findBindingByVariant("Shadow", "SHADOW_OPAQUE", "instancesSlot");
            REQUIRE(opaqueInstEntry != nullptr);
            CHECK(opaqueInstEntry->rgResourceName == "OpaqueShadowInstances");
            CHECK(
                sSnap.findBindingByVariant("Shadow", "SHADOW_OPAQUE", "materialsSlot") == nullptr);

            const auto* maskInstEntry =
                sSnap.findBindingByVariant("Shadow", "SHADOW_MASK", "instancesSlot");
            const auto* maskMatEntry =
                sSnap.findBindingByVariant("Shadow", "SHADOW_MASK", "materialsSlot");
            const auto* maskMatByIdx = sSnap.findBindingAt("Shadow", 1u, "materialsSlot");
            const auto* maskSampEntry =
                sSnap.findBindingByVariant("Shadow", "SHADOW_MASK", "samplerSlot");
            REQUIRE(maskInstEntry != nullptr);
            REQUIRE(maskMatEntry != nullptr);
            REQUIRE(maskMatByIdx != nullptr);
            REQUIRE(maskSampEntry != nullptr);
            CHECK(maskInstEntry->rgResourceName == "MaskShadowInstances");
            CHECK(maskMatEntry->rgResourceName == "MaskShadowMaterials");
            CHECK(maskMatByIdx == maskMatEntry);
            CHECK(maskSampEntry->bindlessKind == rhi::BindlessKind::Sampler);

            graph.clear();
            shadowPass.release(device.binding());
            gbufferPass.release(device.binding());
            for (auto b : {vb, ib, instBuf, matBuf, maskInstBuf, maskMatBuf}) {
                REQUIRE(device.buffers().destroy(b).has_value());
            }
        }

        graph.setBindingTrace(nullptr);
        cache.clear(device.binding());
        gtaoPass.release();
        shared.release(device.binding());
        for (auto b : {frameBuf, depthUp, normUp, aoRb}) {
            REQUIRE(device.buffers().destroy(b).has_value());
        }
        command->reset();
        harness.closeAndVerifyClean();
    }
}

TEST_CASE(
    "GTAO Compute single-dispatch depth pyramid matches CPU reference, Raster parity, "
    "real dispatch count, BindingTrace, and Set/Heap parity across odd extents",
    "[render-gtao-parity]") {
    constexpr float kRadiusMeters = 4.0F / 3.0F;
    constexpr float kFalloff = 0.5F;

    auto cpuReferencePyramid = [](std::uint32_t fullW,
                                  std::uint32_t fullH,
                                  const std::vector<float>& reverseZDepth,
                                  const glm::mat4& viewInvViewProj,
                                  float radiusMeters,
                                  float falloff) -> std::vector<std::vector<float>> {
        const std::uint32_t levels = render::mipChainLevels({fullW, fullH}, 5u);
        std::vector<std::vector<float>> mips(levels);
        mips[0].resize(std::size_t{fullW} * std::size_t{fullH}, 0.0F);
        for (std::uint32_t y = 0u; y < fullH; ++y) {
            for (std::uint32_t x = 0u; x < fullW; ++x) {
                const float d = reverseZDepth[std::size_t{y} * fullW + x];
                if (d <= 0.0F) {
                    mips[0][std::size_t{y} * fullW + x] = 0.0F;
                    continue;
                }
                const float u = (static_cast<float>(x) + 0.5F) / static_cast<float>(fullW);
                const float v = (static_cast<float>(y) + 0.5F) / static_cast<float>(fullH);
                const glm::vec4 clip(u * 2.0F - 1.0F, 1.0F - v * 2.0F, d, 1.0F);
                const glm::vec4 viewPos = viewInvViewProj * clip;
                if (std::fabs(viewPos.w) <= 1e-6F) {
                    mips[0][std::size_t{y} * fullW + x] = 0.0F;
                } else {
                    const float z = -(viewPos.z / viewPos.w);
                    mips[0][std::size_t{y} * fullW + x] = z > 0.0F ? z : 0.0F;
                }
            }
        }
        const float radius = (std::max)(0.75F * radiusMeters, 1e-5F);
        const float fade = radius * (1.0F - (std::min)(falloff, 0.99F));
        for (std::uint32_t k = 1u; k < levels; ++k) {
            const std::uint32_t srcW = (std::max)(fullW >> (k - 1u), 1u);
            const std::uint32_t srcH = (std::max)(fullH >> (k - 1u), 1u);
            const std::uint32_t dstW = (std::max)(fullW >> k, 1u);
            const std::uint32_t dstH = (std::max)(fullH >> k, 1u);
            mips[k].resize(std::size_t{dstW} * std::size_t{dstH}, 0.0F);
            for (std::uint32_t y = 0u; y < dstH; ++y) {
                const std::uint32_t y0 = (y * srcH) / dstH;
                const std::uint32_t y1 = ((y + 1u) * srcH) / dstH;
                for (std::uint32_t x = 0u; x < dstW; ++x) {
                    const std::uint32_t x0 = (x * srcW) / dstW;
                    const std::uint32_t x1 = ((x + 1u) * srcW) / dstW;
                    std::array<float, 9> taps{};
                    std::size_t count = 0u;
                    float farthest = 0.0F;
                    for (std::uint32_t sy = y0; sy < y1; ++sy) {
                        for (std::uint32_t sx = x0; sx < x1; ++sx) {
                            const float z = mips[k - 1u][std::size_t{sy} * srcW + sx];
                            if (z > 0.0F) {
                                taps[count++] = z;
                                farthest = (std::max)(farthest, z);
                            }
                        }
                    }
                    float sum = 0.0F;
                    float weights = 0.0F;
                    for (std::size_t i = 0u; i < count; ++i) {
                        const float w =
                            std::clamp((radius - (farthest - taps[i])) / fade, 0.0F, 1.0F);
                        sum += w * taps[i];
                        weights += w;
                    }
                    mips[k][std::size_t{y} * dstW + x] = sum / (std::max)(weights, 1.0F);
                }
            }
        }
        return mips;
    };

    enum class DepthPattern : std::uint8_t {
        AllSky,
        Constant,
        TrailingOutlier,
        DepthStep,
        CrossGroupThinBar,
        TiltedSlope,
    };

    struct CaseSpec {
        rhi::Extent2D extent{};
        DepthPattern pattern = DepthPattern::Constant;
    };

    const std::vector<CaseSpec> cases{
        {{1u, 1u}, DepthPattern::Constant},
        {{1u, 7u}, DepthPattern::TrailingOutlier},
        {{7u, 1u}, DepthPattern::TrailingOutlier},
        {{17u, 9u}, DepthPattern::AllSky},
        {{17u, 9u}, DepthPattern::TrailingOutlier},
        {{31u, 31u}, DepthPattern::DepthStep},
        {{32u, 32u}, DepthPattern::CrossGroupThinBar},
        {{33u, 17u}, DepthPattern::TiltedSlope},
        {{65u, 37u}, DepthPattern::CrossGroupThinBar},
        {{64u, 1080u}, DepthPattern::DepthStep},
    };

    std::vector<std::vector<float>> heapComputeSaved(cases.size());

    for (auto backend :
         {rhi::BindingBackendPreference::Auto, rhi::BindingBackendPreference::DescriptorSet13}) {
        auto harness = RgGpuHarness::open(
            backend == rhi::BindingBackendPreference::Auto ? "ao-depth-compute-heap"
                                                           : "ao-depth-compute-set",
            backend);
        auto& device = *harness.device;
        render::PassPrepareContext prep(device);
        REQUIRE(prep.shaders().loadManifest(fs::path(AR_TEST_SHADER_DIR)));

        render::GtaoDepthPass pass;
        REQUIRE(pass.prepare(prep));
        REQUIRE(pass.computeSupport().supported);

        auto cmd = device.createCommandContext();
        REQUIRE(cmd);

        auto camera = device.buffers().create(
            {sizeof(gpu::FrameGpu), rhi::BufferUsage::StorageBuffer, rhi::MemoryDomain::CpuToGpu});
        REQUIRE(camera);

        core::FrameLinearArena arena(256u * 1024u, core::MemoryTag::RenderWorld);
        render::RenderGraph graph;
        render::TransientBindingCache cache;

        for (std::size_t caseIdx = 0u; caseIdx < cases.size(); ++caseIdx) {
            const auto [extent, pattern] = cases[caseIdx];
            const std::uint32_t w = extent.width;
            const std::uint32_t h = extent.height;
            const std::uint32_t levels = render::mipChainLevels(extent, 5u);
            CAPTURE(caseIdx, w, h, levels);

            gpu::FrameGpu frame{};
            frame.view = glm::mat4(1.0F);
            frame.proj = ar::core::perspectiveReverseZ(
                1.0F, static_cast<float>(w) / static_cast<float>(h), 0.1F, 100.0F);
            frame.viewProj = frame.proj * frame.view;
            frame.invViewProj = glm::inverse(frame.viewProj);
            REQUIRE(device.buffers().write(*camera, 0, std::as_bytes(std::span{&frame, 1u})));

            auto project = [&](float zPos) -> float {
                const glm::vec4 clip = frame.proj * glm::vec4(0.0F, 0.0F, -zPos, 1.0F);
                return clip.z / clip.w;
            };

            std::vector<float> depth(std::size_t{w} * std::size_t{h}, 0.0F);
            switch (pattern) {
            case DepthPattern::AllSky:
                break;
            case DepthPattern::Constant:
                std::fill(depth.begin(), depth.end(), project(4.0F));
                break;
            case DepthPattern::TrailingOutlier:
                depth.back() = project(4.0F);
                if (depth.size() > 1u) {
                    depth[depth.size() - 2u] = project(1.0F);
                }
                break;
            case DepthPattern::DepthStep:
                for (std::uint32_t y = 0u; y < h; ++y) {
                    for (std::uint32_t x = 0u; x < w; ++x) {
                        const float z = (x < w / 2u) ? 1.2F : 6.0F;
                        depth[std::size_t{y} * w + x] = project(z);
                    }
                }
                break;
            case DepthPattern::CrossGroupThinBar:
                for (std::uint32_t y = 0u; y < h; ++y) {
                    for (std::uint32_t x = 0u; x < w; ++x) {
                        const bool bar =
                            (x == 15u || x == 16u || x == 31u || x == 32u || y == 15u || y == 16u);
                        depth[std::size_t{y} * w + x] = project(bar ? 2.0F : 7.5F);
                    }
                }
                break;
            case DepthPattern::TiltedSlope:
                for (std::uint32_t y = 0u; y < h; ++y) {
                    for (std::uint32_t x = 0u; x < w; ++x) {
                        const float fx =
                            static_cast<float>(x) / static_cast<float>((std::max)(w, 1u));
                        const float fy =
                            static_cast<float>(y) / static_cast<float>((std::max)(h, 1u));
                        depth[std::size_t{y} * w + x] = project(1.5F + 4.0F * fx + 2.0F * fy);
                    }
                }
                break;
            }

            std::size_t totalTexels = 0u;
            std::array<rhi::BufferImageCopyRegion, 5> regions{};
            std::array<std::size_t, 5> mipOffsets{};
            for (std::uint32_t m = 0u; m < levels; ++m) {
                const std::uint32_t mw = (std::max)(w >> m, 1u);
                const std::uint32_t mh = (std::max)(h >> m, 1u);
                mipOffsets[m] = totalTexels;
                regions[m] = {
                    totalTexels * sizeof(float),
                    0u,
                    0u,
                    rhi::ImageAspect::Color,
                    m,
                    0u,
                    1u,
                    {0, 0, 0},
                    {mw, mh, 1u}};
                totalTexels += std::size_t{mw} * std::size_t{mh};
            }

            const std::size_t uploadBytes = depth.size() * sizeof(float);
            const std::size_t readbackBytes = totalTexels * sizeof(float);
            auto upload = device.buffers().create(
                {uploadBytes, rhi::BufferUsage::TransferSrc, rhi::MemoryDomain::CpuToGpu});
            auto readback = device.buffers().create(
                {readbackBytes, rhi::BufferUsage::TransferDst, rhi::MemoryDomain::GpuToCpu});
            REQUIRE(upload);
            REQUIRE(readback);
            REQUIRE(device.buffers().write(*upload, 0, std::as_bytes(std::span{depth})));

            auto runDepthBackend = [&](render::GtaoDepthBackend depthBackend,
                                       render::BindingTraceSession* trace) -> std::vector<float> {
                graph.setBindingTrace(trace);
                REQUIRE(device.beginFrame());
                arena.reset();
                graph.reset(arena);

                auto desc = makeColor2D(w, h);
                desc.format = rhi::Format::D32Sfloat;
                auto input = graph.createTexture("Depth", desc);
                const render::RgBufferSyncState host{
                    rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite};
                auto src = graph.importBuffer("DepthUpload", device.buffers(), *upload, host);
                auto viewBuf = graph.importBuffer("Camera", device.buffers(), *camera, host);

                struct Copy {
                    render::RgTransferTexture image;
                    render::RgTransferBuffer buffer;
                };
                graph.addTransferPass<Copy>(
                    "UploadDepth",
                    [&](render::TransferPassBuilder& b, Copy& d) {
                        auto out = b.writeTexture(
                            input, render::RgSubresourceRange::all(rhi::ImageAspect::Depth));
                        d.image = out.token;
                        input = out.texture;
                        d.buffer = b.readBuffer(src);
                    },
                    [w, h](render::TransferContext& c, const Copy& d) {
                        const rhi::BufferImageCopyRegion r{
                            0u, 0u, 0u, rhi::ImageAspect::Depth, 0u, 0u, 1u, {0, 0, 0}, {w, h, 1u}};
                        c.copyBufferToImage(d.buffer, d.image, std::span{&r, 1u});
                    });

                auto chain =
                    pass.addToGraph(graph, input, viewBuf, kRadiusMeters, kFalloff, depthBackend);
                REQUIRE(chain.has_value());
                REQUIRE(chain->levels == levels);

                auto dst = graph.importBuffer(
                    "Readback",
                    device.buffers(),
                    *readback,
                    {},
                    render::RgBufferSyncState{
                        rhi::PipelineStage::Host, rhi::AccessFlags::HostRead});
                graph.addTransferPass<Copy>(
                    "ReadDepthMips",
                    [&](render::TransferPassBuilder& b, Copy& d) {
                        d.image = b.readTexture(
                            chain->viewDepth.rg(),
                            render::RgSubresourceRange::mipRange(0u, levels, 0u, 1u));
                        d.buffer = b.writeBuffer(dst).token;
                    },
                    [regions, levels](render::TransferContext& c, const Copy& d) {
                        c.copyImageToBuffer(d.image, d.buffer, std::span{regions}.first(levels));
                    });

                auto compiled = graph.compile();
                REQUIRE(compiled.has_value());
                if (depthBackend == render::GtaoDepthBackend::Compute) {
                    // UploadDepth + 1 GtaoDepthCompute + ReadDepthMips = 3 passes.
                    CHECK(compiled->alivePasses == 3u);
                } else {
                    // UploadDepth + L GtaoDepth.<mip> + ReadDepthMips = L + 2 passes.
                    CHECK(compiled->alivePasses == levels + 2u);
                }

                auto sp = graph.executeAndSubmit(device, **cmd, cache);
                REQUIRE(sp.has_value());
                CHECK(
                    (*cmd)->recordedDispatchCount() ==
                    (depthBackend == render::GtaoDepthBackend::Compute ? 1u : 0u));
                device.endFrame(*sp);
                REQUIRE(device.queues().wait(*sp).has_value());
                REQUIRE(device.buffers().invalidate(*readback).has_value());

                std::vector<float> out(totalTexels, 0.0F);
                REQUIRE(device.buffers()
                            .read(*readback, 0u, std::as_writable_bytes(std::span{out}))
                            .has_value());
                graph.clear();
                cache.clear(device.binding());
                graph.setBindingTrace(nullptr);
                return out;
            };

            const auto rasterOut = runDepthBackend(render::GtaoDepthBackend::Raster, nullptr);

            render::BindingTraceSession trace{};
            const bool captureTrace = (extent.width == 33u && extent.height == 17u);
            if (captureTrace) {
                trace.setFilter({.enabled = true, .frameIndex = 100u});
                trace.setNextFrameContext(100u, 0u);
            }
            const auto computeOut =
                runDepthBackend(render::GtaoDepthBackend::Compute, captureTrace ? &trace : nullptr);

            if (captureTrace) {
                REQUIRE(trace.latestSnapshot().has_value());
                const auto& snap = *trace.latestSnapshot();
                const auto* passSnap = snap.findPass("GtaoDepthCompute");
                REQUIRE(passSnap != nullptr);
                CHECK(passSnap->shaderId == "render_gtao_depth.comp");
                REQUIRE(passSnap->findBinding("depthSlot") != nullptr);
                REQUIRE(passSnap->findBinding("frameSlot") != nullptr);
                constexpr std::array<std::string_view, 5> kOutNames{
                    "outMip0Slot", "outMip1Slot", "outMip2Slot", "outMip3Slot", "outMip4Slot"};
                std::array<std::uint32_t, 5> seenSlots{};
                for (std::uint32_t m = 0u; m < levels; ++m) {
                    const auto* entry = passSnap->findBinding(kOutNames[m]);
                    REQUIRE(entry != nullptr);
                    CHECK(entry->bindlessKind == rhi::BindlessKind::StorageImage);
                    CHECK(entry->subresourceRange.baseMipLevel == m);
                    CHECK(entry->subresourceRange.levelCount == 1u);
                    CHECK(entry->shaderIndex != rhi::kBindlessDefaultSlot);
                    for (std::uint32_t prev = 0u; prev < m; ++prev) {
                        CHECK(entry->shaderIndex != seenSlots[prev]);
                    }
                    seenSlots[m] = entry->shaderIndex;
                }
            }

            const auto cpuRef = cpuReferencePyramid(
                w, h, depth, frame.view * frame.invViewProj, kRadiusMeters, kFalloff);
            float maxCpuErr = 0.0F;
            float maxRasterErr = 0.0F;
            std::uint32_t worstLevel = 0u;
            std::uint32_t worstX = 0u;
            std::uint32_t worstY = 0u;
            for (std::uint32_t m = 0u; m < levels; ++m) {
                const std::uint32_t mw = (std::max)(w >> m, 1u);
                const std::uint32_t mh = (std::max)(h >> m, 1u);
                for (std::uint32_t y = 0u; y < mh; ++y) {
                    for (std::uint32_t x = 0u; x < mw; ++x) {
                        const std::size_t localIdx = std::size_t{y} * mw + x;
                        const std::size_t flatIdx = mipOffsets[m] + localIdx;
                        const float cVal = computeOut[flatIdx];
                        const float rVal = rasterOut[flatIdx];
                        const float refVal = cpuRef[m][localIdx];
                        REQUIRE(std::isfinite(cVal));
                        if (pattern == DepthPattern::AllSky) {
                            CHECK(cVal == 0.0F);
                        }
                        const float cpuErr = std::fabs(cVal - refVal);
                        const float rasErr = std::fabs(cVal - rVal);
                        if (cpuErr > maxCpuErr) {
                            maxCpuErr = cpuErr;
                            worstLevel = m;
                            worstX = x;
                            worstY = y;
                        }
                        maxRasterErr = (std::max)(maxRasterErr, rasErr);
                    }
                }
            }
            INFO(
                "extent=" << w << "x" << h << " worst=(L" << worstLevel << "," << worstX << ","
                          << worstY << ") maxCpuErr=" << maxCpuErr
                          << " maxRasterErr=" << maxRasterErr);
            CHECK(maxCpuErr < 1e-3F);
            CHECK(maxRasterErr < 1e-3F);

            if (heapComputeSaved[caseIdx].empty()) {
                heapComputeSaved[caseIdx] = computeOut;
            } else {
                REQUIRE(heapComputeSaved[caseIdx].size() == computeOut.size());
                float maxBackendErr = 0.0F;
                for (std::size_t i = 0u; i < computeOut.size(); ++i) {
                    maxBackendErr =
                        (std::max)(maxBackendErr,
                                   std::fabs(computeOut[i] - heapComputeSaved[caseIdx][i]));
                }
                CAPTURE(maxBackendErr);
                CHECK(maxBackendErr < 1e-3F);
            }

            REQUIRE(device.buffers().destroy(*upload).has_value());
            REQUIRE(device.buffers().destroy(*readback).has_value());
        }

        pass.release();
        REQUIRE(device.buffers().destroy(*camera).has_value());
        cmd->reset();
        harness.closeAndVerifyClean();
    }
}

TEST_CASE(
    "GtaoPass AO-01 thin-occluder heuristics reduce thin-bar halo while preserving thick-corner "
    "occlusion, and maxScreenRadiusPx scales close-up search reach",
    "[render-gtao-parity]") {
    std::vector<std::uint8_t> heapThinBaseline{};
    std::vector<std::uint8_t> heapThinFlower{};
    std::vector<std::uint8_t> heapThinXe{};
    std::vector<std::uint8_t> heapRad256{};

    for (auto backend :
         {rhi::BindingBackendPreference::Auto, rhi::BindingBackendPreference::DescriptorSet13}) {
        auto harness = RgGpuHarness::open(
            backend == rhi::BindingBackendPreference::Auto ? "gtao-ao01-heap" : "gtao-ao01-set",
            backend);
        auto& device = *harness.device;
        render::PassPrepareContext baseCtx(device);
        REQUIRE(baseCtx.shaders().loadManifest(fs::path(AR_TEST_SHADER_DIR)).has_value());

        render::SharedSamplers shared;
        REQUIRE(shared.prepare(baseCtx).has_value());
        render::PassPrepareContext sharedCtx = baseCtx.withSharedSamplers(shared.slots());

        render::GtaoPass gtaoPass;
        REQUIRE(gtaoPass.prepare(sharedCtx).has_value());

        core::FrameLinearArena arena(256u * 1024u, core::MemoryTag::RenderWorld);
        render::RenderGraph graph;
        render::TransientBindingCache cache;
        auto cmd = device.createCommandContext();
        REQUIRE(cmd);

        auto packF16 = [](float v) -> std::uint16_t {
            std::uint32_t bits = 0u;
            std::memcpy(&bits, &v, sizeof(bits));
            const std::uint32_t sign = (bits >> 16u) & 0x8000u;
            const std::int32_t exp = static_cast<std::int32_t>((bits >> 23u) & 0xFFu) - 127 + 15;
            const std::uint32_t mant = bits & 0x7FFFFFu;
            if (exp <= 0) {
                return static_cast<std::uint16_t>(sign);
            }
            if (exp >= 31) {
                return static_cast<std::uint16_t>(sign | 0x7C00u);
            }
            return static_cast<std::uint16_t>(
                sign | (static_cast<std::uint32_t>(exp) << 10u) | (mant >> 13u));
        };

        auto runEval = [&](std::uint32_t width,
                           std::uint32_t height,
                           const std::vector<float>& depthData,
                           const std::vector<std::uint16_t>& normalHalf,
                           const render::GtaoSettings& settings) -> std::vector<std::uint8_t> {
            const float nearPlane = 0.1F;
            const float farPlane = 100.0F;
            const float aspect = static_cast<float>(width) / static_cast<float>(height);
            const glm::mat4 view{1.0F};
            const glm::mat4 proj =
                ar::core::perspectiveReverseZ(1.04719755F, aspect, nearPlane, farPlane);
            gpu::FrameGpu frame{};
            frame.view = view;
            frame.proj = proj;
            frame.viewProj = proj * view;
            frame.invViewProj = glm::inverse(frame.viewProj);
            frame.viewportAndInvExtent = {
                static_cast<float>(width),
                static_cast<float>(height),
                1.0F / static_cast<float>(width),
                1.0F / static_cast<float>(height)};
            frame.nearFarAndFlags = {nearPlane, farPlane, 1.0F, 0.0F};

            auto makeBuf = [&](std::size_t bytes, rhi::BufferUsage usage, rhi::MemoryDomain dom) {
                auto b = device.buffers().create({bytes, usage, dom});
                REQUIRE(b.has_value());
                return *b;
            };
            const std::size_t depthBytes = depthData.size() * sizeof(float);
            const std::size_t normalBytes = normalHalf.size() * sizeof(std::uint16_t);
            const std::size_t outBytes = std::size_t{width} * std::size_t{height};
            const auto cameraBuf = makeBuf(
                sizeof(gpu::FrameGpu),
                rhi::BufferUsage::StorageBuffer | rhi::BufferUsage::UniformBuffer |
                    rhi::BufferUsage::TransferDst,
                rhi::MemoryDomain::CpuToGpu);
            const auto depthUpload =
                makeBuf(depthBytes, rhi::BufferUsage::TransferSrc, rhi::MemoryDomain::CpuToGpu);
            const auto normalUpload =
                makeBuf(normalBytes, rhi::BufferUsage::TransferSrc, rhi::MemoryDomain::CpuToGpu);
            const auto readback =
                makeBuf(outBytes, rhi::BufferUsage::TransferDst, rhi::MemoryDomain::GpuToCpu);

            REQUIRE(device.buffers()
                        .write(cameraBuf, 0u, std::as_bytes(std::span{&frame, 1u}))
                        .has_value());
            REQUIRE(device.buffers()
                        .write(depthUpload, 0u, std::as_bytes(std::span{depthData}))
                        .has_value());
            REQUIRE(device.buffers()
                        .write(normalUpload, 0u, std::as_bytes(std::span{normalHalf}))
                        .has_value());

            REQUIRE(device.beginFrame());
            arena.reset();
            graph.reset(arena);
            const auto rgCamera = graph.importBuffer(
                "Frame",
                device.buffers(),
                cameraBuf,
                {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});
            render::RgTextureDesc depthDesc{};
            depthDesc.width = width;
            depthDesc.height = height;
            depthDesc.format = rhi::Format::D32Sfloat;
            render::RgTextureDesc normalDesc{};
            normalDesc.width = width;
            normalDesc.height = height;
            normalDesc.format = rhi::Format::Rgba16Float;
            auto rgDepth = graph.createTexture("Depth", depthDesc);
            auto rgNormal = graph.createTexture("Normal", normalDesc);
            const auto rgDepthUp = graph.importBuffer(
                "DepthUp",
                device.buffers(),
                depthUpload,
                {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});
            const auto rgNormalUp = graph.importBuffer(
                "NormalUp",
                device.buffers(),
                normalUpload,
                {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});
            const auto rgReadback = graph.importBuffer(
                "Readback",
                device.buffers(),
                readback,
                {},
                render::RgBufferSyncState{rhi::PipelineStage::Host, rhi::AccessFlags::HostRead});

            struct UploadData {
                render::RgTransferBuffer bDepth, bNorm;
                render::RgTransferTexture tDepth, tNorm;
            };
            graph.addTransferPass<UploadData>(
                "UploadInputs",
                [&](render::TransferPassBuilder& b, UploadData& d) {
                    d.bDepth = b.readBuffer(rgDepthUp);
                    d.bNorm = b.readBuffer(rgNormalUp);
                    auto wD = b.writeTexture(
                        rgDepth,
                        render::RgSubresourceRange{rhi::ImageAspect::Depth, 0u, 1u, 0u, 1u});
                    rgDepth = wD.texture;
                    d.tDepth = wD.token;
                    auto wN = b.writeTexture(rgNormal);
                    rgNormal = wN.texture;
                    d.tNorm = wN.token;
                },
                [width, height](render::TransferContext& tc, const UploadData& d) {
                    const rhi::BufferImageCopyRegion depthReg{
                        0u,
                        0u,
                        0u,
                        rhi::ImageAspect::Depth,
                        0u,
                        0u,
                        1u,
                        {0, 0, 0},
                        {width, height, 1u}};
                    const rhi::BufferImageCopyRegion colorReg{
                        0u,
                        0u,
                        0u,
                        rhi::ImageAspect::Color,
                        0u,
                        0u,
                        1u,
                        {0, 0, 0},
                        {width, height, 1u}};
                    tc.copyBufferToImage(d.bDepth, d.tDepth, std::span{&depthReg, 1u});
                    tc.copyBufferToImage(d.bNorm, d.tNorm, std::span{&colorReg, 1u});
                });

            render::GtaoInput in{};
            in.surface = render::SurfaceInput::fromHandles(rgDepth, rgNormal, rgCamera);
            in.settings = settings;
            in.bindingEpoch = shared.slots().bindingEpoch;
            auto aoTex = gtaoPass.addToGraph(graph, in);
            REQUIRE(aoTex.has_value());

            struct ReadbackData {
                render::RgTransferTexture tAo;
                render::RgTransferBuffer bAo;
            };
            graph.addTransferPass<ReadbackData>(
                "ReadbackAo",
                [&](render::TransferPassBuilder& b, ReadbackData& d) {
                    d.tAo = b.readTexture(*aoTex);
                    d.bAo = b.writeBuffer(rgReadback).token;
                },
                [width, height](render::TransferContext& tc, const ReadbackData& d) {
                    const rhi::BufferImageCopyRegion reg{
                        0u,
                        0u,
                        0u,
                        rhi::ImageAspect::Color,
                        0u,
                        0u,
                        1u,
                        {0, 0, 0},
                        {width, height, 1u}};
                    tc.copyImageToBuffer(d.tAo, d.bAo, std::span{&reg, 1u});
                });

            auto compiled = graph.compile();
            REQUIRE(compiled.has_value());
            auto sp = graph.executeAndSubmit(device, **cmd, cache);
            REQUIRE(sp.has_value());
            device.endFrame(*sp);
            REQUIRE(device.queues().wait(*sp).has_value());

            std::vector<std::uint8_t> out(outBytes, 0u);
            REQUIRE(device.buffers().invalidate(readback).has_value());
            REQUIRE(device.buffers()
                        .read(readback, 0u, std::as_writable_bytes(std::span{out}))
                        .has_value());

            REQUIRE(device.buffers().destroy(cameraBuf).has_value());
            REQUIRE(device.buffers().destroy(depthUpload).has_value());
            REQUIRE(device.buffers().destroy(normalUpload).has_value());
            REQUIRE(device.buffers().destroy(readback).has_value());
            return out;
        };

        // --- Fixture 1: Thin suspended bar vs continuous thick wall corner (128x64) ---
        {
            constexpr std::uint32_t kW = 128u;
            constexpr std::uint32_t kH = 64u;
            const glm::mat4 proj = ar::core::perspectiveReverseZ(
                1.04719755F, static_cast<float>(kW) / static_cast<float>(kH), 0.1F, 100.0F);
            auto depthOf = [&](float zView) -> float {
                const glm::vec4 c = proj * glm::vec4(0.0F, 0.0F, zView, 1.0F);
                return c.z / c.w;
            };

            std::vector<float> depth(std::size_t{kW} * kH, depthOf(-4.0F));
            std::vector<std::uint16_t> normal(std::size_t{kW} * kH * 4u, 0u);
            const std::uint16_t zeroH = packF16(0.0F);
            const std::uint16_t oneH = packF16(1.0F);
            for (std::uint32_t y = 0u; y < kH; ++y) {
                for (std::uint32_t x = 0u; x < kW; ++x) {
                    const std::size_t idx = std::size_t{y} * kW + x;
                    // Left half: thin suspended vertical bar (3 px wide) at z = -3.35 m in front of
                    // z = -4.0 m background wall (detached by 0.65 m inside radius 1.1 m).
                    if (x >= 28u && x <= 30u && y >= 6u && y <= 58u) {
                        depth[idx] = depthOf(-3.35F);
                    }
                    // Right half: continuous thick wall of the SAME height (z = -3.35 m) forming a
                    // real contact corner at x = 84..89 (steep continuous ramp from -4.0 to -3.35)
                    // followed by a solid thick wall across x = 90..127.
                    if (x >= 84u && x < 90u) {
                        const float t = static_cast<float>(x - 84u) / 6.0F;
                        depth[idx] = depthOf(-4.0F + 0.65F * t);
                    } else if (x >= 90u) {
                        depth[idx] = depthOf(-3.35F);
                    }
                    normal[idx * 4u + 0u] = zeroH;
                    normal[idx * 4u + 1u] = zeroH;
                    normal[idx * 4u + 2u] = oneH;
                    normal[idx * 4u + 3u] = zeroH;
                }
            }

            render::GtaoSettings base{};
            base.enabled = true;
            base.radiusMeters = 1.1F;
            base.strength = 1.0F;
            base.falloff = 0.5F;
            base.debugVisualize = true;
            base.debugRaw = true;
            base.thicknessMode = render::GtaoThicknessMode::None;
            base.thicknessHeuristic = 0.0F;
            base.maxScreenRadiusPx = 64u;

            const auto aoBase = runEval(kW, kH, depth, normal, base);

            // Disabled heuristic must be bit-identical to baseline.
            render::GtaoSettings zeroFlower = base;
            zeroFlower.thicknessMode = render::GtaoThicknessMode::FlowerDecay;
            zeroFlower.thicknessHeuristic = 0.0F;
            CHECK(runEval(kW, kH, depth, normal, zeroFlower) == aoBase);

            render::GtaoSettings zeroXe = base;
            zeroXe.thicknessMode = render::GtaoThicknessMode::XeGtaoCompensation;
            zeroXe.thicknessHeuristic = 0.0F;
            CHECK(runEval(kW, kH, depth, normal, zeroXe) == aoBase);

            render::GtaoSettings flower = base;
            flower.thicknessMode = render::GtaoThicknessMode::FlowerDecay;
            flower.thicknessHeuristic = 0.65F;
            const auto aoFlower = runEval(kW, kH, depth, normal, flower);

            render::GtaoSettings xe = base;
            xe.thicknessMode = render::GtaoThicknessMode::XeGtaoCompensation;
            xe.thicknessHeuristic = 0.70F;
            const auto aoXe = runEval(kW, kH, depth, normal, xe);

            auto avgRegion = [&](const std::vector<std::uint8_t>& img,
                                 std::uint32_t x0,
                                 std::uint32_t x1,
                                 std::uint32_t y0,
                                 std::uint32_t y1) -> double {
                double sum = 0.0;
                std::size_t cnt = 0u;
                for (std::uint32_t y = y0; y <= y1; ++y) {
                    for (std::uint32_t x = x0; x <= x1; ++x) {
                        sum += static_cast<double>(img[std::size_t{y} * kW + x]) / 255.0;
                        ++cnt;
                    }
                }
                return sum / static_cast<double>(cnt);
            };

            // Probe 1: Background halo immediately beside the thin suspended bar (x=33..37).
            const double barHaloBase = avgRegion(aoBase, 33u, 37u, 24u, 40u);
            const double barHaloFlower = avgRegion(aoFlower, 33u, 37u, 24u, 40u);
            const double barHaloXe = avgRegion(aoXe, 33u, 37u, 24u, 40u);

            // Probe 2: True contact corner beside the continuous thick wall (x=80..83).
            const double cornerBase = avgRegion(aoBase, 80u, 83u, 24u, 40u);
            const double cornerFlower = avgRegion(aoFlower, 80u, 83u, 24u, 40u);
            const double cornerXe = avgRegion(aoXe, 80u, 83u, 24u, 40u);

            INFO(
                "barHalo base=" << barHaloBase << " flower=" << barHaloFlower << " xe=" << barHaloXe
                                << " | corner base=" << cornerBase << " flower=" << cornerFlower
                                << " xe=" << cornerXe);
            // Baseline actually exhibits a dark halo beside the thin bar AND real corner occlusion.
            CHECK(barHaloBase < 0.88);
            CHECK(cornerBase < 0.85);
            // Both heuristics reduce the false dark halo behind the thin suspended bar.
            CHECK(barHaloFlower > barHaloBase + 0.04);
            CHECK(barHaloXe > barHaloBase + 0.06);
            // Flower preserves thick-corner occlusion without weakening it; XeGTAO reduces the
            // thin-bar halo substantially more than the thick-corner occlusion.
            CHECK(cornerFlower < 0.86);
            CHECK(cornerXe < 0.90);
            CHECK((barHaloFlower - barHaloBase) > (cornerFlower - cornerBase) * 2.0);
            CHECK((barHaloXe - barHaloBase) > (cornerXe - cornerBase) * 1.5);

            if (heapThinBaseline.empty()) {
                heapThinBaseline = aoBase;
                heapThinFlower = aoFlower;
                heapThinXe = aoXe;
            } else {
                CHECK(aoBase == heapThinBaseline);
                CHECK(aoFlower == heapThinFlower);
                CHECK(aoXe == heapThinXe);
            }
        }

        // --- Fixture 2: Independent maxScreenRadiusPx (64 vs 128 vs 256 px) on close-up wall ---
        {
            constexpr std::uint32_t kW = 256u;
            constexpr std::uint32_t kH = 256u;
            const glm::mat4 proj = ar::core::perspectiveReverseZ(
                1.04719755F, static_cast<float>(kW) / static_cast<float>(kH), 0.1F, 100.0F);
            auto depthOf = [&](float zView) -> float {
                const glm::vec4 c = proj * glm::vec4(0.0F, 0.0F, zView, 1.0F);
                return c.z / c.w;
            };

            std::vector<float> depth(std::size_t{kW} * kH, depthOf(-1.2F));
            std::vector<std::uint16_t> normal(std::size_t{kW} * kH * 4u, 0u);
            const std::uint16_t zeroH = packF16(0.0F);
            const std::uint16_t oneH = packF16(1.0F);
            // At 256x256, z=-1.2 m, radius=1.5 m: projScale=221.7, raw screenRadiusPx=277 px.
            // Place a step occluder at x<=116 (84 px left of probe x=200; within 128/256 but >64)
            // and a taller closer wall at x<=56 (144 px left of probe x=200; within 256 but >128).
            for (std::uint32_t y = 0u; y < kH; ++y) {
                for (std::uint32_t x = 0u; x < kW; ++x) {
                    const std::size_t idx = std::size_t{y} * kW + x;
                    if (x <= 56u) {
                        depth[idx] = depthOf(-0.35F);
                    } else if (x <= 116u) {
                        depth[idx] = depthOf(-0.80F);
                    }
                    normal[idx * 4u + 0u] = zeroH;
                    normal[idx * 4u + 1u] = zeroH;
                    normal[idx * 4u + 2u] = oneH;
                    normal[idx * 4u + 3u] = zeroH;
                }
            }

            render::GtaoSettings s{};
            s.enabled = true;
            s.radiusMeters = 1.5F;
            s.strength = 1.0F;
            s.falloff = 0.5F;
            s.debugVisualize = true;
            s.debugRaw = true;
            s.maxScreenRadiusPx = 64u;
            const auto ao64 = runEval(kW, kH, depth, normal, s);

            s.maxScreenRadiusPx = 128u;
            const auto ao128 = runEval(kW, kH, depth, normal, s);

            s.maxScreenRadiusPx = 256u;
            const auto ao256 = runEval(kW, kH, depth, normal, s);

            auto avgProbe = [&](const std::vector<std::uint8_t>& img,
                                std::uint32_t x0,
                                std::uint32_t x1) -> double {
                double sum = 0.0;
                std::size_t cnt = 0u;
                for (std::uint32_t y = 112u; y <= 144u; ++y) {
                    for (std::uint32_t x = x0; x <= x1; ++x) {
                        sum += static_cast<double>(img[std::size_t{y} * kW + x]) / 255.0;
                        ++cnt;
                    }
                }
                return sum / static_cast<double>(cnt);
            };

            const double p64 = avgProbe(ao64, 196u, 204u);
            const double p128 = avgProbe(ao128, 196u, 204u);
            const double p256 = avgProbe(ao256, 196u, 204u);
            INFO("close-up probe(196..204) ao64=" << p64 << " ao128=" << p128 << " ao256=" << p256);
            CHECK(p64 > 0.98);
            CHECK(p128 < p64 - 0.04);
            CHECK(p256 < p128 - 0.01);

            if (heapRad256.empty()) {
                heapRad256 = ao256;
            } else {
                CHECK(ao256 == heapRad256);
            }
        }

        gtaoPass.release();
        shared.release(device.binding());
        cmd->reset();
        harness.closeAndVerifyClean();
    }
}

TEST_CASE(
    "GtaoPass AO-02 Compute Evaluate matches Fragment Raw AO within 1/255 across odd extents, "
    "D32/Mips variants, BindingTrace, and Set/Heap backends",
    "[render-gtao-parity]") {
    constexpr std::array<rhi::Extent2D, 5> kExtents{{
        {1u, 1u},
        {1u, 7u},
        {17u, 9u},
        {65u, 37u},
        {64u, 64u},
    }};
    std::array<std::vector<std::uint8_t>, 5> heapComputeD32{};
    std::array<std::vector<std::uint8_t>, 5> heapComputeMips{};

    for (auto backend :
         {rhi::BindingBackendPreference::Auto, rhi::BindingBackendPreference::DescriptorSet13}) {
        auto harness = RgGpuHarness::open(
            backend == rhi::BindingBackendPreference::Auto ? "gtao-ao02-heap" : "gtao-ao02-set",
            backend);
        auto& device = *harness.device;
        render::PassPrepareContext baseCtx(device);
        REQUIRE(baseCtx.shaders().loadManifest(fs::path(AR_TEST_SHADER_DIR)).has_value());

        render::SharedSamplers shared;
        REQUIRE(shared.prepare(baseCtx).has_value());
        render::PassPrepareContext sharedCtx = baseCtx.withSharedSamplers(shared.slots());

        render::GtaoPass gtaoPass;
        REQUIRE(gtaoPass.prepare(sharedCtx).has_value());
        REQUIRE(gtaoPass.aoComputeSupport().supported);

        core::FrameLinearArena arena(256u * 1024u, core::MemoryTag::RenderWorld);
        render::RenderGraph graph;
        render::TransientBindingCache cache;
        auto cmd = device.createCommandContext();
        REQUIRE(cmd);

        auto packF16 = [](float v) -> std::uint16_t {
            std::uint32_t bits = 0u;
            std::memcpy(&bits, &v, sizeof(bits));
            const std::uint32_t sign = (bits >> 16u) & 0x8000u;
            const std::int32_t exp = static_cast<std::int32_t>((bits >> 23u) & 0xFFu) - 127 + 15;
            const std::uint32_t mant = bits & 0x7FFFFFu;
            if (exp <= 0) {
                return static_cast<std::uint16_t>(sign);
            }
            if (exp >= 31) {
                return static_cast<std::uint16_t>(sign | 0x7C00u);
            }
            return static_cast<std::uint16_t>(
                sign | (static_cast<std::uint32_t>(exp) << 10u) | (mant >> 13u));
        };

        for (std::size_t idx = 0u; idx < kExtents.size(); ++idx) {
            const std::uint32_t w = kExtents[idx].width;
            const std::uint32_t h = kExtents[idx].height;
            const std::size_t n = std::size_t{w} * h;
            const glm::mat4 view{1.0F};
            const glm::mat4 proj = ar::core::perspectiveReverseZ(
                1.04719755F, static_cast<float>(w) / static_cast<float>(h), 0.1F, 100.0F);
            auto depthOf = [&](float zView) -> float {
                const glm::vec4 c = proj * glm::vec4(0.0F, 0.0F, zView, 1.0F);
                return c.z / c.w;
            };

            // Diverse synthetic depth/normal pattern: sky strip, sloped wall, thin foreground edge,
            // and very close geometry to stress all branches identically in Fragment & Compute.
            std::vector<float> depth(n, depthOf(-4.0F));
            std::vector<std::uint16_t> normal(n * 4u, 0u);
            for (std::uint32_t y = 0u; y < h; ++y) {
                for (std::uint32_t x = 0u; x < w; ++x) {
                    const std::size_t i = std::size_t{y} * w + x;
                    float nx = 0.0F;
                    float ny = 0.0F;
                    float nz = 1.0F;
                    if (h >= 7u && y == 0u) {
                        depth[i] = 0.0F; // Sky / background
                    } else if (w >= 17u && x == w / 3u) {
                        depth[i] = depthOf(-2.8F); // Thin 1-px vertical edge
                    } else if (w >= 17u && x >= (2u * w) / 3u) {
                        const float t = static_cast<float>(x - (2u * w) / 3u) /
                                        static_cast<float>((std::max)(w / 3u, 1u));
                        depth[i] = depthOf(-4.0F + 2.6F * t); // Sloped wall -> very close (-1.4m)
                        nx = -0.6F;
                        nz = 0.8F;
                    } else if (w == 1u && h == 1u) {
                        depth[i] = depthOf(-2.0F);
                    }
                    normal[i * 4u + 0u] = packF16(nx);
                    normal[i * 4u + 1u] = packF16(ny);
                    normal[i * 4u + 2u] = packF16(nz);
                    normal[i * 4u + 3u] = packF16(0.0F);
                }
            }

            gpu::FrameGpu frame{};
            frame.view = view;
            frame.proj = proj;
            frame.viewProj = proj * view;
            frame.invViewProj = glm::inverse(frame.viewProj);
            frame.viewportAndInvExtent = {
                static_cast<float>(w),
                static_cast<float>(h),
                1.0F / static_cast<float>(w),
                1.0F / static_cast<float>(h)};
            frame.nearFarAndFlags = {0.1F, 100.0F, 1.0F, 0.0F};

            auto runOne = [&](bool depthMips,
                              render::GtaoEvalBackend evalBackend,
                              std::uint32_t& outDispatches,
                              render::BindingTraceSession* trace) -> std::vector<std::uint8_t> {
                auto makeBuf =
                    [&](std::size_t bytes, rhi::BufferUsage usage, rhi::MemoryDomain dom) {
                        auto b = device.buffers().create({bytes, usage, dom});
                        REQUIRE(b.has_value());
                        return *b;
                    };
                const auto camBuf = makeBuf(
                    sizeof(gpu::FrameGpu),
                    rhi::BufferUsage::StorageBuffer | rhi::BufferUsage::UniformBuffer |
                        rhi::BufferUsage::TransferDst,
                    rhi::MemoryDomain::CpuToGpu);
                const auto dUp = makeBuf(
                    depth.size() * sizeof(float),
                    rhi::BufferUsage::TransferSrc,
                    rhi::MemoryDomain::CpuToGpu);
                const auto nUp = makeBuf(
                    normal.size() * sizeof(std::uint16_t),
                    rhi::BufferUsage::TransferSrc,
                    rhi::MemoryDomain::CpuToGpu);
                const auto rb =
                    makeBuf(n, rhi::BufferUsage::TransferDst, rhi::MemoryDomain::GpuToCpu);
                REQUIRE(device.buffers()
                            .write(camBuf, 0u, std::as_bytes(std::span{&frame, 1u}))
                            .has_value());
                REQUIRE(
                    device.buffers().write(dUp, 0u, std::as_bytes(std::span{depth})).has_value());
                REQUIRE(
                    device.buffers().write(nUp, 0u, std::as_bytes(std::span{normal})).has_value());

                REQUIRE(device.beginFrame());
                arena.reset();
                graph.reset(arena);
                const auto rgCam = graph.importBuffer(
                    "Frame",
                    device.buffers(),
                    camBuf,
                    {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});
                render::RgTextureDesc dDesc{};
                dDesc.width = w;
                dDesc.height = h;
                dDesc.format = rhi::Format::D32Sfloat;
                render::RgTextureDesc nDesc{};
                nDesc.width = w;
                nDesc.height = h;
                nDesc.format = rhi::Format::Rgba16Float;
                auto rgD = graph.createTexture("Depth", dDesc);
                auto rgN = graph.createTexture("Normal", nDesc);
                const auto rgDUp = graph.importBuffer(
                    "DUp",
                    device.buffers(),
                    dUp,
                    {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});
                const auto rgNUp = graph.importBuffer(
                    "NUp",
                    device.buffers(),
                    nUp,
                    {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});
                const auto rgRb = graph.importBuffer(
                    "Rb",
                    device.buffers(),
                    rb,
                    {},
                    render::RgBufferSyncState{
                        rhi::PipelineStage::Host, rhi::AccessFlags::HostRead});

                struct Up {
                    render::RgTransferBuffer bD, bN;
                    render::RgTransferTexture tD, tN;
                };
                graph.addTransferPass<Up>(
                    "Upload",
                    [&](render::TransferPassBuilder& b, Up& d) {
                        d.bD = b.readBuffer(rgDUp);
                        d.bN = b.readBuffer(rgNUp);
                        auto wD = b.writeTexture(
                            rgD,
                            render::RgSubresourceRange{rhi::ImageAspect::Depth, 0u, 1u, 0u, 1u});
                        rgD = wD.texture;
                        d.tD = wD.token;
                        auto wN = b.writeTexture(rgN);
                        rgN = wN.texture;
                        d.tN = wN.token;
                    },
                    [w, h](render::TransferContext& tc, const Up& d) {
                        const rhi::BufferImageCopyRegion dReg{
                            0u, 0u, 0u, rhi::ImageAspect::Depth, 0u, 0u, 1u, {0, 0, 0}, {w, h, 1u}};
                        const rhi::BufferImageCopyRegion cReg{
                            0u, 0u, 0u, rhi::ImageAspect::Color, 0u, 0u, 1u, {0, 0, 0}, {w, h, 1u}};
                        tc.copyBufferToImage(d.bD, d.tD, std::span{&dReg, 1u});
                        tc.copyBufferToImage(d.bN, d.tN, std::span{&cReg, 1u});
                    });

                render::GtaoSettings s{};
                s.enabled = true;
                s.radiusMeters = 1.0F;
                s.strength = 1.0F;
                s.falloff = 0.65F;
                s.depthMips = depthMips;
                s.depthBackend = render::GtaoDepthBackend::Raster;
                s.evalBackend = evalBackend;
                s.debugVisualize = true;
                s.debugRaw = true;
                auto aoTex = gtaoPass.addToGraph(
                    graph,
                    render::GtaoInput{
                        .surface = render::SurfaceInput::fromHandles(rgD, rgN, rgCam),
                        .settings = s,
                        .bindingEpoch = shared.slots().bindingEpoch});
                REQUIRE(aoTex.has_value());

                struct Rb {
                    render::RgTransferTexture t;
                    render::RgTransferBuffer b;
                };
                graph.addTransferPass<Rb>(
                    "Readback",
                    [&](render::TransferPassBuilder& b, Rb& d) {
                        d.t = b.readTexture(*aoTex);
                        d.b = b.writeBuffer(rgRb).token;
                    },
                    [w, h](render::TransferContext& tc, const Rb& d) {
                        const rhi::BufferImageCopyRegion reg{
                            0u, 0u, 0u, rhi::ImageAspect::Color, 0u, 0u, 1u, {0, 0, 0}, {w, h, 1u}};
                        tc.copyImageToBuffer(d.t, d.b, std::span{&reg, 1u});
                    });

                REQUIRE(graph.compile().has_value());
                graph.setBindingTrace(trace);
                auto sp = graph.executeAndSubmit(device, **cmd, cache);
                REQUIRE(sp.has_value());
                outDispatches = (*cmd)->recordedDispatchCount();
                device.endFrame(*sp);
                REQUIRE(device.queues().wait(*sp).has_value());
                graph.setBindingTrace(nullptr);

                std::vector<std::uint8_t> out(n, 0u);
                REQUIRE(device.buffers().invalidate(rb).has_value());
                REQUIRE(device.buffers()
                            .read(rb, 0u, std::as_writable_bytes(std::span{out}))
                            .has_value());
                REQUIRE(device.buffers().destroy(camBuf).has_value());
                REQUIRE(device.buffers().destroy(dUp).has_value());
                REQUIRE(device.buffers().destroy(nUp).has_value());
                REQUIRE(device.buffers().destroy(rb).has_value());
                return out;
            };

            for (bool depthMips : {false, true}) {
                std::uint32_t fragDispatches = 0u;
                std::uint32_t compDispatches = 0u;
                render::BindingTraceSession trace{};
                if (idx == 3u) {
                    trace.setFilter({.enabled = true, .frameIndex = 200u});
                    trace.setNextFrameContext(200u, 0u);
                }
                const auto fragOut =
                    runOne(depthMips, render::GtaoEvalBackend::Fragment, fragDispatches, nullptr);
                const auto compOut = runOne(
                    depthMips,
                    render::GtaoEvalBackend::Compute,
                    compDispatches,
                    (idx == 3u) ? &trace : nullptr);

                CHECK(fragDispatches == 0u);
                CHECK(compDispatches == 1u);

                if (idx == 3u) {
                    REQUIRE(trace.latestSnapshot().has_value());
                    const auto& snap = *trace.latestSnapshot();
                    const auto* passSnap = snap.findPass("GtaoMainCompute");
                    REQUIRE(passSnap != nullptr);
                    CHECK(
                        passSnap->shaderId ==
                        (depthMips ? "render_gtao_eval_mips.comp" : "render_gtao_eval.comp"));
                    const auto* outEntry = passSnap->findBinding("outAoSlot");
                    REQUIRE(outEntry != nullptr);
                    CHECK(outEntry->bindlessKind == rhi::BindlessKind::StorageImage);
                }

                std::uint32_t maxDiff = 0u;
                std::size_t mismatchCount = 0u;
                std::uint32_t worstX = 0u;
                std::uint32_t worstY = 0u;
                for (std::uint32_t y = 0u; y < h; ++y) {
                    for (std::uint32_t x = 0u; x < w; ++x) {
                        const std::size_t i = std::size_t{y} * w + x;
                        const std::uint32_t diff = static_cast<std::uint32_t>(
                            std::abs(static_cast<int>(fragOut[i]) - static_cast<int>(compOut[i])));
                        if (diff > 0u) {
                            ++mismatchCount;
                        }
                        if (diff > maxDiff) {
                            maxDiff = diff;
                            worstX = x;
                            worstY = y;
                        }
                    }
                }
                INFO(
                    "AO-02 extent=" << w << "x" << h << " depthMips=" << depthMips
                                    << " maxDiff=" << maxDiff << "/255 mismatch=" << mismatchCount
                                    << "/" << n << " worst=(" << worstX << "," << worstY << ")");
                CHECK(maxDiff <= 1u);

                auto& saved = depthMips ? heapComputeMips[idx] : heapComputeD32[idx];
                if (saved.empty()) {
                    saved = compOut;
                } else {
                    CHECK(saved == compOut);
                }
            }
        }

        gtaoPass.release();
        shared.release(device.binding());
        cmd->reset();
        harness.closeAndVerifyClean();
    }
}

TEST_CASE(
    "GtaoPass AO-03 Compute Direct/Shared8/Shared16 Blur match Fragment 5x5 within 1/255 across "
    "odd extents, cross-backend Compute Eval+Blur, BindingTrace, and Set/Heap",
    "[render-gtao-parity]") {
    constexpr std::array<rhi::Extent2D, 5> kExtents{{
        {1u, 1u},
        {1u, 7u},
        {17u, 9u},
        {65u, 37u},
        {64u, 64u},
    }};
    std::array<std::vector<std::uint8_t>, 5> heapShared16{};

    for (auto backend :
         {rhi::BindingBackendPreference::Auto, rhi::BindingBackendPreference::DescriptorSet13}) {
        auto harness = RgGpuHarness::open(
            backend == rhi::BindingBackendPreference::Auto ? "gtao-ao03-heap" : "gtao-ao03-set",
            backend);
        auto& device = *harness.device;
        render::PassPrepareContext baseCtx(device);
        REQUIRE(baseCtx.shaders().loadManifest(fs::path(AR_TEST_SHADER_DIR)).has_value());

        render::SharedSamplers shared;
        REQUIRE(shared.prepare(baseCtx).has_value());
        render::PassPrepareContext sharedCtx = baseCtx.withSharedSamplers(shared.slots());

        render::GtaoPass gtaoPass;
        REQUIRE(gtaoPass.prepare(sharedCtx).has_value());
        REQUIRE(gtaoPass.aoComputeSupport().supported);

        core::FrameLinearArena arena(256u * 1024u, core::MemoryTag::RenderWorld);
        render::RenderGraph graph;
        render::TransientBindingCache cache;
        auto cmd = device.createCommandContext();
        REQUIRE(cmd);

        auto packF16 = [](float v) -> std::uint16_t {
            std::uint32_t bits = 0u;
            std::memcpy(&bits, &v, sizeof(bits));
            const std::uint32_t sign = (bits >> 16u) & 0x8000u;
            const std::int32_t exp = static_cast<std::int32_t>((bits >> 23u) & 0xFFu) - 127 + 15;
            const std::uint32_t mant = bits & 0x7FFFFFu;
            if (exp <= 0) {
                return static_cast<std::uint16_t>(sign);
            }
            if (exp >= 31) {
                return static_cast<std::uint16_t>(sign | 0x7C00u);
            }
            return static_cast<std::uint16_t>(
                sign | (static_cast<std::uint32_t>(exp) << 10u) | (mant >> 13u));
        };

        for (std::size_t idx = 0u; idx < kExtents.size(); ++idx) {
            const std::uint32_t w = kExtents[idx].width;
            const std::uint32_t h = kExtents[idx].height;
            const std::size_t n = std::size_t{w} * h;
            const glm::mat4 view{1.0F};
            const glm::mat4 proj = ar::core::perspectiveReverseZ(
                1.04719755F, static_cast<float>(w) / static_cast<float>(h), 0.1F, 100.0F);
            auto depthOf = [&](float zView) -> float {
                const glm::vec4 c = proj * glm::vec4(0.0F, 0.0F, zView, 1.0F);
                return c.z / c.w;
            };

            std::vector<float> depth(n, depthOf(-4.0F));
            std::vector<std::uint16_t> normal(n * 4u, 0u);
            for (std::uint32_t y = 0u; y < h; ++y) {
                for (std::uint32_t x = 0u; x < w; ++x) {
                    const std::size_t i = std::size_t{y} * w + x;
                    float nx = 0.0F;
                    float ny = 0.0F;
                    float nz = 1.0F;
                    if (h >= 7u && y == 0u) {
                        depth[i] = 0.0F;
                    } else if (w >= 17u && x == w / 3u) {
                        depth[i] = depthOf(-2.7F);
                    } else if (w >= 17u && x >= (2u * w) / 3u) {
                        const float t = static_cast<float>(x - (2u * w) / 3u) /
                                        static_cast<float>((std::max)(w / 3u, 1u));
                        depth[i] = depthOf(-4.0F + 2.5F * t);
                        nx = -0.6F;
                        nz = 0.8F;
                    } else if (w == 1u && h == 1u) {
                        depth[i] = depthOf(-2.0F);
                    }
                    normal[i * 4u + 0u] = packF16(nx);
                    normal[i * 4u + 1u] = packF16(ny);
                    normal[i * 4u + 2u] = packF16(nz);
                    normal[i * 4u + 3u] = packF16(0.0F);
                }
            }

            gpu::FrameGpu frame{};
            frame.view = view;
            frame.proj = proj;
            frame.viewProj = proj * view;
            frame.invViewProj = glm::inverse(frame.viewProj);
            frame.viewportAndInvExtent = {
                static_cast<float>(w),
                static_cast<float>(h),
                1.0F / static_cast<float>(w),
                1.0F / static_cast<float>(h)};
            frame.nearFarAndFlags = {0.1F, 100.0F, 1.0F, 0.0F};

            auto runFiltered =
                [&](render::GtaoEvalBackend evalBackend,
                    render::GtaoBlurBackend blurBackend,
                    std::uint32_t& outDispatches,
                    render::BindingTraceSession* trace) -> std::vector<std::uint8_t> {
                auto makeBuf =
                    [&](std::size_t bytes, rhi::BufferUsage usage, rhi::MemoryDomain dom) {
                        auto b = device.buffers().create({bytes, usage, dom});
                        REQUIRE(b.has_value());
                        return *b;
                    };
                const auto camBuf = makeBuf(
                    sizeof(gpu::FrameGpu),
                    rhi::BufferUsage::StorageBuffer | rhi::BufferUsage::UniformBuffer |
                        rhi::BufferUsage::TransferDst,
                    rhi::MemoryDomain::CpuToGpu);
                const auto dUp = makeBuf(
                    depth.size() * sizeof(float),
                    rhi::BufferUsage::TransferSrc,
                    rhi::MemoryDomain::CpuToGpu);
                const auto nUp = makeBuf(
                    normal.size() * sizeof(std::uint16_t),
                    rhi::BufferUsage::TransferSrc,
                    rhi::MemoryDomain::CpuToGpu);
                const auto rb =
                    makeBuf(n, rhi::BufferUsage::TransferDst, rhi::MemoryDomain::GpuToCpu);
                REQUIRE(device.buffers()
                            .write(camBuf, 0u, std::as_bytes(std::span{&frame, 1u}))
                            .has_value());
                REQUIRE(
                    device.buffers().write(dUp, 0u, std::as_bytes(std::span{depth})).has_value());
                REQUIRE(
                    device.buffers().write(nUp, 0u, std::as_bytes(std::span{normal})).has_value());

                REQUIRE(device.beginFrame());
                arena.reset();
                graph.reset(arena);
                const auto rgCam = graph.importBuffer(
                    "Frame",
                    device.buffers(),
                    camBuf,
                    {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});
                render::RgTextureDesc dDesc{};
                dDesc.width = w;
                dDesc.height = h;
                dDesc.format = rhi::Format::D32Sfloat;
                render::RgTextureDesc nDesc{};
                nDesc.width = w;
                nDesc.height = h;
                nDesc.format = rhi::Format::Rgba16Float;
                auto rgD = graph.createTexture("Depth", dDesc);
                auto rgN = graph.createTexture("Normal", nDesc);
                const auto rgDUp = graph.importBuffer(
                    "DUp",
                    device.buffers(),
                    dUp,
                    {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});
                const auto rgNUp = graph.importBuffer(
                    "NUp",
                    device.buffers(),
                    nUp,
                    {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});
                const auto rgRb = graph.importBuffer(
                    "Rb",
                    device.buffers(),
                    rb,
                    {},
                    render::RgBufferSyncState{
                        rhi::PipelineStage::Host, rhi::AccessFlags::HostRead});

                struct Up {
                    render::RgTransferBuffer bD, bN;
                    render::RgTransferTexture tD, tN;
                };
                graph.addTransferPass<Up>(
                    "Upload",
                    [&](render::TransferPassBuilder& b, Up& d) {
                        d.bD = b.readBuffer(rgDUp);
                        d.bN = b.readBuffer(rgNUp);
                        auto wD = b.writeTexture(
                            rgD,
                            render::RgSubresourceRange{rhi::ImageAspect::Depth, 0u, 1u, 0u, 1u});
                        rgD = wD.texture;
                        d.tD = wD.token;
                        auto wN = b.writeTexture(rgN);
                        rgN = wN.texture;
                        d.tN = wN.token;
                    },
                    [w, h](render::TransferContext& tc, const Up& d) {
                        const rhi::BufferImageCopyRegion dReg{
                            0u, 0u, 0u, rhi::ImageAspect::Depth, 0u, 0u, 1u, {0, 0, 0}, {w, h, 1u}};
                        const rhi::BufferImageCopyRegion cReg{
                            0u, 0u, 0u, rhi::ImageAspect::Color, 0u, 0u, 1u, {0, 0, 0}, {w, h, 1u}};
                        tc.copyBufferToImage(d.bD, d.tD, std::span{&dReg, 1u});
                        tc.copyBufferToImage(d.bN, d.tN, std::span{&cReg, 1u});
                    });

                render::GtaoSettings s{};
                s.enabled = true;
                s.radiusMeters = 1.0F;
                s.strength = 1.0F;
                s.falloff = 0.65F;
                s.evalBackend = evalBackend;
                s.blurBackend = blurBackend;
                auto aoTex = gtaoPass.addToGraph(
                    graph,
                    render::GtaoInput{
                        .surface = render::SurfaceInput::fromHandles(rgD, rgN, rgCam),
                        .settings = s,
                        .bindingEpoch = shared.slots().bindingEpoch});
                REQUIRE(aoTex.has_value());

                struct Rb {
                    render::RgTransferTexture t;
                    render::RgTransferBuffer b;
                };
                graph.addTransferPass<Rb>(
                    "Readback",
                    [&](render::TransferPassBuilder& b, Rb& d) {
                        d.t = b.readTexture(*aoTex);
                        d.b = b.writeBuffer(rgRb).token;
                    },
                    [w, h](render::TransferContext& tc, const Rb& d) {
                        const rhi::BufferImageCopyRegion reg{
                            0u, 0u, 0u, rhi::ImageAspect::Color, 0u, 0u, 1u, {0, 0, 0}, {w, h, 1u}};
                        tc.copyImageToBuffer(d.t, d.b, std::span{&reg, 1u});
                    });

                REQUIRE(graph.compile().has_value());
                graph.setBindingTrace(trace);
                auto sp = graph.executeAndSubmit(device, **cmd, cache);
                REQUIRE(sp.has_value());
                outDispatches = (*cmd)->recordedDispatchCount();
                device.endFrame(*sp);
                REQUIRE(device.queues().wait(*sp).has_value());
                graph.setBindingTrace(nullptr);

                std::vector<std::uint8_t> out(n, 0u);
                REQUIRE(device.buffers().invalidate(rb).has_value());
                REQUIRE(device.buffers()
                            .read(rb, 0u, std::as_writable_bytes(std::span{out}))
                            .has_value());
                REQUIRE(device.buffers().destroy(camBuf).has_value());
                REQUIRE(device.buffers().destroy(dUp).has_value());
                REQUIRE(device.buffers().destroy(nUp).has_value());
                REQUIRE(device.buffers().destroy(rb).has_value());
                return out;
            };

            auto checkWithin1 = [&](std::string_view label,
                                    const std::vector<std::uint8_t>& ref,
                                    const std::vector<std::uint8_t>& got) {
                std::uint32_t maxDiff = 0u;
                std::size_t mismatch = 0u;
                std::uint32_t wx = 0u;
                std::uint32_t wy = 0u;
                for (std::uint32_t y = 0u; y < h; ++y) {
                    for (std::uint32_t x = 0u; x < w; ++x) {
                        const std::size_t i = std::size_t{y} * w + x;
                        const std::uint32_t d = static_cast<std::uint32_t>(
                            std::abs(static_cast<int>(ref[i]) - static_cast<int>(got[i])));
                        if (d > 0u) {
                            ++mismatch;
                        }
                        if (d > maxDiff) {
                            maxDiff = d;
                            wx = x;
                            wy = y;
                        }
                    }
                }
                INFO(
                    "AO-03 " << label << " extent=" << w << "x" << h << " maxDiff=" << maxDiff
                             << "/255 mismatch=" << mismatch << "/" << n << " worst=(" << wx << ","
                             << wy << ")");
                CHECK(maxDiff <= 1u);
            };

            std::uint32_t dFrag = 0u, dDir = 0u, dLds8 = 0u, dLds16 = 0u, dBoth = 0u;
            const auto outFrag = runFiltered(
                render::GtaoEvalBackend::Fragment,
                render::GtaoBlurBackend::Fragment,
                dFrag,
                nullptr);
            const auto outDir = runFiltered(
                render::GtaoEvalBackend::Fragment,
                render::GtaoBlurBackend::ComputeDirect,
                dDir,
                nullptr);
            const auto outLds8 = runFiltered(
                render::GtaoEvalBackend::Fragment,
                render::GtaoBlurBackend::ComputeShared8,
                dLds8,
                nullptr);
            render::BindingTraceSession trace{};
            if (idx == 3u) {
                trace.setFilter({.enabled = true, .frameIndex = 300u});
                trace.setNextFrameContext(300u, 0u);
            }
            const auto outLds16 = runFiltered(
                render::GtaoEvalBackend::Fragment,
                render::GtaoBlurBackend::ComputeShared16,
                dLds16,
                (idx == 3u) ? &trace : nullptr);
            const auto outBoth = runFiltered(
                render::GtaoEvalBackend::Compute,
                render::GtaoBlurBackend::ComputeShared16,
                dBoth,
                nullptr);

            CHECK(dFrag == 0u);
            CHECK(dDir == 1u);
            CHECK(dLds8 == 1u);
            CHECK(dLds16 == 1u);
            CHECK(dBoth == 2u);

            checkWithin1("Direct", outFrag, outDir);
            checkWithin1("Shared8", outFrag, outLds8);
            checkWithin1("Shared16", outFrag, outLds16);
            checkWithin1("ComputeEval+Shared16", outFrag, outBoth);

            if (idx == 3u) {
                REQUIRE(trace.latestSnapshot().has_value());
                const auto* passSnap = trace.latestSnapshot()->findPass("GtaoBlurCompute");
                REQUIRE(passSnap != nullptr);
                CHECK(passSnap->shaderId == "render_gtao_blur_lds16.comp");
                CHECK(passSnap->variantLabel == "LDS_16x16");
                const auto* outEntry = passSnap->findBinding("outAoSlot");
                REQUIRE(outEntry != nullptr);
                CHECK(outEntry->bindlessKind == rhi::BindlessKind::StorageImage);
            }

            if (heapShared16[idx].empty()) {
                heapShared16[idx] = outLds16;
            } else {
                CHECK(heapShared16[idx] == outLds16);
            }
        }

        gtaoPass.release();
        shared.release(device.binding());
        cmd->reset();
        harness.closeAndVerifyClean();
    }
}
