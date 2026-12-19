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
#include "passes/lighting/DeferredLightingPass.h"
#include "passes/lighting/GtaoPass.h"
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

        auto runGtao = [&](std::uint32_t width,
                           std::uint32_t height,
                           bool enableGtao,
                           bool withDirectAndEmissive,
                           bool withIbl,
                           std::vector<std::uint8_t>& outAo,
                           std::vector<std::array<float, 4>>& outHdr,
                           Sampling sampling = Sampling::Baseline32,
                           bool depthMips = false) {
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
            pp.gtao.depthMips = depthMips;
            pp.gtao.radiusMeters = 1.2F;
            pp.gtao.strength = 1.25F;
            pp.gtao.falloff = 0.5F;
            if (enableGtao) {
                // Both inputs are live graph handles but have the wrong layout.
                auto invalid = bb;
                invalid.cameraFrameBuffer = bb.directionalLightBuffer;
                auto shortFrame = gtaoPass.addToGraph(
                    graph,
                    {invalid.gbuffer.depth,
                     invalid.gbuffer.normal,
                     invalid.cameraFrameBuffer,
                     invalid.samplers.bindingEpoch},
                    pp.gtao);
                REQUIRE_FALSE(shortFrame.has_value());
                CHECK(shortFrame.error().category == core::ErrorCategory::InvalidArguments);
                auto wrongFormat = bb;
                wrongFormat.gbuffer.normal = bb.gbuffer.baseColor;
                auto badNormal = gtaoPass.addToGraph(
                    graph,
                    {wrongFormat.gbuffer.depth,
                     wrongFormat.gbuffer.normal,
                     wrongFormat.cameraFrameBuffer,
                     wrongFormat.samplers.bindingEpoch},
                    pp.gtao);
                REQUIRE_FALSE(badNormal.has_value());
                CHECK(badNormal.error().category == core::ErrorCategory::InvalidArguments);
                CHECK_FALSE(graph.hasSetupError());
            }
            auto aoTex = gtaoPass.addToGraph(
                graph,
                {bb.gbuffer.depth, bb.gbuffer.normal, bb.cameraFrameBuffer, bb.samplers.bindingEpoch},
                pp.gtao);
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
                    // Upload + GtaoMain + GtaoBlur + DeferredLighting + Readback = 5 alive passes.
                    CHECK(stats->alivePasses == (depthMips ? 10u : 5u));
                }
            }

            auto sp = graph.executeAndSubmit(device, **command, cache);
            REQUIRE(sp.has_value());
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
            runGtao(65u, 37u, true, false, false, ao, hdr, budget, true);
            REQUIRE(ao.size() == aoOdd.size());
            CHECK(aoAt(ao, 65u, 10u, 1u) == 1.0F);
            std::vector<std::uint8_t> lodZero;
            runGtao(65u, 37u, true, false, false, lodZero, hdr, budget, false);
            REQUIRE(lodZero.size() == ao.size());
            const float flatBase = aoAt(lodZero, 65u, 4u, 18u);
            const float flatMip = aoAt(ao, 65u, 4u, 18u);
            CAPTURE(flatBase, flatMip);
            CHECK(flatBase > 0.90F);
            CHECK(std::abs(flatMip - flatBase) <= 1.0F / 255.0F);
            CHECK(aoAt(ao, 65u, 31u, 18u) < 0.95F);
            if (budget == Sampling::Baseline32) {
                CHECK(ao != aoOdd);
            }
            auto& reference = heapMipAo[static_cast<std::size_t>(budget)];
            if (reference.empty()) {
                reference = ao;
            } else {
                REQUIRE(ao.size() == reference.size());
                for (std::size_t j = 0; j < ao.size(); ++j) {
                    REQUIRE(std::abs(int(ao[j]) - int(reference[j])) <= 1);
                }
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
                {bb.gbuffer.depth, bb.gbuffer.normal, bb.cameraFrameBuffer, bb.samplers.bindingEpoch},
                pp.gtao);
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
                        result->texture,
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
