#include "RenderGraphTestSupport.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <malloc.h>
#include <limits>
#include <new>
#include <span>
#include <string_view>
#include <type_traits>
#include <vector>
#include "PushConstants.h"
#include "LightGpu.h"
#include "render/presentation/PresentationSpec.h"
#include "MaterialGpu.h"
#include "render/scene/StaticSceneDrawData.h"
#include "passes/atmosphere/SkyboxPass.h"
#include "passes/geometry/GBufferPass.h"
#include "passes/lighting/DeferredLightingPass.h"
#include "passes/lighting/ShadowPass.h"
#include "passes/output/DisplayPass.h"
#include "render/RenderPipeline.h"
#include "render/Renderer.h"
#include "render/RenderWorld.h"
#include "render/frame/RenderFrame.h"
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
#include "passes/common/CheckedGraphPass.h"
#include "passes/common/FrameBlackboard.h"

namespace {

// Thread-local allocation counter used exclusively inside [render-graph-zero-heap-steady-state].
thread_local bool gCountHeapAllocs = false;
thread_local std::uint64_t gHeapAllocCount = 0u;

struct ScopedHeapCounter {
    ScopedHeapCounter() noexcept {
        gHeapAllocCount = 0u;
        gCountHeapAllocs = true;
    }
    ~ScopedHeapCounter() noexcept {
        gCountHeapAllocs = false;
    }
    [[nodiscard]] std::uint64_t count() const noexcept {
        return gHeapAllocCount;
    }
};

} // namespace

void* operator new(std::size_t size) {
    if (gCountHeapAllocs) {
        ++gHeapAllocCount;
    }
    const std::size_t allocSize = size == 0u ? 1u : size;
    if (void* p = std::malloc(allocSize)) {
        return p;
    }
    throw std::bad_alloc();
}

void* operator new(std::size_t size, std::align_val_t align) {
    if (gCountHeapAllocs) {
        ++gHeapAllocCount;
    }
    const std::size_t allocSize = size == 0u ? 1u : size;
    const std::size_t alignment = static_cast<std::size_t>(align);
    if (void* p = _aligned_malloc(allocSize, alignment)) {
        return p;
    }
    throw std::bad_alloc();
}

void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    if (gCountHeapAllocs) {
        ++gHeapAllocCount;
    }
    return std::malloc(size == 0u ? 1u : size);
}

void* operator new(std::size_t size, std::align_val_t align, const std::nothrow_t&) noexcept {
    if (gCountHeapAllocs) {
        ++gHeapAllocCount;
    }
    return _aligned_malloc(size == 0u ? 1u : size, static_cast<std::size_t>(align));
}

void operator delete(void* ptr) noexcept {
    std::free(ptr);
}

void operator delete(void* ptr, std::size_t) noexcept {
    std::free(ptr);
}

void operator delete(void* ptr, std::align_val_t) noexcept {
    _aligned_free(ptr);
}

void operator delete(void* ptr, std::size_t, std::align_val_t) noexcept {
    _aligned_free(ptr);
}

namespace {

// Compile-time proofs that narrow contexts hide CommandContext lifecycle/barrier/cross-type APIs
// and that pass-local access tokens cannot be forged by callers.
template <typename T>
concept HasCmdAccessor = requires(T& c) { c.cmd(); };
template <typename T>
concept HasBegin = requires(T& c) { c.begin(); };
template <typename T>
concept HasSubmit = requires(T& c) { c.submit(); };
template <typename T>
concept HasDiscard = requires(T& c) { c.discard(); };
template <typename T>
concept HasBarrier = requires(T& c) {
    c.barrier(std::span<const rhi::BufferBarrier>{}, std::span<const rhi::ImageBarrier>{});
};
template <typename T>
concept HasBeginRendering = requires(T& c, const rhi::RenderingInfo& ri) { c.beginRendering(ri); };
template <typename T>
concept HasDraw = requires(T& c) { c.draw(3u); };
template <typename T>
concept HasDispatch = requires(T& c) { c.dispatch(1u); };

static_assert(!HasCmdAccessor<render::RasterContext>);
static_assert(!HasBegin<render::RasterContext>);
static_assert(!HasSubmit<render::RasterContext>);
static_assert(!HasDiscard<render::RasterContext>);
static_assert(!HasBarrier<render::RasterContext>);
static_assert(!HasBeginRendering<render::RasterContext>);
static_assert(!HasDispatch<render::RasterContext>);

static_assert(!HasCmdAccessor<render::ComputeContext>);
static_assert(!HasBegin<render::ComputeContext>);
static_assert(!HasSubmit<render::ComputeContext>);
static_assert(!HasDiscard<render::ComputeContext>);
static_assert(!HasBarrier<render::ComputeContext>);
static_assert(!HasBeginRendering<render::ComputeContext>);
static_assert(!HasDraw<render::ComputeContext>);

static_assert(!HasCmdAccessor<render::TransferContext>);
static_assert(!HasBegin<render::TransferContext>);
static_assert(!HasSubmit<render::TransferContext>);
static_assert(!HasDiscard<render::TransferContext>);
static_assert(!HasBarrier<render::TransferContext>);
static_assert(!HasBeginRendering<render::TransferContext>);
static_assert(!HasDraw<render::TransferContext>);
static_assert(!HasDispatch<render::TransferContext>);

static_assert(
    !std::
        is_constructible_v<render::RgSampledTexture, std::uint16_t, std::uint16_t, std::uint32_t>);
static_assert(
    !std::
        is_constructible_v<render::RgStorageTexture, std::uint16_t, std::uint16_t, std::uint32_t>);
static_assert(
    !std::is_constructible_v<render::RgBufferRead, std::uint16_t, std::uint16_t, std::uint32_t>);

struct ParityComputePush {
    std::uint32_t sampledImageSlot = 0u;
    std::uint32_t storageImageSlot = 0u;
    std::uint32_t storageBufferSlot = 0u;
    std::uint32_t uniformBufferSlot = 0u;
    std::uint32_t samplerSlot = 0u;
    std::uint32_t outputIndex = 0u;
    float uvX = 0.5F;
    float uvY = 0.5F;
};
static_assert(sizeof(ParityComputePush) == 32u);

struct ParityUniform {
    std::array<float, 4> tint{1.0F, 1.0F, 1.0F, 1.0F};
    std::array<float, 4> bias{0.0F, 0.0F, 0.0F, 0.0F};
};
static_assert(sizeof(ParityUniform) == 32u);

} // namespace

TEST_CASE(
    "Dynamic RenderGraph performs reverse dead-pass culling, Load preservation, and usage "
    "inference",
    "[render-graph-dead-pass-cull]") {
    core::FrameLinearArena arena;
    render::RenderGraph graph;

    // Scenario A: Normal Deferred + Shadow + Skybox (LoadOp::Load) -> Display -> Exported Swapchain
    {
        arena.reset();
        graph.reset(arena);

        const auto shadow =
            graph.createTexture(core::NameId::fromLiteral("ShadowDepth"), makeDepth2D(512u, 512u));
        const auto albedo = graph.createTexture(
            core::NameId::fromLiteral("GBufferAlbedo"), makeColor2D(256u, 256u));
        const auto depth =
            graph.createTexture(core::NameId::fromLiteral("MainDepth"), makeDepth2D(256u, 256u));
        const auto hdr =
            graph.createTexture(core::NameId::fromLiteral("HdrColor"), makeColor2D(256u, 256u));
        const auto unusedAux =
            graph.createTexture(core::NameId::fromLiteral("UnusedAux"), makeColor2D(64u, 64u));

        const rhi::ImageHandle fakeSwapchain = rhi::ImageHandle::make(1u, 1u);
        const rhi::SubresourceStateSpan swapInit{
            rhi::SubresourceRange{rhi::ImageAspect::Color, 0u, 1u, 0u, 1u},
            rhi::SubresourceState{rhi::ImageLayout::Undefined}};
        const auto swapTex = graph.importTexture(
            core::NameId::fromLiteral("Swapchain"),
            makeColor2D(256u, 256u),
            fakeSwapchain,
            std::span{&swapInit, 1u},
            rhi::ImageLayout::PresentSrc);

        struct EmptyData {};
        struct LightingData {
            render::RgSampledTexture albedo;
            render::RgSampledTexture depth;
            render::RgSampledTexture shadow;
        };
        struct SkyboxData {
            render::RgSampledTexture depth;
        };
        struct DisplayData {
            render::RgSampledTexture hdr;
        };

        render::RgTexture shadowOut{};
        const auto shadowPass = graph.addRasterPass<EmptyData>(
            core::NameId::fromLiteral("ShadowPass"),
            [&](render::RasterPassBuilder& b, EmptyData&) {
                shadowOut = b.writeDepth(shadow, rhi::LoadOp::Clear, rhi::StoreOp::Store);
            },
            [](render::RasterContext&, const EmptyData&) {});

        render::RgTexture albedoOut{};
        render::RgTexture depthOut{};
        const auto gbufferPass = graph.addRasterPass<EmptyData>(
            core::NameId::fromLiteral("GBufferPass"),
            [&](render::RasterPassBuilder& b, EmptyData&) {
                albedoOut = b.writeColor(0u, albedo, rhi::LoadOp::Clear, rhi::StoreOp::Store);
                depthOut = b.writeDepth(depth, rhi::LoadOp::Clear, rhi::StoreOp::Store);
            },
            [](render::RasterContext&, const EmptyData&) {});

        // Unreferenced orphan pass that should be culled.
        const auto orphanPass = graph.addRasterPass<EmptyData>(
            core::NameId::fromLiteral("OrphanPass"),
            [&](render::RasterPassBuilder& b, EmptyData&) {
                static_cast<void>(
                    b.writeColor(0u, unusedAux, rhi::LoadOp::Clear, rhi::StoreOp::Store));
            },
            [](render::RasterContext&, const EmptyData&) {});

        render::RgTexture hdrLit{};
        const auto lightingPass = graph.addRasterPass<LightingData>(
            core::NameId::fromLiteral("DeferredLightingPass"),
            [&](render::RasterPassBuilder& b, LightingData& d) {
                d.albedo = b.readTexture(albedoOut);
                d.depth = b.readTexture(depthOut, rhi::ImageAspect::Depth);
                d.shadow = b.readTexture(shadowOut, rhi::ImageAspect::Depth);
                hdrLit = b.writeColor(0u, hdr, rhi::LoadOp::Clear, rhi::StoreOp::Store);
            },
            [](render::RasterContext&, const LightingData&) {});

        // Skybox uses LoadOp::Load on hdrLit, which MUST keep lightingPass alive.
        render::RgTexture hdrWithSky{};
        const auto skyboxPass = graph.addRasterPass<SkyboxData>(
            core::NameId::fromLiteral("SkyboxPass"),
            [&](render::RasterPassBuilder& b, SkyboxData& d) {
                hdrWithSky = b.writeColor(0u, hdrLit, rhi::LoadOp::Load, rhi::StoreOp::Store);
                d.depth = b.readTexture(depthOut, rhi::ImageAspect::Depth);
            },
            [](render::RasterContext&, const SkyboxData&) {});

        const auto displayPass = graph.addRasterPass<DisplayData>(
            core::NameId::fromLiteral("DisplayPass"),
            [&](render::RasterPassBuilder& b, DisplayData& d) {
                d.hdr = b.readTexture(hdrWithSky);
                static_cast<void>(
                    b.writeColor(0u, swapTex, rhi::LoadOp::Clear, rhi::StoreOp::Store));
            },
            [](render::RasterContext&, const DisplayData&) {});

        const auto compiled = graph.compile();
        REQUIRE(compiled.has_value());
        CHECK(compiled->totalPasses == 6u);
        CHECK(compiled->alivePasses == 5u);
        CHECK(compiled->culledPasses == 1u);
        CHECK_FALSE(graph.isPassCulled(shadowPass));
        CHECK_FALSE(graph.isPassCulled(gbufferPass));
        CHECK(graph.isPassCulled(orphanPass));
        CHECK_FALSE(graph.isPassCulled(lightingPass));
        CHECK_FALSE(graph.isPassCulled(skyboxPass));
        CHECK_FALSE(graph.isPassCulled(displayPass));

        // Usage inference verification: only surviving accesses contribute to physical ImageUsage.
        CHECK(
            graph.inferredImageUsage(albedo) ==
            (rhi::ImageUsage::ColorAttachment | rhi::ImageUsage::Sampled));
        CHECK(
            graph.inferredImageUsage(shadow) ==
            (rhi::ImageUsage::DepthStencilAttachment | rhi::ImageUsage::Sampled));
        CHECK(graph.inferredImageUsage(unusedAux) == rhi::ImageUsage::None);
        CHECK_FALSE(graph.textureLifetime(unusedAux).alive);

        // Exported Swapchain gets an epilogue PresentSrc transition barrier.
        REQUIRE(graph.epilogueImageBarriers().size() == 1u);
        CHECK(graph.epilogueImageBarriers()[0].newLayout == rhi::ImageLayout::PresentSrc);
    }

    // Scenario B: DebugView=Albedo -> Display reads only Albedo -> Shadow, Lighting, Skybox culled!
    {
        arena.reset();
        graph.reset(arena);

        const auto shadow =
            graph.createTexture(core::NameId::fromLiteral("ShadowDepth"), makeDepth2D(512u, 512u));
        const auto albedo = graph.createTexture(
            core::NameId::fromLiteral("GBufferAlbedo"), makeColor2D(256u, 256u));
        const auto depth =
            graph.createTexture(core::NameId::fromLiteral("MainDepth"), makeDepth2D(256u, 256u));
        const auto hdr =
            graph.createTexture(core::NameId::fromLiteral("HdrColor"), makeColor2D(256u, 256u));

        const rhi::ImageHandle fakeSwapchain = rhi::ImageHandle::make(2u, 1u);
        const rhi::SubresourceStateSpan swapInit{
            rhi::SubresourceRange{rhi::ImageAspect::Color, 0u, 1u, 0u, 1u},
            rhi::SubresourceState{rhi::ImageLayout::Undefined}};
        const auto swapTex = graph.importTexture(
            core::NameId::fromLiteral("Swapchain"),
            makeColor2D(256u, 256u),
            fakeSwapchain,
            std::span{&swapInit, 1u},
            rhi::ImageLayout::PresentSrc);

        struct EmptyData {};
        struct LightingData {
            render::RgSampledTexture albedo;
            render::RgSampledTexture depth;
            render::RgSampledTexture shadow;
        };
        struct DisplayData {
            render::RgSampledTexture albedo;
        };

        render::RgTexture shadowOut{};
        const auto shadowPass = graph.addRasterPass<EmptyData>(
            core::NameId::fromLiteral("ShadowPass"),
            [&](render::RasterPassBuilder& b, EmptyData&) { shadowOut = b.writeDepth(shadow); },
            [](render::RasterContext&, const EmptyData&) {});

        render::RgTexture albedoOut{};
        render::RgTexture depthOut{};
        const auto gbufferPass = graph.addRasterPass<EmptyData>(
            core::NameId::fromLiteral("GBufferPass"),
            [&](render::RasterPassBuilder& b, EmptyData&) {
                albedoOut = b.writeColor(0u, albedo);
                depthOut = b.writeDepth(depth);
            },
            [](render::RasterContext&, const EmptyData&) {});

        render::RgTexture hdrLit{};
        const auto lightingPass = graph.addRasterPass<LightingData>(
            core::NameId::fromLiteral("DeferredLightingPass"),
            [&](render::RasterPassBuilder& b, LightingData& d) {
                d.albedo = b.readTexture(albedoOut);
                d.depth = b.readTexture(depthOut, rhi::ImageAspect::Depth);
                d.shadow = b.readTexture(shadowOut, rhi::ImageAspect::Depth);
                hdrLit = b.writeColor(0u, hdr);
            },
            [](render::RasterContext&, const LightingData&) {});

        const auto skyboxPass = graph.addRasterPass<EmptyData>(
            core::NameId::fromLiteral("SkyboxPass"),
            [&](render::RasterPassBuilder& b, EmptyData&) {
                static_cast<void>(b.writeColor(0u, hdrLit, rhi::LoadOp::Load, rhi::StoreOp::Store));
            },
            [](render::RasterContext&, const EmptyData&) {});

        const auto displayPass = graph.addRasterPass<DisplayData>(
            core::NameId::fromLiteral("DisplayDebugAlbedo"),
            [&](render::RasterPassBuilder& b, DisplayData& d) {
                d.albedo = b.readTexture(albedoOut);
                static_cast<void>(b.writeColor(0u, swapTex));
            },
            [](render::RasterContext&, const DisplayData&) {});

        // Side-effect diagnostic probe pass stays alive even without exported outputs.
        const auto sideEffectPass = graph.addComputePass<EmptyData>(
            core::NameId::fromLiteral("DiagSideEffect"),
            [](render::ComputePassBuilder& b, EmptyData&) { b.markSideEffect(); },
            [](render::ComputeContext&, const EmptyData&) {});

        const auto compiled = graph.compile();
        REQUIRE(compiled.has_value());
        CHECK(compiled->alivePasses == 3u);
        CHECK(compiled->culledPasses == 3u);
        CHECK(graph.isPassCulled(shadowPass));
        CHECK_FALSE(graph.isPassCulled(gbufferPass));
        CHECK(graph.isPassCulled(lightingPass));
        CHECK(graph.isPassCulled(skyboxPass));
        CHECK_FALSE(graph.isPassCulled(displayPass));
        CHECK_FALSE(graph.isPassCulled(sideEffectPass));
        // Depth is never read by surviving passes, so inferred usage drops Sampled!
        CHECK(graph.inferredImageUsage(depth) == rhi::ImageUsage::DepthStencilAttachment);
    }
}

TEST_CASE(
    "Dynamic RenderGraph emits exact subresource Sync2 barriers for mixed-mip imports, buffers, "
    "and consecutive read coalescing",
    "[render-graph-subresource-sync2-barriers]") {
    core::FrameLinearArena arena;
    render::RenderGraph graph;
    graph.reset(arena);

    // Import a 3-mip texture where mip 0 starts in ColorAttachment and mip 1 starts in
    // ShaderReadOnly, while mip 2 starts Undefined.
    const rhi::ImageHandle importedMipImg = rhi::ImageHandle::make(10u, 1u);
    const std::array<rhi::SubresourceStateSpan, 2> initSpans{
        rhi::SubresourceStateSpan{
            rhi::SubresourceRange{rhi::ImageAspect::Color, 0u, 1u, 0u, 1u},
            rhi::SubresourceState{
                rhi::ImageLayout::ColorAttachment,
                rhi::PipelineStage::ColorAttachmentOutput,
                rhi::AccessFlags::ColorAttachmentWrite}},
        rhi::SubresourceStateSpan{
            rhi::SubresourceRange{rhi::ImageAspect::Color, 1u, 1u, 0u, 1u},
            rhi::SubresourceState{
                rhi::ImageLayout::ShaderReadOnly,
                rhi::PipelineStage::FragmentShader,
                rhi::AccessFlags::ShaderSampledRead}}};

    const auto bloomTex = graph.importTexture(
        core::NameId::fromLiteral("BloomChain"),
        makeColor2D(128u, 128u, 3u),
        importedMipImg,
        initSpans,
        rhi::ImageLayout::ShaderReadOnly);

    const auto indirectBuf = graph.createBuffer(
        core::NameId::fromLiteral("IndirectDrawBuf"), render::RgBufferDesc{1024u});

    struct CullData {
        render::RgBufferWrite indirect;
    };
    struct DownsampleData {
        render::RgSampledTexture srcMip;
        render::RgIndirectBuffer indirect;
    };
    struct SampleMip1Data {
        render::RgSampledTexture mip1A;
    };

    // Pass 0 (Compute): writes IndirectDrawBuf.
    render::RgBuffer indirectAfterCull{};
    const auto cullPass = graph.addComputePass<CullData>(
        core::NameId::fromLiteral("GpuCull"),
        [&](render::ComputePassBuilder& b, CullData& d) {
            auto res = b.writeBuffer(indirectBuf);
            indirectAfterCull = res.buffer;
            d.indirect = res.token;
        },
        [](render::ComputeContext&, const CullData&) {});

    // Pass 1 (Raster): reads mip 0 (ColorAttachment -> ShaderReadOnly RAW), writes mip 2
    // (Undefined -> ColorAttachment discard), and consumes indirectBuf (ComputeWrite ->
    // DrawIndirect).
    render::RgTexture bloomAfterMip2{};
    const auto mip2Pass = graph.addRasterPass<DownsampleData>(
        core::NameId::fromLiteral("DownsampleMip0To2"),
        [&](render::RasterPassBuilder& b, DownsampleData& d) {
            d.srcMip = b.readTexture(
                bloomTex, rhi::ImageAspect::Color, render::RgSubresourceRange::mip(0u));
            d.indirect = b.useIndirectBuffer(indirectAfterCull);
            bloomAfterMip2 = b.writeColor(
                0u,
                bloomTex,
                rhi::LoadOp::Clear,
                rhi::StoreOp::Store,
                {},
                render::RgSubresourceRange::mip(2u));
        },
        [](render::RasterContext&, const DownsampleData&) {});

    // Pass 2 (Raster SideEffect): reads mip 1 (already ShaderReadOnly -> ZERO barrier!) and mip 2
    // (ColorAttachment -> ShaderReadOnly RAW).
    const auto reader1Pass = graph.addRasterPass<SampleMip1Data>(
        core::NameId::fromLiteral("ReadMip1And2"),
        [&](render::RasterPassBuilder& b, SampleMip1Data& d) {
            d.mip1A = b.readTexture(
                bloomAfterMip2, rhi::ImageAspect::Color, render::RgSubresourceRange::mip(1u));
            static_cast<void>(b.readTexture(
                bloomAfterMip2, rhi::ImageAspect::Color, render::RgSubresourceRange::mip(2u)));
            b.markSideEffect();
        },
        [](render::RasterContext&, const SampleMip1Data&) {});

    // Pass 3: same layout but a new shader stage requires producer visibility extension.
    const auto reader2Pass = graph.addComputePass<SampleMip1Data>(
        core::NameId::fromLiteral("ComputeReadMip2Again"),
        [&](render::ComputePassBuilder& b, SampleMip1Data& d) {
            d.mip1A = b.readTexture(
                bloomAfterMip2, rhi::ImageAspect::Color, render::RgSubresourceRange::mip(2u));
            b.markSideEffect();
        },
        [](render::ComputeContext&, const SampleMip1Data&) {});

    const auto compiled = graph.compile();
    REQUIRE(compiled.has_value());
    CHECK(compiled->alivePasses == 4u);
    CHECK(
        graph.inferredBufferUsage(indirectBuf) ==
        (rhi::BufferUsage::StorageBuffer | rhi::BufferUsage::IndirectBuffer));

    // Pass 0 has no prior barriers.
    CHECK(graph.passImageBarriers(cullPass).empty());
    CHECK(graph.passBufferBarriers(cullPass).empty());

    // Pass 1 must emit:
    // - 1 BufferBarrier: ComputeShader/ShaderStorageWrite -> DrawIndirect/IndirectCommandRead
    // - 2 ImageBarriers: mip 0 (ColorAttachment -> ShaderReadOnly, RAW) and mip 2 (Undefined ->
    // ColorAttachment, discard=true)
    const auto p1BufBars = graph.passBufferBarriers(mip2Pass);
    REQUIRE(p1BufBars.size() == 1u);
    CHECK(p1BufBars[0].srcStage == rhi::PipelineStage::ComputeShader);
    CHECK(p1BufBars[0].srcAccess == rhi::AccessFlags::ShaderStorageWrite);
    CHECK(p1BufBars[0].dstStage == rhi::PipelineStage::DrawIndirect);
    CHECK(p1BufBars[0].dstAccess == rhi::AccessFlags::IndirectCommandRead);

    const auto p1ImgBars = graph.passImageBarriers(mip2Pass);
    REQUIRE(p1ImgBars.size() == 2u);
    CHECK(p1ImgBars[0].range.baseMipLevel == 0u);
    CHECK(p1ImgBars[0].oldLayout == rhi::ImageLayout::ColorAttachment);
    CHECK(p1ImgBars[0].newLayout == rhi::ImageLayout::ShaderReadOnly);
    CHECK_FALSE(p1ImgBars[0].discardContents);

    CHECK(p1ImgBars[1].range.baseMipLevel == 2u);
    CHECK(p1ImgBars[1].oldLayout == rhi::ImageLayout::Undefined);
    CHECK(p1ImgBars[1].newLayout == rhi::ImageLayout::ColorAttachment);
    CHECK(p1ImgBars[1].discardContents);

    // Pass 2: mip 1 was ALREADY ShaderReadOnly -> only mip 2 transitions!
    const auto p2ImgBars = graph.passImageBarriers(reader1Pass);
    REQUIRE(p2ImgBars.size() == 1u);
    CHECK(p2ImgBars[0].range.baseMipLevel == 2u);
    CHECK(p2ImgBars[0].oldLayout == rhi::ImageLayout::ColorAttachment);
    CHECK(p2ImgBars[0].newLayout == rhi::ImageLayout::ShaderReadOnly);

    // Same layout, but the first Compute reader still needs visibility from the color writer.
    const auto extendedRead = graph.passImageBarriers(reader2Pass);
    REQUIRE(extendedRead.size() == 1);
    CHECK(core::hasAny(extendedRead[0].srcAccess, rhi::AccessFlags::ColorAttachmentWrite));
    CHECK(extendedRead[0].dstStage == rhi::PipelineStage::ComputeShader);

    // Epilogue: all 3 mips are already in ShaderReadOnly -> ZERO epilogue barriers!
    CHECK(graph.epilogueImageBarriers().empty());
}

TEST_CASE(
    "Dynamic RenderGraph rejects uninitialized reads, intra-pass conflicts, stale handles, and "
    "dependency cycles",
    "[render-graph-cycle-and-uninit-reject]") {
    core::FrameLinearArena arena;
    render::RenderGraph graph;
    struct Empty {};

    // 1. Uninitialized transient texture read
    {
        arena.reset();
        graph.reset(arena);
        const auto tex =
            graph.createTexture(core::NameId::fromLiteral("UninitTex"), makeColor2D(64u, 64u));
        graph.addRasterPass<Empty>(
            core::NameId::fromLiteral("BadReader"),
            [&](render::RasterPassBuilder& b, Empty&) {
                static_cast<void>(b.readTexture(tex));
                b.markSideEffect();
            },
            [](render::RasterContext&, const Empty&) {});
        const auto res = graph.compile();
        REQUIRE_FALSE(res.has_value());
        CHECK(res.error().category == core::ErrorCategory::InvalidState);
    }

    // 2. Uninitialized transient buffer read
    {
        arena.reset();
        graph.reset(arena);
        const auto buf =
            graph.createBuffer(core::NameId::fromLiteral("UninitBuf"), render::RgBufferDesc{256u});
        graph.addComputePass<Empty>(
            core::NameId::fromLiteral("BadBufReader"),
            [&](render::ComputePassBuilder& b, Empty&) {
                static_cast<void>(b.readBuffer(buf));
                b.markSideEffect();
            },
            [](render::ComputeContext&, const Empty&) {});
        const auto res = graph.compile();
        REQUIRE_FALSE(res.has_value());
        CHECK(res.error().category == core::ErrorCategory::InvalidState);
    }

    // 3. Intra-pass read/write conflict on overlapping subresource
    {
        arena.reset();
        graph.reset(arena);
        const auto tex =
            graph.createTexture(core::NameId::fromLiteral("ConflictTex"), makeColor2D(64u, 64u));
        render::RgTexture written{};
        graph.addRasterPass<Empty>(
            core::NameId::fromLiteral("Init"),
            [&](render::RasterPassBuilder& b, Empty&) { written = b.writeColor(0u, tex); },
            [](render::RasterContext&, const Empty&) {});
        graph.addRasterPass<Empty>(
            core::NameId::fromLiteral("SelfConflict"),
            [&](render::RasterPassBuilder& b, Empty&) {
                static_cast<void>(b.readTexture(written));
                static_cast<void>(b.writeColor(0u, written));
                b.markSideEffect();
            },
            [](render::RasterContext&, const Empty&) {});
        const auto res = graph.compile();
        REQUIRE_FALSE(res.has_value());
        CHECK(res.error().category == core::ErrorCategory::InvalidArguments);
    }

    // 4. Stale handle from prior frame generation rejected
    {
        arena.reset();
        graph.reset(arena);
        const auto oldFrameTex =
            graph.createTexture(core::NameId::fromLiteral("OldTex"), makeColor2D(64u, 64u));
        arena.reset();
        graph.reset(arena);
        graph.addRasterPass<Empty>(
            core::NameId::fromLiteral("UseStale"),
            [&](render::RasterPassBuilder& b, Empty&) {
                static_cast<void>(b.writeColor(0u, oldFrameTex));
                b.markSideEffect();
            },
            [](render::RasterContext&, const Empty&) {});
        const auto res = graph.compile();
        REQUIRE_FALSE(res.has_value());
        CHECK(res.error().category == core::ErrorCategory::InvalidArguments);
    }

    // 5. Dependency cycle rejected with InvalidState
    {
        arena.reset();
        graph.reset(arena);
        const auto pA = graph.addComputePass<Empty>(
            core::NameId::fromLiteral("PassA"),
            [](render::ComputePassBuilder& b, Empty&) { b.markSideEffect(); },
            [](render::ComputeContext&, const Empty&) {});
        const auto pB = graph.addComputePass<Empty>(
            core::NameId::fromLiteral("PassB"),
            [](render::ComputePassBuilder& b, Empty&) { b.markSideEffect(); },
            [](render::ComputeContext&, const Empty&) {});
        graph.addDependency(pA, pB);
        graph.addDependency(pB, pA);
        const auto res = graph.compile();
        REQUIRE_FALSE(res.has_value());
        CHECK(res.error().category == core::ErrorCategory::InvalidState);
    }
}

TEST_CASE(
    "Dynamic RenderGraph performs zero global heap allocations during steady-state build and "
    "compile",
    "[render-graph-zero-heap-steady-state]") {
    core::FrameLinearArena arena(256u * 1024u, core::MemoryTag::RenderWorld);
    render::RenderGraph graph;

    auto buildAndCompileFrame = [&]() -> std::expected<render::RgCompileStats, core::Error> {
        arena.reset();
        graph.reset(arena);

        const auto shadow =
            graph.createTexture(core::NameId::fromLiteral("Shadow"), makeDepth2D(1024u, 1024u));
        const auto albedo =
            graph.createTexture(core::NameId::fromLiteral("Albedo"), makeColor2D(1280u, 720u));
        const auto normal =
            graph.createTexture(core::NameId::fromLiteral("Normal"), makeColor2D(1280u, 720u));
        const auto depth =
            graph.createTexture(core::NameId::fromLiteral("Depth"), makeDepth2D(1280u, 720u));
        const auto hdr =
            graph.createTexture(core::NameId::fromLiteral("Hdr"), makeColor2D(1280u, 720u));
        const auto indirect =
            graph.createBuffer(core::NameId::fromLiteral("Indirect"), render::RgBufferDesc{4096u});

        const rhi::ImageHandle fakeOut = rhi::ImageHandle::make(77u, 1u);
        const rhi::SubresourceStateSpan initSpan{
            rhi::SubresourceRange{rhi::ImageAspect::Color, 0u, 1u, 0u, 1u},
            rhi::SubresourceState{rhi::ImageLayout::Undefined}};
        const auto outTex = graph.importTexture(
            core::NameId::fromLiteral("Swapchain"),
            makeColor2D(1280u, 720u),
            fakeOut,
            std::span{&initSpan, 1u},
            rhi::ImageLayout::PresentSrc);

        // Intentionally capture >64 bytes in a lambda to verify Arena-hosted closures never fall
        // back to std::function heap allocations.
        std::array<float, 24> largeCapture{};
        largeCapture[0] = 1.25F;

        struct CullD {
            render::RgBufferWrite out;
        };
        struct GBufferD {
            render::RgIndirectBuffer ind;
        };
        struct LightD {
            render::RgSampledTexture a;
            render::RgSampledTexture n;
            render::RgSampledTexture d;
            render::RgSampledTexture s;
        };
        struct DispD {
            render::RgSampledTexture hdr;
        };

        render::RgBuffer indV{};
        graph.addComputePass<CullD>(
            core::NameId::fromLiteral("Cull"),
            [&](render::ComputePassBuilder& b, CullD& d) {
                auto r = b.writeBuffer(indirect);
                indV = r.buffer;
                d.out = r.token;
            },
            [largeCapture](render::ComputeContext&, const CullD&) {
                static_cast<void>(largeCapture[0]);
            });

        render::RgTexture shV{};
        graph.addRasterPass<GBufferD>(
            core::NameId::fromLiteral("Shadow"),
            [&](render::RasterPassBuilder& b, GBufferD& d) {
                d.ind = b.useIndirectBuffer(indV);
                shV = b.writeDepth(shadow);
            },
            [largeCapture](render::RasterContext&, const GBufferD&) {
                static_cast<void>(largeCapture[0]);
            });

        render::RgTexture albV{}, nrmV{}, depV{};
        graph.addRasterPass<GBufferD>(
            core::NameId::fromLiteral("GBuffer"),
            [&](render::RasterPassBuilder& b, GBufferD& d) {
                d.ind = b.useIndirectBuffer(indV);
                albV = b.writeColor(0u, albedo);
                nrmV = b.writeColor(1u, normal);
                depV = b.writeDepth(depth);
            },
            [largeCapture](render::RasterContext&, const GBufferD&) {
                static_cast<void>(largeCapture[0]);
            });

        render::RgTexture hdrV{};
        graph.addRasterPass<LightD>(
            core::NameId::fromLiteral("Lighting"),
            [&](render::RasterPassBuilder& b, LightD& d) {
                d.a = b.readTexture(albV);
                d.n = b.readTexture(nrmV);
                d.d = b.readTexture(depV, rhi::ImageAspect::Depth);
                d.s = b.readTexture(shV, rhi::ImageAspect::Depth);
                hdrV = b.writeColor(0u, hdr);
            },
            [largeCapture](render::RasterContext&, const LightD&) {
                static_cast<void>(largeCapture[0]);
            });

        // Exercise RenderGraph::copyToFrame() (empty, non-empty, named, repeated) inside the
        // zero-heap-allocation steady-state loop.
        const std::array<render::SceneDrawCommand, 2> steadyDraws{{
            render::SceneDrawCommand{3u, 1u, 0u, 0, 0u},
            render::SceneDrawCommand{6u, 1u, 3u, 0, 1u},
        }};
        const auto emptyCopy = graph.copyToFrame<render::SceneDrawCommand>({}, "SteadyEmpty");
        const auto drawsCopyA =
            graph.copyToFrame<render::SceneDrawCommand>(steadyDraws, "SteadyGBuffer");
        const auto drawsCopyB =
            graph.copyToFrame<render::SceneDrawCommand>(steadyDraws, "SteadyShadow");
        if (!emptyCopy.has_value() || !drawsCopyA.has_value() || !drawsCopyB.has_value()) {
            return std::unexpected(
                core::Error{
                    core::ErrorCategory::OutputFailed,
                    core::ErrorStage::Output,
                    "copyToFrame failed in steady-state test"});
        }

        graph.addRasterPass<DispD>(
            core::NameId::fromLiteral("Display"),
            [&](render::RasterPassBuilder& b, DispD& d) {
                d.hdr = b.readTexture(hdrV);
                static_cast<void>(b.writeColor(0u, outTex));
            },
            [largeCapture](render::RasterContext&, const DispD&) {
                static_cast<void>(largeCapture[0]);
            });

        return graph.compile();
    };

    // Warmup frame 0 initializes arena resident page.
    const auto warmup = buildAndCompileFrame();
    REQUIRE(warmup.has_value());
    const std::size_t warmedCapacity = arena.capacityBytes();
    REQUIRE(warmedCapacity > 0u);

    // Steady-state 100 frames MUST allocate zero global heap blocks and zero new arena pages.
    std::uint64_t steadyAllocs = 0u;
    {
        ScopedHeapCounter counter;
        for (int frame = 0; frame < 100; ++frame) {
            const auto res = buildAndCompileFrame();
            if (!res.has_value() || res->alivePasses != 5u) {
                steadyAllocs = 999999u;
                break;
            }
        }
        steadyAllocs = counter.count();
    }
    CHECK(steadyAllocs == 0u);
    CHECK(arena.capacityBytes() == warmedCapacity);
}

TEST_CASE(
    "Dynamic RenderGraph executes Compute -> Raster -> Same-Frame Reuse -> Transfer Readback on "
    "Heap 1.4 and Set 1.3 with clean rollback",
    "[render-graph-gpu-exec-and-rollback]") {
    auto runBackendCheck = [](const std::string& runName,
                              rhi::BindingBackendPreference pref,
                              std::array<std::uint8_t, 4>& outPixel,
                              std::array<float, 4>& outBufVec) {
        auto harness = RgGpuHarness::open(runName, pref);
        rhi::Device& dev = *harness.device;

        // Default Auto on Vulkan 1.4 GPU prefers VK_EXT_descriptor_heap.
        if (pref == rhi::BindingBackendPreference::Auto && dev.caps().descriptorHeap.has_value()) {
            CHECK(dev.binding().backend() == rhi::BindingBackend::DescriptorHeap14);
        } else if (pref == rhi::BindingBackendPreference::DescriptorSet13) {
            CHECK(dev.binding().backend() == rhi::BindingBackend::DescriptorSet13);
        }

        // Prepare stage through narrow PassPrepareContext.
        render::PassPrepareContext prep(dev);
        REQUIRE(prep.shaders().loadManifest(fs::path(AR_TEST_SHADER_DIR)).has_value());

        const auto compShader =
            prep.shaders().getOrLoad(core::NameId::fromLiteral("rhi_bindless_parity.comp"));
        const auto vertShader =
            prep.shaders().getOrLoad(core::NameId::fromLiteral("rhi_offscreen_quad.vert"));
        const auto fragShader =
            prep.shaders().getOrLoad(core::NameId::fromLiteral("rhi_display_parity.frag"));
        REQUIRE(compShader.has_value());
        REQUIRE(vertShader.has_value());
        REQUIRE(fragShader.has_value());

        rhi::ComputePipelineDesc cpd{};
        cpd.computeShader = *compShader;
        const auto compPso = prep.pipelines().getOrCreateComputePipeline(cpd);
        REQUIRE(compPso.has_value());

        rhi::GraphicsPipelineDesc gpd{};
        gpd.vertexShader = *vertShader;
        gpd.fragmentShader = *fragShader;
        gpd.colorFormats[0] = rhi::Format::Rgba8Unorm;
        gpd.colorFormatCount = 1u;
        gpd.raster.cullMode = rhi::CullMode::None;
        gpd.depthStencil.depthTestEnable = false;
        gpd.depthStencil.depthWriteEnable = false;
        const auto dispPso = prep.pipelines().getOrCreateGraphicsPipeline(gpd);
        REQUIRE(dispPso.has_value());

        const rhi::SamplerHandle linearSampler =
            prep.samplers().preset(rhi::SamplerPreset::LinearClamp);
        REQUIRE(linearSampler.valid());
        const auto linearSamplerReg = prep.binding().registerSampler(linearSampler);
        REQUIRE(linearSamplerReg.has_value());
        const std::uint32_t samplerSlot = linearSamplerReg->shaderIndex;

        // Persistent inputs: 1x1 RGBA8 source texture (0.5, 0.25, 0.75, 1.0) + UBO + GpuToCpu
        // readbacks.
        rhi::ImageDesc srcImgDesc{};
        srcImgDesc.format = rhi::Format::Rgba8Unorm;
        srcImgDesc.width = 4u;
        srcImgDesc.height = 4u;
        srcImgDesc.usage = rhi::ImageUsage::TransferDst | rhi::ImageUsage::Sampled;
        const auto srcImg = dev.images().create(srcImgDesc);
        REQUIRE(srcImg.has_value());

        rhi::BufferDesc uploadBufDesc{};
        uploadBufDesc.size = 4u * 4u * 4u;
        uploadBufDesc.usage = rhi::BufferUsage::TransferSrc;
        uploadBufDesc.memory = rhi::MemoryDomain::CpuToGpu;
        const auto srcUploadBuf = dev.buffers().create(uploadBufDesc);
        REQUIRE(srcUploadBuf.has_value());
        std::array<std::uint8_t, 64> srcPixels{};
        for (std::size_t i = 0u; i < 16u; ++i) {
            srcPixels[i * 4u + 0u] = 128u;
            srcPixels[i * 4u + 1u] = 64u;
            srcPixels[i * 4u + 2u] = 192u;
            srcPixels[i * 4u + 3u] = 255u;
        }
        REQUIRE(dev.buffers()
                    .write(*srcUploadBuf, 0u, std::as_bytes(std::span{srcPixels}))
                    .has_value());

        rhi::BufferDesc uboDesc{};
        uboDesc.size = sizeof(ParityUniform);
        uboDesc.usage = rhi::BufferUsage::UniformBuffer;
        uboDesc.memory = rhi::MemoryDomain::CpuToGpu;
        const auto uboBuf = dev.buffers().create(uboDesc);
        REQUIRE(uboBuf.has_value());
        const ParityUniform uboVal{{0.8F, 1.0F, 0.5F, 1.0F}, {0.1F, 0.2F, 0.05F, 0.0F}};
        REQUIRE(
            dev.buffers().write(*uboBuf, 0u, std::as_bytes(std::span{&uboVal, 1u})).has_value());

        rhi::BufferDesc rbImgDesc{};
        rbImgDesc.size = 4u * 4u * 4u;
        rbImgDesc.usage = rhi::BufferUsage::TransferDst;
        rbImgDesc.memory = rhi::MemoryDomain::GpuToCpu;
        const auto rbImgBuf = dev.buffers().create(rbImgDesc);
        REQUIRE(rbImgBuf.has_value());

        rhi::BufferDesc rbVecDesc{};
        rbVecDesc.size = 16u;
        rbVecDesc.usage = rhi::BufferUsage::TransferDst;
        rbVecDesc.memory = rhi::MemoryDomain::GpuToCpu;
        const auto rbVecBuf = dev.buffers().create(rbVecDesc);
        REQUIRE(rbVecBuf.has_value());

        // External target image to verify submitted-state publication & rollback preservation.
        rhi::ImageDesc extImgDesc{};
        extImgDesc.format = rhi::Format::Rgba8Unorm;
        extImgDesc.width = 4u;
        extImgDesc.height = 4u;
        extImgDesc.usage = rhi::ImageUsage::ColorAttachment | rhi::ImageUsage::Sampled |
                           rhi::ImageUsage::TransferSrc;
        const auto extOutImg = dev.images().create(extImgDesc);
        REQUIRE(extOutImg.has_value());

        auto cmdRes = dev.createCommandContext(rhi::QueueType::Graphics);
        REQUIRE(cmdRes.has_value());
        rhi::CommandContext& cmd = **cmdRes;

        // Upload initial source image via a single setup transfer graph.
        core::FrameLinearArena arena(256u * 1024u, core::MemoryTag::RenderWorld);
        render::RenderGraph graph;
        render::TransientBindingCache bindingCache;

        {
            REQUIRE(dev.beginFrame().has_value());
            arena.reset();
            graph.reset(arena);
            const auto rgUpload = graph.importBuffer(
                core::NameId::fromLiteral("SrcUpload"), dev.buffers(), *srcUploadBuf);
            const auto rgSrc = graph.importTexture(
                core::NameId::fromLiteral("SrcTex"),
                dev.images(),
                *srcImg,
                rhi::ImageLayout::ShaderReadOnly);

            struct UpData {
                render::RgTransferBuffer src;
                render::RgTransferTexture dst;
            };
            graph.addTransferPass<UpData>(
                core::NameId::fromLiteral("UploadSrc"),
                [&](render::TransferPassBuilder& b, UpData& d) {
                    d.src = b.readBuffer(rgUpload);
                    d.dst = b.writeTexture(rgSrc).token;
                },
                [](render::TransferContext& ctx, const UpData& d) {
                    const rhi::BufferImageCopyRegion region{
                        0u, 0u, 0u, rhi::ImageAspect::Color, 0u, 0u, 1u, {0, 0, 0}, {4u, 4u, 1u}};
                    ctx.copyBufferToImage(d.src, d.dst, std::span{&region, 1u});
                });
            REQUIRE(graph.compile().has_value());
            const auto sp = graph.executeAndSubmit(dev, cmd, bindingCache);
            REQUIRE(sp.has_value());

            dev.endFrame(*sp);
            REQUIRE(dev.queues().wait(*sp).has_value());
        }

        // Run 3 steady frames: Compute -> Raster (writes transient) -> Raster (same-frame reuse of
        // identical spec transient!) -> Transfer Readback.
        std::uint64_t cacheMissesAfterFrame0 = 0u;
        for (int frame = 0; frame < 3; ++frame) {
            REQUIRE(dev.beginFrame().has_value());
            arena.reset();
            graph.reset(arena);

            const auto rgSrc =
                graph.importTexture(core::NameId::fromLiteral("SrcTex"), dev.images(), *srcImg);
            const auto rgUbo =
                graph.importBuffer(core::NameId::fromLiteral("ParityUbo"), dev.buffers(), *uboBuf);
            const auto rgExtOut = graph.importTexture(
                core::NameId::fromLiteral("ExtOut"),
                dev.images(),
                *extOutImg,
                rhi::ImageLayout::ShaderReadOnly);
            const auto rgRbImg = graph.importBuffer(
                core::NameId::fromLiteral("RbImg"),
                dev.buffers(),
                *rbImgBuf,
                {},
                render::RgBufferSyncState{rhi::PipelineStage::Host, rhi::AccessFlags::HostRead});
            const auto rgRbVec = graph.importBuffer(
                core::NameId::fromLiteral("RbVec"),
                dev.buffers(),
                *rbVecBuf,
                {},
                render::RgBufferSyncState{rhi::PipelineStage::Host, rhi::AccessFlags::HostRead});

            render::RgTextureDesc smallRgba{};
            smallRgba.format = rhi::Format::Rgba8Unorm;
            smallRgba.width = 4u;
            smallRgba.height = 4u;

            const auto compStorageImg =
                graph.createTexture(core::NameId::fromLiteral("CompOutImg"), smallRgba);
            const auto compStorageBuf = graph.createBuffer(
                core::NameId::fromLiteral("CompOutBuf"), render::RgBufferDesc{16u});
            // Two identical-spec transients with disjoint lifetimes to exercise same-frame reuse.
            const auto tmpColorA =
                graph.createTexture(core::NameId::fromLiteral("TmpColorA"), smallRgba);
            const auto tmpColorB =
                graph.createTexture(core::NameId::fromLiteral("TmpColorB"), smallRgba);

            struct CompD {
                render::RgSampledTexture src;
                render::RgStorageTexture dstImg;
                render::RgBufferWrite dstBuf;
                render::RgBufferRead ubo;
            };
            render::RgTexture compImgOut{};
            render::RgBuffer compBufOut{};
            graph.addComputePass<CompD>(
                core::NameId::fromLiteral("ComputeShade"),
                [&](render::ComputePassBuilder& b, CompD& d) {
                    d.src = b.readTexture(rgSrc);
                    d.ubo = b.readBuffer(rgUbo, true);
                    auto iw = b.writeStorageTexture(compStorageImg);
                    compImgOut = iw.texture;
                    d.dstImg = iw.token;
                    auto bw = b.writeBuffer(compStorageBuf);
                    compBufOut = bw.buffer;
                    d.dstBuf = bw.token;
                },
                [compPso = *compPso, samplerSlot](render::ComputeContext& ctx, const CompD& d) {
                    ParityComputePush pc{};
                    pc.sampledImageSlot = ctx.sampledSlot(d.src);
                    pc.storageImageSlot = ctx.storageSlot(d.dstImg);
                    pc.storageBufferSlot = ctx.bufferSlot(d.dstBuf);
                    pc.uniformBufferSlot = ctx.bufferSlot(d.ubo);
                    pc.samplerSlot = samplerSlot;
                    pc.outputIndex = 0u;
                    pc.uvX = 0.5F;
                    pc.uvY = 0.5F;
                    ctx.bindPipeline(compPso);
                    ctx.pushConstants(pc);
                    ctx.dispatch(1u, 1u, 1u);
                });

            struct DispD {
                render::RgSampledTexture inTex;
            };
            render::RgTexture tmpAOut{};
            graph.addRasterPass<DispD>(
                core::NameId::fromLiteral("RasterStage1"),
                [&](render::RasterPassBuilder& b, DispD& d) {
                    d.inTex = b.readTexture(compImgOut);
                    tmpAOut = b.writeColor(0u, tmpColorA);
                },
                [dispPso = *dispPso, samplerSlot](render::RasterContext& ctx, const DispD& d) {
                    gpu::DisplayPushParams pc{};
                    pc.hdrImageSlot = ctx.sampledSlot(d.inTex);
                    pc.linearSamplerSlot = samplerSlot;
                    pc.exposureScale = 1.0F;
                    pc.gamma = 0.0F;
                    ctx.bindPipeline(dispPso);
                    ctx.pushConstants(pc);
                    ctx.draw(3u);
                });

            struct CopyA {
                render::RgTransferTexture image;
                render::RgTransferBuffer buffer;
            };
            graph.addTransferPass<CopyA>(
                core::NameId::fromLiteral("ReadAForUsageParity"),
                [&](render::TransferPassBuilder& b, CopyA& d) {
                    d.image = b.readTexture(tmpAOut);
                    d.buffer = b.writeBuffer(rgRbImg).token;
                    b.markSideEffect();
                },
                [](render::TransferContext& ctx, const CopyA& d) {
                    const rhi::BufferImageCopyRegion region{
                        0, 0, 0, rhi::ImageAspect::Color, 0, 0, 1, {0, 0, 0}, {4, 4, 1}};
                    ctx.copyImageToBuffer(d.image, d.buffer, std::span{&region, 1u});
                });

            render::RgTexture extWritten{};
            graph.addRasterPass<DispD>(
                core::NameId::fromLiteral("RasterStage2"),
                [&](render::RasterPassBuilder& b, DispD& d) {
                    d.inTex = b.readTexture(tmpAOut);
                    // The shader really samples in Fragment. A second legal Vertex declaration
                    // must not erase that outstanding reader before physical reuse.
                    (void)b.readTexture(
                        tmpAOut,
                        rhi::ImageAspect::Color,
                        render::RgSubresourceRange::all(),
                        rhi::ShaderStage::Vertex);
                    extWritten = b.writeColor(0u, rgExtOut);
                },
                [dispPso = *dispPso, samplerSlot](render::RasterContext& ctx, const DispD& d) {
                    gpu::DisplayPushParams pc{};
                    pc.hdrImageSlot = ctx.sampledSlot(d.inTex);
                    pc.linearSamplerSlot = samplerSlot;
                    pc.exposureScale = 1.0F;
                    pc.gamma = 0.0F;
                    ctx.bindPipeline(dispPso);
                    ctx.pushConstants(pc);
                    ctx.draw(3u);
                });

            // Disjoint pass using tmpColorB (identical usage & desc to tmpColorA, reuses pool
            // slot).
            render::RgTexture tmpBOut{};
            graph.addRasterPass<DispD>(
                core::NameId::fromLiteral("RasterReuseSameFrame"),
                [&](render::RasterPassBuilder& b, DispD& d) {
                    d.inTex = b.readTexture(extWritten);
                    tmpBOut = b.writeColor(0u, tmpColorB);
                },
                [dispPso = *dispPso, samplerSlot](render::RasterContext& ctx, const DispD& d) {
                    gpu::DisplayPushParams pc{};
                    pc.hdrImageSlot = ctx.sampledSlot(d.inTex);
                    pc.linearSamplerSlot = samplerSlot;
                    pc.exposureScale = 1.0F;
                    pc.gamma = 0.0F;
                    ctx.bindPipeline(dispPso);
                    ctx.pushConstants(pc);
                    ctx.draw(3u);
                });

            graph.addRasterPass<DispD>(
                core::NameId::fromLiteral("ReadBForUsageParity"),
                [&](render::RasterPassBuilder& b, DispD& d) {
                    d.inTex = b.readTexture(tmpBOut);
                    b.markSideEffect();
                },
                [](render::RasterContext&, const DispD&) {});

            struct ReadbackD {
                render::RgTransferTexture srcImg;
                render::RgTransferBuffer dstImgBuf;
                render::RgTransferBuffer srcVecBuf;
                render::RgTransferBuffer dstVecBuf;
            };
            graph.addTransferPass<ReadbackD>(
                core::NameId::fromLiteral("ReadbackOutputs"),
                [&](render::TransferPassBuilder& b, ReadbackD& d) {
                    d.srcImg = b.readTexture(tmpBOut);
                    d.dstImgBuf = b.writeBuffer(rgRbImg).token;
                    d.srcVecBuf = b.readBuffer(compBufOut);
                    d.dstVecBuf = b.writeBuffer(rgRbVec).token;
                },
                [](render::TransferContext& ctx, const ReadbackD& d) {
                    const rhi::BufferImageCopyRegion imgReg{
                        0u, 0u, 0u, rhi::ImageAspect::Color, 0u, 0u, 1u, {0, 0, 0}, {4u, 4u, 1u}};
                    ctx.copyImageToBuffer(d.srcImg, d.dstImgBuf, std::span{&imgReg, 1u});
                    const rhi::BufferCopyRegion bufReg{0u, 0u, 16u};
                    ctx.copyBuffer(d.srcVecBuf, d.dstVecBuf, std::span{&bufReg, 1u});
                });

            const auto compiled = graph.compile();
            REQUIRE(compiled.has_value());
            CHECK(compiled->alivePasses == 7u);
            CHECK(graph.inferredImageUsage(tmpColorA) == graph.inferredImageUsage(tmpColorB));
            CHECK(
                graph.textureLifetime(tmpColorA).lastAlivePass <
                graph.textureLifetime(tmpColorB).firstAlivePass);
            const auto imageHits = dev.transientImages().cacheHits();

            const auto sp = graph.executeAndSubmit(dev, cmd, bindingCache);
            REQUIRE(sp.has_value());
            CHECK(dev.transientImages().cacheHits() > imageHits);
            dev.endFrame(*sp);
            REQUIRE(dev.queues().wait(*sp).has_value());

            if (frame == 0) {
                cacheMissesAfterFrame0 = bindingCache.cacheMisses();
            } else {
                // Steady frames reuse cached transient views & slots with zero new registrations.
                CHECK(bindingCache.cacheMisses() == cacheMissesAfterFrame0);
                CHECK(bindingCache.cacheHits() > 0u);
            }
            CHECK(dev.transientImages().activeCheckoutCount() == 0u);
            CHECK(dev.transientBuffers().activeCheckoutCount() == 0u);
        }

        // Verify readback outputs.
        REQUIRE(dev.buffers().invalidate(*rbImgBuf).has_value());
        REQUIRE(dev.buffers().invalidate(*rbVecBuf).has_value());
        std::array<std::uint8_t, 64> imgOut{};
        REQUIRE(dev.buffers()
                    .read(*rbImgBuf, 0u, std::as_writable_bytes(std::span{imgOut}))
                    .has_value());
        outPixel = {imgOut[0], imgOut[1], imgOut[2], imgOut[3]};
        REQUIRE(dev.buffers()
                    .read(*rbVecBuf, 0u, std::as_writable_bytes(std::span{outBufVec}))
                    .has_value());
        CHECK(std::fabs(outBufVec[0] - (0.50196F * 0.8F + 0.1F)) < 0.02F);
        CHECK(std::fabs(outBufVec[1] - (0.25098F * 1.0F + 0.2F)) < 0.02F);
        CHECK(std::fabs(outBufVec[2] - (0.75294F * 0.5F + 0.05F)) < 0.02F);
        CHECK(outPixel[0] > 20u);
        CHECK(outPixel[3] == 255u);

        // Verify committed external image state is ShaderReadOnly after frame 2.
        const auto preRollbackState =
            dev.images().querySubresourceState(*extOutImg, rhi::ImageAspect::Color, 0u, 0u);
        REQUIRE(preRollbackState.has_value());
        CHECK(preRollbackState->layout == rhi::ImageLayout::ShaderReadOnly);

        // Rollback test: inject a cross-pass token misuse during Record -> executeAndSubmit MUST
        // fail cleanly, discard uncommitted ImageStateDeltas, and return all transient checkouts.
        {
            REQUIRE(dev.beginFrame().has_value());
            arena.reset();
            graph.reset(arena);

            const auto rgExt = graph.importTexture(
                core::NameId::fromLiteral("ExtOut"),
                dev.images(),
                *extOutImg,
                rhi::ImageLayout::ColorAttachment);
            render::RgTextureDesc smallDesc{};
            smallDesc.format = rhi::Format::Rgba8Unorm;
            smallDesc.width = 4u;
            smallDesc.height = 4u;
            const auto tmpTex =
                graph.createTexture(core::NameId::fromLiteral("TmpRollback"), smallDesc);

            render::RgSampledTexture stolenToken{};
            struct DummyD {};
            render::RgTexture tmpWritten{};
            graph.addRasterPass<DummyD>(
                core::NameId::fromLiteral("Pass1Init"),
                [&](render::RasterPassBuilder& b, DummyD&) {
                    tmpWritten = b.writeColor(0u, tmpTex);
                    stolenToken = b.readTexture(rgExt);
                },
                [](render::RasterContext&, const DummyD&) {});

            graph.addRasterPass<DummyD>(
                core::NameId::fromLiteral("Pass2CrossPassToken"),
                [&](render::RasterPassBuilder& b, DummyD&) {
                    static_cast<void>(b.readTexture(tmpWritten));
                    static_cast<void>(b.writeColor(0u, rgExt));
                },
                [stolenToken](render::RasterContext& ctx, const DummyD&) {
                    // Deliberately pass Pass1's token into Pass2's context!
                    static_cast<void>(ctx.sampledSlot(stolenToken));
                });

            REQUIRE(graph.compile().has_value());
            const auto failed = graph.executeAndSubmit(dev, cmd, bindingCache);
            REQUIRE_FALSE(failed.has_value());
            CHECK(failed.error().category == core::ErrorCategory::InvalidArguments);
            CHECK_FALSE(cmd.isRecording());
            CHECK(dev.transientImages().activeCheckoutCount() == 0u);
            CHECK(dev.transientBuffers().activeCheckoutCount() == 0u);

            // External image state MUST remain ShaderReadOnly (uncommitted transition discarded).
            const auto postRollbackState =
                dev.images().querySubresourceState(*extOutImg, rhi::ImageAspect::Color, 0u, 0u);
            REQUIRE(postRollbackState.has_value());
            CHECK(postRollbackState->layout == rhi::ImageLayout::ShaderReadOnly);
        }

        REQUIRE(dev.waitIdle().has_value());
        bindingCache.clear(dev.binding());
        dev.binding().unregister(linearSamplerReg->handle);
        REQUIRE(dev.images().destroy(*srcImg).has_value());
        REQUIRE(dev.images().destroy(*extOutImg).has_value());
        REQUIRE(dev.buffers().destroy(*srcUploadBuf).has_value());
        REQUIRE(dev.buffers().destroy(*uboBuf).has_value());
        REQUIRE(dev.buffers().destroy(*rbImgBuf).has_value());
        REQUIRE(dev.buffers().destroy(*rbVecBuf).has_value());
        harness.closeAndVerifyClean();
    };

    std::array<std::uint8_t, 4> heapPixel{};
    std::array<float, 4> heapVec{};
    runBackendCheck("rg-v2-auto-heap", rhi::BindingBackendPreference::Auto, heapPixel, heapVec);

    std::array<std::uint8_t, 4> setPixel{};
    std::array<float, 4> setVec{};
    runBackendCheck(
        "rg-v2-set13", rhi::BindingBackendPreference::DescriptorSet13, setPixel, setVec);

    // Byte-for-byte parity between Vulkan 1.4 Descriptor Heap (Auto default) and Vulkan 1.3 Set!
    CHECK(heapPixel == setPixel);
    for (std::size_t i = 0u; i < 4u; ++i) {
        CHECK(std::fabs(heapVec[i] - setVec[i]) < 1e-5F);
    }
}

TEST_CASE(
    "Reuse sources retain outstanding readers per subresource and buffer",
    "[render-graph-subresource-sync2-barriers]") {
    core::FrameLinearArena arena;
    render::RenderGraph graph;
    graph.reset(arena);
    auto desc = makeColor2D(8, 8, 2);
    desc.arrayLayers = 2;
    auto tex = graph.createTexture(core::NameId::fromLiteral("AliasSource"), desc);
    auto buf =
        graph.createBuffer(core::NameId::fromLiteral("AliasBuffer"), render::RgBufferDesc{64});
    struct Empty {};
    CHECK(graph.textureReuseSources(tex).empty());
    graph.addComputePass<Empty>(
        core::NameId::fromLiteral("Initialize"),
        [&](render::ComputePassBuilder& b, Empty&) {
            tex = b.writeStorageTexture(tex, render::RgSubresourceRange::all()).texture;
            buf = b.writeBuffer(buf).buffer;
        },
        [](render::ComputeContext&, const Empty&) {});
    graph.addRasterPass<Empty>(
        core::NameId::fromLiteral("IndependentReadScopes"),
        [&](render::RasterPassBuilder& b, Empty&) {
            (void)b.readTexture(
                tex,
                rhi::ImageAspect::Color,
                render::RgSubresourceRange::mip(0, 0, 1),
                rhi::ShaderStage::Fragment);
            (void)b.readTexture(
                tex,
                rhi::ImageAspect::Color,
                render::RgSubresourceRange::mip(0, 0, 1),
                rhi::ShaderStage::Vertex);
            (void)b.readTexture(
                tex,
                rhi::ImageAspect::Color,
                render::RgSubresourceRange::mip(1, 1, 1),
                rhi::ShaderStage::Vertex);
            (void)b.readBuffer(buf, rhi::ShaderStage::Fragment);
            (void)b.readBuffer(buf, rhi::ShaderStage::Vertex);
            b.markSideEffect();
        },
        [](render::RasterContext&, const Empty&) {});
    REQUIRE(graph.compile());
    const auto scopes = graph.textureReuseSources(tex);
    REQUIRE(scopes.size() == 4);
    CHECK(
        scopes[0].stage == (rhi::PipelineStage::FragmentShader | rhi::PipelineStage::VertexShader));
    CHECK(scopes[0].access == rhi::AccessFlags::None);
    CHECK(
        scopes[1].stage ==
        rhi::PipelineStage::ComputeShader); // untouched mip0/layer1 write remains pending
    CHECK(scopes[1].access == rhi::AccessFlags::ShaderStorageWrite);
    CHECK(scopes[2].access == rhi::AccessFlags::ShaderStorageWrite); // mip1/layer0
    CHECK(scopes[3].stage == rhi::PipelineStage::VertexShader);
    CHECK(scopes[3].access == rhi::AccessFlags::None);
    CHECK(
        graph.bufferReuseSource(buf).stage ==
        (rhi::PipelineStage::FragmentShader | rhi::PipelineStage::VertexShader));
    CHECK(graph.bufferReuseSource(buf).access == rhi::AccessFlags::None);
    arena.reset();
    graph.reset(arena);
    CHECK(graph.textureReuseSources(tex).empty());
}

TEST_CASE(
    "Physical reuse preserves delayed mip/layer dependencies through multiple owners",
    "[render-graph-gpu-exec-and-rollback]") {
    for (auto backend :
         {rhi::BindingBackendPreference::Auto, rhi::BindingBackendPreference::DescriptorSet13}) {
        auto h = RgGpuHarness::open(
            backend == rhi::BindingBackendPreference::Auto ? "alias-mips-heap" : "alias-mips-set",
            backend);
        auto& dev = *h.device;
        REQUIRE(dev.beginFrame());
        core::FrameLinearArena arena;
        render::RenderGraph graph;
        graph.reset(arena);
        render::TransientBindingCache cache;
        auto command = dev.createCommandContext();
        REQUIRE(command);
        auto desc = makeColor2D(4, 4, 2);
        desc.format = rhi::Format::Rgba8Unorm;
        desc.arrayLayers = 2;
        auto a = graph.createTexture(core::NameId::fromLiteral("OwnerA"), desc);
        auto b = graph.createTexture(core::NameId::fromLiteral("OwnerB"), desc);
        auto c = graph.createTexture(core::NameId::fromLiteral("OwnerC"), desc);
        auto d = graph.createTexture(core::NameId::fromLiteral("OwnerD"), desc);
        const auto aId = a, bId = b, cId = c, dId = d;
        const auto all = render::RgSubresourceRange::all();
        const auto mip00 = render::RgSubresourceRange::mip(0, 0, 1);
        const auto mip11 = render::RgSubresourceRange::mip(1, 1, 1);
        const auto mip10 = render::RgSubresourceRange::mip(1, 0, 1);
        const auto clear = [&](const char* name,
                               render::RgTexture& image,
                               render::RgSubresourceRange range,
                               std::array<float, 4> color) {
            struct Data {
                render::RgTransferTexture image;
            };
            graph.addTransferPass<Data>(
                core::NameId::fromString(name),
                [&](render::TransferPassBuilder& builder, Data& data) {
                    const auto write = builder.writeTexture(image, range);
                    image = write.texture;
                    data.image = write.token;
                    builder.markSideEffect();
                },
                [range, color](render::TransferContext& context, const Data& data) {
                    const rhi::SubresourceRange physical{
                        rhi::ImageAspect::Color,
                        range.baseMipLevel,
                        range.levelCount == 0 ? 2u : range.levelCount,
                        range.baseArrayLayer,
                        range.layerCount == 0 ? 2u : range.layerCount};
                    context.clearColorImage(data.image, rhi::ClearColorValue{color}, physical);
                });
        };
        struct Check {
            rhi::BufferHandle buffer;
            std::size_t size;
            std::array<std::uint8_t, 4> expected;
        };
        std::vector<Check> checks;
        const auto read = [&](const char* name,
                              render::RgTexture image,
                              render::RgSubresourceRange range,
                              std::array<std::uint8_t, 4> expected) {
            const auto extent = 4u >> range.baseMipLevel;
            const auto size = extent * extent * 4u;
            const auto buffer = dev.buffers().create(
                rhi::BufferDesc{size, rhi::BufferUsage::TransferDst, rhi::MemoryDomain::GpuToCpu});
            REQUIRE(buffer);
            checks.push_back(Check{*buffer, size, expected});
            const auto output = graph.importBuffer(
                core::NameId::fromString(name),
                dev.buffers(),
                *buffer,
                {},
                render::RgBufferSyncState{rhi::PipelineStage::Host, rhi::AccessFlags::HostRead});
            struct Data {
                render::RgTransferTexture image;
                render::RgTransferBuffer buffer;
            };
            graph.addTransferPass<Data>(
                core::NameId::fromString(name),
                [&](render::TransferPassBuilder& builder, Data& data) {
                    data.image = builder.readTexture(image, range);
                    data.buffer = builder.writeBuffer(output).token;
                },
                [range, extent](render::TransferContext& context, const Data& data) {
                    const rhi::BufferImageCopyRegion region{
                        0,
                        0,
                        0,
                        rhi::ImageAspect::Color,
                        range.baseMipLevel,
                        range.baseArrayLayer,
                        1,
                        {0, 0, 0},
                        {extent, extent, 1}};
                    context.copyImageToBuffer(data.image, data.buffer, std::span{&region, 1u});
                });
        };
        clear("ClearA", a, all, {1, 0, 1, 1});
        read("ReadA", a, mip00, {255, 0, 255, 255});
        clear("ClearB00", b, mip00, {0, 1, 0, 1});
        read("ReadB00", b, mip00, {0, 255, 0, 255});
        clear("DelayedB11", b, mip11, {1, 0, 0, 1});
        read("ReadB11", b, mip11, {255, 0, 0, 255});
        clear("ClearC00", c, mip00, {0, 0, 1, 1});
        read("ReadC00", c, mip00, {0, 0, 255, 255});
        clear("DelayedD10", d, mip10, {1, 1, 0, 1});
        read("ReadD10", d, mip10, {255, 255, 0, 255});
        const auto fillAndRead = [&](const char* name, std::uint32_t pattern) {
            auto source =
                graph.createBuffer(core::NameId::fromString(name), render::RgBufferDesc{64});
            struct Fill {
                render::RgTransferBuffer buffer;
            };
            graph.addTransferPass<Fill>(
                core::NameId::fromString(name),
                [&](render::TransferPassBuilder& builder, Fill& data) {
                    auto write = builder.writeBuffer(source);
                    source = write.buffer;
                    data.buffer = write.token;
                },
                [pattern](render::TransferContext& context, const Fill& data) {
                    context.fillBuffer(data.buffer, 0, 64, pattern);
                });
            auto readback = dev.buffers().create(
                rhi::BufferDesc{64, rhi::BufferUsage::TransferDst, rhi::MemoryDomain::GpuToCpu});
            REQUIRE(readback);
            const auto output = graph.importBuffer(
                core::NameId::fromString(name),
                dev.buffers(),
                *readback,
                {},
                render::RgBufferSyncState{rhi::PipelineStage::Host, rhi::AccessFlags::HostRead});
            checks.push_back(
                Check{
                    *readback,
                    64,
                    {static_cast<std::uint8_t>(pattern),
                     static_cast<std::uint8_t>(pattern >> 8),
                     static_cast<std::uint8_t>(pattern >> 16),
                     static_cast<std::uint8_t>(pattern >> 24)}});
            struct Copy {
                render::RgTransferBuffer src, dst;
            };
            graph.addTransferPass<Copy>(
                core::NameId::fromString(name),
                [&](render::TransferPassBuilder& builder, Copy& data) {
                    data.src = builder.readBuffer(source);
                    data.dst = builder.writeBuffer(output).token;
                },
                [](render::TransferContext& context, const Copy& data) {
                    const rhi::BufferCopyRegion region{0, 0, 64};
                    context.copyBuffer(data.src, data.dst, std::span{&region, 1u});
                });
        };
        fillAndRead("BufferOwnerA", 0x11223344u);
        fillAndRead("BufferOwnerB", 0xAABBCCDDu);
        REQUIRE(graph.compile());
        CHECK(graph.inferredImageUsage(aId) == graph.inferredImageUsage(bId));
        CHECK(graph.inferredImageUsage(aId) == graph.inferredImageUsage(cId));
        CHECK(graph.inferredImageUsage(aId) == graph.inferredImageUsage(dId));
        CHECK(graph.textureLifetime(aId).lastAlivePass < graph.textureLifetime(bId).firstAlivePass);
        CHECK(graph.textureLifetime(bId).lastAlivePass < graph.textureLifetime(cId).firstAlivePass);
        CHECK(graph.textureLifetime(cId).lastAlivePass < graph.textureLifetime(dId).firstAlivePass);
        auto point = graph.executeAndSubmit(dev, **command, cache);
        REQUIRE(point);
        REQUIRE(dev.queues().wait(*point));
        CHECK(dev.transientImages().cacheMisses() == 1);
        CHECK(dev.transientImages().cacheHits() == 3);
        CHECK(dev.transientBuffers().cacheMisses() == 1);
        CHECK(dev.transientBuffers().cacheHits() == 1);
        for (const auto& check : checks) {
            REQUIRE(dev.buffers().invalidate(check.buffer));
            std::vector<std::byte> bytes(check.size);
            REQUIRE(dev.buffers().read(check.buffer, 0, bytes));
            for (std::size_t i = 0; i < bytes.size(); ++i) {
                CHECK(std::to_integer<std::uint8_t>(bytes[i]) == check.expected[i % 4]);
            }
            REQUIRE(dev.buffers().destroy(check.buffer));
        }
        cache.clear(dev.binding());
        command->reset();
        h.closeAndVerifyClean();
    }
}

TEST_CASE(
    "Reuse frontier replaces synchronized history while retaining other layers",
    "[render-graph-subresource-sync2-barriers]") {
    for (bool overwrite : {false, true}) {
        core::FrameLinearArena arena;
        render::RenderGraph graph;
        graph.reset(arena);
        auto desc = makeColor2D(4, 4);
        desc.arrayLayers = 2;
        auto texture = graph.createTexture(core::NameId::fromLiteral("FrontierLayers"), desc);
        auto buffer = graph.createBuffer(
            core::NameId::fromLiteral("FrontierBuffer"), render::RgBufferDesc{64});
        struct Empty {};
        graph.addComputePass<Empty>(
            core::NameId::fromLiteral("InitialWrite"),
            [&](render::ComputePassBuilder& b, Empty&) {
                texture = b.writeStorageTexture(texture, render::RgSubresourceRange::all()).texture;
                buffer = b.writeBuffer(buffer).buffer;
            },
            [](render::ComputeContext&, const Empty&) {});
        graph.addRasterPass<Empty>(
            core::NameId::fromLiteral("FragmentRead"),
            [&](render::RasterPassBuilder& b, Empty&) {
                (void)b.readTexture(texture);
                (void)b.readBuffer(buffer, rhi::ShaderStage::Fragment);
                b.markSideEffect();
            },
            [](render::RasterContext&, const Empty&) {});
        graph.addComputePass<Empty>(
            core::NameId::fromLiteral("CompatibleComputeRead"),
            [&](render::ComputePassBuilder& b, Empty&) {
                (void)b.readTexture(texture);
                (void)b.readBuffer(buffer);
                b.markSideEffect();
            },
            [](render::ComputeContext&, const Empty&) {});
        if (overwrite) {
            graph.addComputePass<Empty>(
                core::NameId::fromLiteral("ReplaceOneLayer"),
                [&](render::ComputePassBuilder& b, Empty&) {
                    texture =
                        b.writeStorageTexture(texture, render::RgSubresourceRange::mip(0, 0, 1))
                            .texture;
                    buffer = b.writeBuffer(buffer).buffer;
                    b.markSideEffect();
                },
                [](render::ComputeContext&, const Empty&) {});
        }
        REQUIRE(graph.compile());
        const auto scopes = graph.textureReuseSources(texture);
        REQUIRE(scopes.size() == 2);
        const auto readers = rhi::PipelineStage::FragmentShader | rhi::PipelineStage::ComputeShader;
        CHECK(scopes[0].stage == (overwrite ? rhi::PipelineStage::ComputeShader : readers));
        CHECK(
            scopes[0].access ==
            (overwrite ? rhi::AccessFlags::ShaderStorageWrite : rhi::AccessFlags::None));
        CHECK(scopes[1].stage == readers);
        CHECK(scopes[1].access == rhi::AccessFlags::None);
        CHECK(
            graph.bufferReuseSource(buffer).stage ==
            (overwrite ? rhi::PipelineStage::ComputeShader : readers));
        CHECK(
            graph.bufferReuseSource(buffer).access ==
            (overwrite ? rhi::AccessFlags::ShaderStorageWrite : rhi::AccessFlags::None));
    }
}

TEST_CASE(
    "New readers retain producer visibility after indirect reads and ReadWrite updates",
    "[render-graph-subresource-sync2-barriers]") {
    core::FrameLinearArena arena;
    render::RenderGraph graph;
    graph.reset(arena);
    struct Data {};
    auto buffer = graph.createBuffer("ConditionalCounts", {8});
    graph.addTransferPass<Data>(
        "Clear",
        [&](render::TransferPassBuilder& b, Data&) { buffer = b.writeBuffer(buffer).buffer; },
        [](render::TransferContext&, const Data&) {});
    graph.addComputePass<Data>(
        "ConditionalReadWrite",
        [&](render::ComputePassBuilder& b, Data&) { buffer = b.readWriteBuffer(buffer).buffer; },
        [](render::ComputeContext&, const Data&) {});
    graph.addRasterPass<Data>(
        "IndirectRead",
        [&](render::RasterPassBuilder& b, Data&) {
            (void)b.useIndirectBuffer(buffer);
            b.markSideEffect();
        },
        [](render::RasterContext&, const Data&) {});
    auto copy = graph.addTransferPass<Data>(
        "CopyRead",
        [&](render::TransferPassBuilder& b, Data&) {
            (void)b.readBuffer(buffer);
            b.markSideEffect();
        },
        [](render::TransferContext&, const Data&) {});
    auto image = graph.createTexture("SampleStages", makeColor2D(4, 4));
    graph.addRasterPass<Data>(
        "ColorWrite",
        [&](render::RasterPassBuilder& b, Data&) { image = b.writeColor(0, image); },
        [](render::RasterContext&, const Data&) {});
    graph.addRasterPass<Data>(
        "FragmentRead",
        [&](render::RasterPassBuilder& b, Data&) {
            (void)b.readTexture(image);
            b.markSideEffect();
        },
        [](render::RasterContext&, const Data&) {});
    auto compute = graph.addComputePass<Data>(
        "ComputeRead",
        [&](render::ComputePassBuilder& b, Data&) {
            (void)b.readTexture(image);
            b.markSideEffect();
        },
        [](render::ComputeContext&, const Data&) {});
    auto repeat = graph.addComputePass<Data>(
        "SameComputeRead",
        [&](render::ComputePassBuilder& b, Data&) {
            (void)b.readTexture(image);
            b.markSideEffect();
        },
        [](render::ComputeContext&, const Data&) {});
    REQUIRE(graph.compile());
    const auto counts = graph.passBufferBarriers(copy);
    CHECK(counts.size() == 1);
    if (!counts.empty()) {
        CHECK(core::hasAny(counts[0].srcStage, rhi::PipelineStage::Transfer));
        CHECK(core::hasAny(counts[0].srcStage, rhi::PipelineStage::ComputeShader));
        CHECK(core::hasAny(counts[0].srcAccess, rhi::AccessFlags::TransferWrite));
        CHECK(core::hasAny(counts[0].srcAccess, rhi::AccessFlags::ShaderStorageWrite));
    }
    const auto readers = graph.passImageBarriers(compute);
    CHECK(readers.size() == 1);
    if (!readers.empty()) {
        CHECK(core::hasAny(readers[0].srcStage, rhi::PipelineStage::ColorAttachmentOutput));
        CHECK(core::hasAny(readers[0].srcAccess, rhi::AccessFlags::ColorAttachmentWrite));
        CHECK(readers[0].dstStage == rhi::PipelineStage::ComputeShader);
    }
    CHECK(graph.passImageBarriers(repeat).empty());
}

TEST_CASE(
    "Read visibility tracks stage and access as pairs",
    "[render-graph-subresource-sync2-barriers]") {
    core::FrameLinearArena arena;
    render::RenderGraph graph;
    graph.reset(arena);
    auto buffer = graph.createBuffer("MixedReadScopes", {16});
    struct Data {};
    graph.addTransferPass<Data>(
        "Produce",
        [&](render::TransferPassBuilder& b, Data&) { buffer = b.writeBuffer(buffer).buffer; },
        [](render::TransferContext&, const Data&) {});
    graph.addRasterPass<Data>(
        "FragmentUniform",
        [&](render::RasterPassBuilder& b, Data&) {
            (void)b.readBuffer(buffer, rhi::ShaderStage::Fragment, true);
            b.markSideEffect();
        },
        [](render::RasterContext&, const Data&) {});
    graph.addRasterPass<Data>(
        "VertexStorage",
        [&](render::RasterPassBuilder& b, Data&) {
            (void)b.readBuffer(buffer, rhi::ShaderStage::Vertex);
            b.markSideEffect();
        },
        [](render::RasterContext&, const Data&) {});
    const auto cross = graph.addRasterPass<Data>(
        "FragmentStorage",
        [&](render::RasterPassBuilder& b, Data&) {
            (void)b.readBuffer(buffer, rhi::ShaderStage::Fragment);
            b.markSideEffect();
        },
        [](render::RasterContext&, const Data&) {});
    const auto repeat = graph.addRasterPass<Data>(
        "RepeatFragmentStorage",
        [&](render::RasterPassBuilder& b, Data&) {
            (void)b.readBuffer(buffer, rhi::ShaderStage::Fragment);
            b.markSideEffect();
        },
        [](render::RasterContext&, const Data&) {});
    REQUIRE(graph.compile());
    const auto barriers = graph.passBufferBarriers(cross);
    REQUIRE(barriers.size() == 1);
    CHECK(barriers[0].srcAccess == rhi::AccessFlags::TransferWrite);
    CHECK(barriers[0].dstStage == rhi::PipelineStage::FragmentShader);
    CHECK(barriers[0].dstAccess == rhi::AccessFlags::ShaderStorageRead);
    CHECK(graph.passBufferBarriers(repeat).empty());
}

TEST_CASE(
    "RenderGraph FrameArray preserves mutated source slices across passes and rejects wrong-graph, "
    "uninitialized, or stale reads",
    "[render-graph-gpu-exec-and-rollback]") {
    auto harness = RgGpuHarness::open("rg-frame-array-gpu", rhi::BindingBackendPreference::Auto);
    auto& device = *harness.device;
    auto cmd = device.createCommandContext(rhi::QueueType::Graphics);
    REQUIRE(cmd.has_value());

    render::TransientBindingCache bindings;
    core::FrameLinearArena arenaA(64u * 1024u, core::MemoryTag::RenderWorld);
    core::FrameLinearArena arenaB(64u * 1024u, core::MemoryTag::RenderWorld);
    render::RenderGraph graphA;
    render::RenderGraph graphB;

    const auto makeColorDesc = []() {
        render::RgTextureDesc d{};
        d.width = 4u;
        d.height = 4u;
        d.format = rhi::Format::Rgba8Unorm;
        return d;
    };

    // 1. Two passes in the same graph share one caller-owned scratch vector that is overwritten
    // between registrations and destroyed before execute(). Also verifies legal empty FrameArray.
    {
        REQUIRE(device.beginFrame().has_value());
        arenaA.reset();
        graphA.reset(arenaA);

        std::vector<render::SceneDrawCommand> observedA;
        std::vector<render::SceneDrawCommand> observedB;
        bool observedEmptyValid = false;

        render::FrameArray<render::SceneDrawCommand> frozenA{};
        render::FrameArray<render::SceneDrawCommand> frozenB{};
        render::FrameArray<render::SceneDrawCommand> frozenEmpty{};
        {
            std::vector<render::SceneDrawCommand> scratch{
                render::SceneDrawCommand{3u, 1u, 0u, 0, 10u},
                render::SceneDrawCommand{6u, 2u, 3u, 1, 11u}};
            auto resA = graphA.copyToFrame<render::SceneDrawCommand>(scratch, "PassA");
            REQUIRE(resA);
            frozenA = *resA;

            // Overwrite scratch in place before registering PassB.
            scratch.assign(
                {render::SceneDrawCommand{9u, 1u, 6u, 2, 20u},
                 render::SceneDrawCommand{12u, 3u, 15u, -1, 21u},
                 render::SceneDrawCommand{15u, 1u, 27u, 0, 22u}});
            auto resB = graphA.copyToFrame<render::SceneDrawCommand>(scratch, "PassB");
            REQUIRE(resB);
            frozenB = *resB;

            // Overwrite and destroy scratch before execution.
            for (auto& c : scratch) {
                c = render::SceneDrawCommand{777u, 77u, 777u, 77, 77u};
            }
            scratch.clear();
            scratch.shrink_to_fit();

            auto resEmpty = graphA.copyToFrame<render::SceneDrawCommand>({}, "EmptyPass");
            REQUIRE(resEmpty);
            frozenEmpty = *resEmpty;
        }

        const auto texA = graphA.createTexture("FrameArrA", makeColorDesc());
        const auto texB = graphA.createTexture("FrameArrB", makeColorDesc());
        struct ReadData {
            render::FrameArray<render::SceneDrawCommand> draws;
            render::FrameArray<render::SceneDrawCommand> emptyDraws;
        };
        static_cast<void>(graphA.addRasterPass<ReadData>(
            "ReadPassA",
            [&](render::RasterPassBuilder& b, ReadData& d) {
                b.markSideEffect();
                d.draws = frozenA;
                d.emptyDraws = frozenEmpty;
                static_cast<void>(b.writeColor(0u, texA));
            },
            [&](render::RasterContext& ctx, const ReadData& d) {
                const auto span = ctx.readArray(d.draws);
                observedA.assign(span.begin(), span.end());
                const auto emptySpan = ctx.readArray(d.emptyDraws);
                observedEmptyValid = emptySpan.empty();
            }));
        static_cast<void>(graphA.addRasterPass<ReadData>(
            "ReadPassB",
            [&](render::RasterPassBuilder& b, ReadData& d) {
                b.markSideEffect();
                d.draws = frozenB;
                static_cast<void>(b.writeColor(0u, texB));
            },
            [&](render::RasterContext& ctx, const ReadData& d) {
                const auto span = ctx.readArray(d.draws);
                observedB.assign(span.begin(), span.end());
            }));

        const auto stats = graphA.compile();
        REQUIRE(stats);
        CHECK(stats->frameCopiedBytes == 5u * sizeof(render::SceneDrawCommand));

        auto sp = graphA.executeAndSubmit(device, **cmd, bindings);
        REQUIRE(sp);
        device.endFrame(*sp);
        REQUIRE(device.queues().wait(*sp));

        REQUIRE(observedA.size() == 2u);
        CHECK(observedA[0].indexCount == 3u);
        CHECK(observedA[0].firstInstance == 10u);
        CHECK(observedA[1].indexCount == 6u);
        CHECK(observedA[1].firstInstance == 11u);
        REQUIRE(observedB.size() == 3u);
        CHECK(observedB[0].indexCount == 9u);
        CHECK(observedB[0].firstInstance == 20u);
        CHECK(observedB[2].indexCount == 15u);
        CHECK(observedB[2].firstInstance == 22u);
        CHECK(observedEmptyValid);
    }

    // 2. Reject default-constructed (uninitialized), cross-graph (same generation!), and stale
    // (post-reset) FrameArrays during execution without submitting.
    const auto expectRejectedRead = [&](render::RenderGraph& g,
                                        core::FrameLinearArena& ar,
                                        render::FrameArray<render::SceneDrawCommand> badArr,
                                        const char* passName) {
        ar.reset();
        g.reset(ar);
        const auto tex = g.createTexture("RejectTarget", makeColorDesc());
        struct BadData {
            render::FrameArray<render::SceneDrawCommand> draws;
        };
        bool returnedEmpty = false;
        static_cast<void>(g.addRasterPass<BadData>(
            passName,
            [&](render::RasterPassBuilder& b, BadData& d) {
                b.markSideEffect();
                d.draws = badArr;
                static_cast<void>(b.writeColor(0u, tex));
            },
            [&](render::RasterContext& ctx, const BadData& d) {
                returnedEmpty = ctx.readArray(d.draws).empty();
            }));
        REQUIRE(g.compile().has_value());
        const auto submitted = g.executeAndSubmit(device, **cmd, bindings);
        REQUIRE_FALSE(submitted.has_value());
        CHECK(submitted.error().category == core::ErrorCategory::InvalidArguments);
        CHECK(returnedEmpty);
        g.clear();
    };

    // 2a. Uninitialized default-constructed FrameArray.
    expectRejectedRead(graphA, arenaA, render::FrameArray<render::SceneDrawCommand>{}, "UninitArr");

    // 2b. Cross-graph FrameArray between two independent freshly-reset graphs.
    // Global monotonic graphGen guarantees independent graphs never collide on generation or
    // instanceId, and executeAndSubmit rejects cross-graph FrameArray reads.
    {
        render::RenderGraph freshA;
        render::RenderGraph freshB;
        arenaA.reset();
        freshA.reset(arenaA);
        const std::array<render::SceneDrawCommand, 1> one{
            render::SceneDrawCommand{3u, 1u, 0u, 0, 0u}};
        auto fromA = freshA.copyToFrame<render::SceneDrawCommand>(one, "FromA");
        REQUIRE(fromA);

        arenaB.reset();
        freshB.reset(arenaB);
        REQUIRE(freshA.generation() != freshB.generation());
        REQUIRE(fromA->owner().generation == freshA.generation());
        CHECK(fromA->owner().instanceId != freshB.identity().instanceId);

        const auto tex = freshB.createTexture("CrossGraphTarget", makeColorDesc());
        struct CrossData {
            render::FrameArray<render::SceneDrawCommand> draws;
        };
        bool emptyOnError = false;
        static_cast<void>(freshB.addRasterPass<CrossData>(
            "CrossGraphPass",
            [&](render::RasterPassBuilder& b, CrossData& d) {
                b.markSideEffect();
                d.draws = *fromA;
                static_cast<void>(b.writeColor(0u, tex));
            },
            [&](render::RasterContext& ctx, const CrossData& d) {
                emptyOnError = ctx.readArray(d.draws).empty();
            }));
        REQUIRE(freshB.compile().has_value());
        const auto res = freshB.executeAndSubmit(device, **cmd, bindings);
        REQUIRE_FALSE(res.has_value());
        CHECK(res.error().category == core::ErrorCategory::InvalidArguments);
        CHECK(emptyOnError);
        freshB.clear();
        freshA.clear();
    }

    // 2c. Stale FrameArray from an earlier generation of the same graph after reset().
    {
        arenaA.reset();
        graphA.reset(arenaA);
        const std::array<render::SceneDrawCommand, 1> one{
            render::SceneDrawCommand{3u, 1u, 0u, 0, 0u}};
        auto staleFromPrevGen = graphA.copyToFrame<render::SceneDrawCommand>(one, "PrevGen");
        REQUIRE(staleFromPrevGen);
        expectRejectedRead(graphA, arenaA, *staleFromPrevGen, "StaleGenArr");
    }

    graphA.clear();
    graphB.clear();
    bindings.clear(device.binding());
    harness.closeAndVerifyClean();
}

TEST_CASE(
    "RenderGraph preserves WAR order across multiple readers and rejects cross-graph handles",
    "[render-graph-cycle-and-uninit-reject]") {
    using namespace ar;
    core::FrameLinearArena arenaA(256u * 1024u);
    core::FrameLinearArena arenaB(256u * 1024u);
    render::RenderGraph graphA;
    render::RenderGraph graphB;
    graphA.reset(arenaA);
    graphB.reset(arenaB);

    // 1. Cross-graph handle rejection (independent instances must never collide on graphGen).
    CHECK(graphA.generation() != graphB.generation());
    const auto texA =
        graphA.createTexture(core::NameId::fromLiteral("TexA"), makeColor2D(32u, 32u));
    struct CrossData {
        render::RgSampledTexture s{};
    };
    static_cast<void>(graphB.addRasterPass<CrossData>(
        core::NameId::fromLiteral("CrossUse"),
        [&](render::RasterPassBuilder& b, CrossData& d) { d.s = b.readTexture(texA); },
        [](render::RasterContext&, const CrossData&) {}));
    CHECK(graphB.hasSetupError());
    CHECK_FALSE(graphB.compile().has_value());

    // 2. Multi-reader WAR edge: W0 writes T -> R1 reads T (live) -> R2 reads T (dead) ->
    //    W1 overwrites T (Clear) -> E2 consumes W1. R1 must execute before W1 even when R2 is
    //    culled.
    arenaA.reset();
    graphA.reset(arenaA);
    const auto sharedTex =
        graphA.createTexture(core::NameId::fromLiteral("Shared"), makeColor2D(32u, 32u));
    const rhi::SubresourceStateSpan initSpan{
        rhi::SubresourceRange{rhi::ImageAspect::Color, 0u, 1u, 0u, 1u},
        rhi::SubresourceState{rhi::ImageLayout::Undefined}};
    const auto export1 = graphA.importTexture(
        core::NameId::fromLiteral("Export1"),
        makeColor2D(32u, 32u),
        rhi::ImageHandle::make(1u, 1u),
        std::span{&initSpan, 1u},
        rhi::ImageLayout::ShaderReadOnly);
    const auto export2 = graphA.importTexture(
        core::NameId::fromLiteral("Export2"),
        makeColor2D(32u, 32u),
        rhi::ImageHandle::make(2u, 1u),
        std::span{&initSpan, 1u},
        rhi::ImageLayout::ShaderReadOnly);

    struct Empty {};
    render::RgTexture t1{};
    const auto pW0 = graphA.addRasterPass<Empty>(
        core::NameId::fromLiteral("W0"),
        [&](render::RasterPassBuilder& b, Empty&) {
            t1 = b.writeColor(0u, sharedTex, rhi::LoadOp::Clear, rhi::StoreOp::Store);
        },
        [](render::RasterContext&, const Empty&) {});

    const auto pR1 = graphA.addRasterPass<Empty>(
        core::NameId::fromLiteral("R1_Live"),
        [&](render::RasterPassBuilder& b, Empty&) {
            static_cast<void>(b.readTexture(t1));
            static_cast<void>(b.writeColor(0u, export1, rhi::LoadOp::Clear, rhi::StoreOp::Store));
        },
        [](render::RasterContext&, const Empty&) {});

    const auto pR2 = graphA.addRasterPass<Empty>(
        core::NameId::fromLiteral("R2_Dead"),
        [&](render::RasterPassBuilder& b, Empty&) { static_cast<void>(b.readTexture(t1)); },
        [](render::RasterContext&, const Empty&) {});
    (void)pR2;

    render::RgTexture t2{};
    const auto pW1 = graphA.addRasterPass<Empty>(
        core::NameId::fromLiteral("W1_Overwrite"),
        [&](render::RasterPassBuilder& b, Empty&) {
            t2 = b.writeColor(0u, t1, rhi::LoadOp::Clear, rhi::StoreOp::Store);
            static_cast<void>(b.writeColor(1u, export2, rhi::LoadOp::Clear, rhi::StoreOp::Store));
        },
        [](render::RasterContext&, const Empty&) {});

    REQUIRE(graphA.compile().has_value());
    const auto order = graphA.alivePassOrder();
    const auto posOf = [&](std::uint16_t id) -> std::size_t {
        const auto it = std::find(order.begin(), order.end(), id);
        REQUIRE(it != order.end());
        return static_cast<std::size_t>(it - order.begin());
    };
    CHECK(posOf(pW0) < posOf(pR1));
    CHECK(posOf(pR1) < posOf(pW1));

    // Counter-example proof: adding explicit dependency W1 -> R1 must be rejected as a cycle
    // because the multi-reader WAR edge R1 -> W1 exists even though R2 was declared after R1.
    graphA.addDependency(pW1, pR1);
    CHECK_FALSE(graphA.compile().has_value());
}

TEST_CASE(
    "Checked pass registration propagates first setupError and blocks subsequent passes",
    "[render-graph-cycle-and-uninit-reject]") {
    struct Empty {};

    // 1. Setup-time cross-graph handle failure blocks subsequent raster/compute/transfer passes.
    {
        core::FrameLinearArena arenaA(64u * 1024u, core::MemoryTag::RenderWorld);
        core::FrameLinearArena arenaB(64u * 1024u, core::MemoryTag::RenderWorld);
        render::RenderGraph graphA;
        render::RenderGraph graphB;
        graphA.reset(arenaA);
        graphB.reset(arenaB);

        const auto foreignBuf = graphB.createBuffer("Foreign", render::RgBufferDesc{64u});
        const auto localBuf = graphA.createBuffer("Local", render::RgBufferDesc{64u});

        const auto firstErr = render::addCheckedTransferPass<Empty>(
            graphA,
            "BadTransfer",
            [&](render::TransferPassBuilder& b, Empty&) {
                static_cast<void>(b.writeBuffer(foreignBuf));
            },
            [](render::TransferContext&, const Empty&) {});
        REQUIRE_FALSE(firstErr);
        CHECK(firstErr.error().category == core::ErrorCategory::InvalidArguments);
        REQUIRE(graphA.setupError().has_value());
        const auto firstMessage = firstErr.error().message;

        bool subsequentRan = false;
        const auto secondErr = render::addCheckedComputePass<Empty>(
            graphA,
            "BlockedCompute",
            [&](render::ComputePassBuilder& b, Empty&) {
                subsequentRan = true;
                static_cast<void>(b.writeBuffer(localBuf));
            },
            [](render::ComputeContext&, const Empty&) {});
        REQUIRE_FALSE(secondErr);
        CHECK_FALSE(subsequentRan);
        CHECK(secondErr.error().category == core::ErrorCategory::InvalidArguments);
        CHECK(secondErr.error().message == firstMessage);

        const auto thirdErr = render::addCheckedRasterPass<Empty>(
            graphA,
            "BlockedRaster",
            [&](render::RasterPassBuilder&, Empty&) { subsequentRan = true; },
            [](render::RasterContext&, const Empty&) {});
        REQUIRE_FALSE(thirdErr);
        CHECK_FALSE(subsequentRan);
        CHECK(thirdErr.error().message == firstMessage);
    }

    // 2. Bounded arena exhaustion fails cleanly with OutputFailed and next frame recovers.
    {
        struct LargePayload {
            std::array<std::uint64_t, 64> words{};
        };
        core::FrameLinearArena tinyArena(256u, core::MemoryTag::RenderWorld, 256u);
        render::RenderGraph graph;
        graph.reset(tinyArena);

        bool setupRan = false;
        const auto oomErr = render::addCheckedComputePass<LargePayload>(
            graph,
            "TooLarge",
            [&](render::ComputePassBuilder&, LargePayload&) { setupRan = true; },
            [](render::ComputeContext&, const LargePayload&) {});
        REQUIRE_FALSE(oomErr);
        CHECK_FALSE(setupRan);
        CHECK(oomErr.error().category == core::ErrorCategory::OutputFailed);

        // Next pass on the same failed graph must short-circuit with the exact same first error.
        const auto followup = render::addCheckedTransferPass<Empty>(
            graph,
            "AfterOom",
            [&](render::TransferPassBuilder&, Empty&) { setupRan = true; },
            [](render::TransferContext&, const Empty&) {});
        REQUIRE_FALSE(followup);
        CHECK_FALSE(setupRan);
        CHECK(followup.error().category == core::ErrorCategory::OutputFailed);

        // Abandoning the failed graph and resetting with adequate capacity recovers.
        core::FrameLinearArena okArena(64u * 1024u, core::MemoryTag::RenderWorld);
        graph.clear();
        graph.reset(okArena);
        const auto buf = graph.createBuffer("Recovered", render::RgBufferDesc{64u});
        const auto recovered = render::addCheckedTransferPass<Empty>(
            graph,
            "ClearRecovered",
            [&](render::TransferPassBuilder& b, Empty&) { static_cast<void>(b.writeBuffer(buf)); },
            [](render::TransferContext&, const Empty&) {});
        REQUIRE(recovered.has_value());
    }
}

TEST_CASE(
    "RgExecutionReceipt retires conservatively on drop, transfers on move, and honors commit",
    "[render-graph-gpu-exec-and-rollback]") {
    auto harness = RgGpuHarness::open("rg-receipt-raii", rhi::BindingBackendPreference::Auto);
    auto& device = *harness.device;
    auto cmd = device.createCommandContext(rhi::QueueType::Graphics);
    REQUIRE(cmd.has_value());

    render::TransientBindingCache bindings;
    core::FrameLinearArena arena(64u * 1024u, core::MemoryTag::RenderWorld);
    render::RenderGraph graph;

    auto buildOneTransientGraph = [&]() {
        graph.clear();
        arena.reset();
        graph.reset(arena);
        render::RgTextureDesc desc{};
        desc.width = 8u;
        desc.height = 8u;
        desc.format = rhi::Format::Rgba8Unorm;
        const auto tex = graph.createTexture("ReceiptTransient", desc);
        struct Empty {};
        static_cast<void>(graph.addRasterPass<Empty>(
            "TouchTransient",
            [&](render::RasterPassBuilder& b, Empty&) {
                b.markSideEffect();
                static_cast<void>(b.writeColor(0u, tex));
            },
            [](render::RasterContext&, const Empty&) {}));
        REQUIRE(graph.compile().has_value());
    };

    // 1. Dropped receipt after unsubmitted execute() safely releases transient checkout without
    //    leaking (verified by closeAndVerifyClean).
    {
        buildOneTransientGraph();
        REQUIRE((*cmd)->begin().has_value());
        auto receipt = graph.execute(device, **cmd, bindings);
        REQUIRE(receipt.has_value());
        CHECK(receipt->active());
        // Move transfers ownership; moved-from receipt is inactive.
        render::RgExecutionReceipt moved = std::move(*receipt);
        CHECK_FALSE(receipt->active());
        CHECK(moved.active());
        (*cmd)->discard();
    }

    // 2. Dropped receipt after real GPU submit() retires against QueueScheduler::lastSubmitted()
    //    so GPU in-flight work is protected even if caller forgot explicit commit().
    {
        buildOneTransientGraph();
        REQUIRE((*cmd)->begin().has_value());
        auto receipt = graph.execute(device, **cmd, bindings);
        REQUIRE(receipt.has_value());
        REQUIRE(receipt->active());
        auto submitted = (*cmd)->submit();
        REQUIRE(submitted.has_value());
        const auto lastPoint = device.queues().lastSubmitted(rhi::QueueType::Graphics);
        CHECK(lastPoint.valid());
        CHECK(lastPoint.value >= submitted->value);
        // Let receipt go out of scope without explicit commit(); waitIdle proves clean retirement.
    }
    REQUIRE(device.queues().waitIdle().has_value());

    // 3. Explicit commit() deactivates receipt so destructor is a no-op.
    {
        buildOneTransientGraph();
        REQUIRE((*cmd)->begin().has_value());
        auto receipt = graph.execute(device, **cmd, bindings);
        REQUIRE(receipt.has_value());
        auto submitted = (*cmd)->submit();
        REQUIRE(submitted.has_value());
        receipt->commit(device, *submitted);
        CHECK_FALSE(receipt->active());
        REQUIRE(device.queues().wait(*submitted).has_value());
    }

    graph.clear();
    bindings.clear(device.binding());
    harness.closeAndVerifyClean();
}
