#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <malloc.h>
#include <limits>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "PushConstants.h"
#include "FrameGpu.h"
#include "LightGpu.h"
#include "render/presentation/PresentationSpec.h"
#include "MaterialGpu.h"
#include "render/scene/StaticSceneDrawData.h"
#include "passes/atmosphere/SkyboxPass.h"
#include "passes/common/MipChainPass.h"
#include "passes/geometry/CpuCullReference.h"
#include "passes/geometry/GBufferPass.h"
#include "passes/geometry/GpuCullPass.h"
#include "passes/lighting/DeferredLightingPass.h"
#include "passes/lighting/GtaoPass.h"
#include "passes/lighting/ShadowPass.h"
#include "passes/output/DisplayPass.h"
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
#include "render/frame/ViewWork.h"
#include "RenderTestHooks.h"
#include "assets/StaticAssetCache.h"
#include "core/Diagnostics.h"
#include "core/Memory.h"
#include "core/Uuid.h"
#include "render/graph/PassContext.h"
#include "render/graph/RenderGraph.h"
#include "render/graph/RenderGraphTypes.h"
#include "rhi/Binding.h"
#include "rhi/Buffer.h"
#include "rhi/CommandContext.h"
#include "rhi/Device.h"
#include "rhi/Image.h"
#include "rhi/Pipeline.h"
#include "rhi/Sampler.h"
#include "rhi/Shader.h"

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

namespace core = ar::core;
namespace rhi = ar::rhi;
namespace render = ar::render;
namespace gpu = ar::gpu;
namespace fs = std::filesystem;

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

render::RgTextureDesc makeColor2D(std::uint32_t w, std::uint32_t h, std::uint32_t mips = 1u) {
    render::RgTextureDesc d{};
    d.type = rhi::ImageType::Image2D;
    d.format = rhi::Format::Rgba16Float;
    d.width = w;
    d.height = h;
    d.mipLevels = mips;
    return d;
}

render::RgTextureDesc makeDepth2D(std::uint32_t w, std::uint32_t h) {
    render::RgTextureDesc d{};
    d.type = rhi::ImageType::Image2D;
    d.format = rhi::Format::D32Sfloat;
    d.width = w;
    d.height = h;
    return d;
}

fs::path testOutputRoot() {
    char* buffer = nullptr;
    std::size_t size = 0u;
    if (::_dupenv_s(&buffer, &size, "AR_TEST_OUTPUT_ROOT") == 0 && buffer != nullptr) {
        fs::path root(buffer);
        std::free(buffer);
        return root;
    }
    return fs::current_path() / "test-output";
}

bool diagHasValidationError(const core::DiagnosticSession& diag) {
    const auto snapshot = diag.recentEntries(core::LogLevel::Error, 0u);
    for (const auto& entry : snapshot.entries) {
        if (entry.eventId == "rhi.validation.error") {
            return true;
        }
    }
    return false;
}

struct RgGpuHarness {
    std::string runId;
    fs::path dir;
    std::unique_ptr<core::DiagnosticSession> diag;
    std::unique_ptr<rhi::Device> device;

    static RgGpuHarness open(const std::string& runName, rhi::BindingBackendPreference pref) {
        RgGpuHarness h;
        h.runId = runName;
        h.dir = testOutputRoot() / "render-graph-v2" / runName;
        std::error_code ec;
        fs::remove_all(h.dir, ec);
        fs::create_directories(h.dir);

        core::DiagnosticConfig dcfg{};
        dcfg.outputRoot = h.dir;
        dcfg.runId = runName;
        dcfg.minLevel = core::LogLevel::Info;

        core::RunSummaryIdentity id{};
        id.buildId = "render-graph-v2";
        id.inputHash = "render-graph-v2";
        id.configuration = "Test";
        id.source.revision = "test";
        id.source.dirty = false;

        auto opened = core::DiagnosticSession::create(std::move(dcfg), std::move(id));
        REQUIRE(opened.has_value());
        h.diag = std::move(*opened);

        rhi::DeviceDesc desc{};
        desc.requestedApi = (pref == rhi::BindingBackendPreference::DescriptorSet13)
                                ? rhi::kApiVersion1_3
                                : rhi::kApiVersion1_4;
        desc.bindingBackend = pref;
        desc.maxFramesInFlight = 2u;
        desc.enableValidation = true;

        auto dev = rhi::Device::create(desc, *h.diag);
        REQUIRE(dev.has_value());
        h.device = std::move(*dev);
        return h;
    }

    void closeAndVerifyClean() {
        if (device != nullptr) {
            const rhi::CloseResult cr = device->close();
            CHECK(cr.closed);
            CHECK(cr.resourcesReleased);
            CHECK(cr.residualResources.empty());
            CHECK(cr.errors.empty());
            device.reset();
        }
        if (diag != nullptr) {
            CHECK_FALSE(diagHasValidationError(*diag));
            core::RunSummaryInput input{};
            input.runId = runId;
            input.identity.buildId = "render-graph-v2";
            input.identity.inputHash = "render-graph-v2";
            input.identity.configuration = "Test";
            input.identity.source.revision = "test";
            input.identity.source.dirty = false;
            const auto finished = diag->finish(input);
            CHECK(finished.diagnosticsComplete);
            diag.reset();
        }
    }
};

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
                    struct CopyData {
                        render::RgTransferBuffer commands;
                        render::RgTransferBuffer counts;
                        render::RgTransferBuffer readback;
                    };
                    static_cast<void>(graph.addTransferPass<CopyData>(
                        "CullReadback",
                        [&](render::TransferPassBuilder& builder, CopyData& data) {
                            data.commands = builder.readBuffer(output.commands);
                            data.counts = builder.readBuffer(output.counts);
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
                geometry.indirect = cull.addToGraph(
                    graph, {geometry.instances, geometry.frame, geometry.instanceCount, capacity});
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
                geometry.indirect =
                    cull.addToGraph(graph, {geometry.instances, view, 2, geometry.capacity});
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
    "Renderer shares samplers across formats, supports EditorViewport overlay-only composite, "
    "preserves emissiveAo clear=1, exposes GPU timings and cleans up on DeviceLost close",
    "[render-deferred-pbr-ibl-shadow-pixel-parity]") {
    auto h = RgGpuHarness::open("renderer-arch-upgrade", rhi::BindingBackendPreference::Auto);
    auto& dev = *h.device;
    const auto baselineSamplers = dev.binding().activeSlotCount(rhi::BindlessKind::Sampler);

    auto created = render::Renderer::create(dev, fs::path(AR_TEST_SHADER_DIR));
    REQUIRE(created);
    auto renderer = std::move(*created);

    // Preparing 3 distinct output formats must register the five shared samplers (including material anisotropy) once.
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
            view.config.postProcess.bloomEnabled = false;
            view.config.postProcess.fxaaEnabled = false;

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
            view.config.postProcess.bloomEnabled = false;
            view.config.postProcess.fxaaEnabled = false;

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
            view.config.postProcess.bloomEnabled = false;
            view.config.postProcess.fxaaEnabled = false;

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
            view.config.postProcess.bloomEnabled = false;
            view.config.postProcess.fxaaEnabled = false;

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
        pp.bloomEnabled = true;
        pp.bloomIntensity = 0.5F;
        const auto bloomRejected = bloom.addToGraph(graph, staleBb, pp);
        REQUIRE_FALSE(bloomRejected.has_value());
        CHECK(bloomRejected.error().category == core::ErrorCategory::InvalidState);
        CHECK_FALSE(staleBb.post.bloom.valid());

        const render::RgTexture ldrBefore = staleBb.post.ldrTonemapped;
        const auto fxaaRejected = fxaa.addToGraph(graph, staleBb, fxaaTarget);
        REQUIRE_FALSE(fxaaRejected.has_value());
        CHECK(fxaaRejected.error().category == core::ErrorCategory::InvalidState);
        CHECK(staleBb.post.ldrTonemapped == ldrBefore);

        // Zero-epoch / released blackboard samplers must also be rejected (not bypassed).
        render::FrameBlackboard zeroEpochBb = staleBb;
        zeroEpochBb.samplers.bindingEpoch = 0u;
        CHECK_FALSE(bloom.addToGraph(graph, zeroEpochBb, pp).has_value());
        CHECK_FALSE(fxaa.addToGraph(graph, zeroEpochBb, fxaaTarget).has_value());
        zeroEpochBb.samplers = {}; // released empty slots
        CHECK_FALSE(bloom.addToGraph(graph, zeroEpochBb, pp).has_value());
        CHECK_FALSE(fxaa.addToGraph(graph, zeroEpochBb, fxaaTarget).has_value());

        // Re-preparing passes against epoch2 restores normal registration.
        render::PassPrepareContext sharedCtx2 = baseCtx.withSharedSamplers(shared.slots());
        REQUIRE(fxaa.prepare(sharedCtx2, rhi::Format::Rgba8Unorm).has_value());
        REQUIRE(bloom.prepare(sharedCtx2).has_value());
        REQUIRE(bloom.addToGraph(graph, staleBb, pp).has_value());
        CHECK(staleBb.post.bloom.valid());
        REQUIRE(fxaa.addToGraph(graph, staleBb, fxaaTarget).has_value());

        graph.clear();
        bloom.release(device.binding());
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
        const auto failed = labPass.addToGraph(graph, bb, paramsA);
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

TEST_CASE(
    "GtaoPass produces corner occlusion, flat/background unity, direct/emissive isolation, "
    "zero-pass disable, odd-extent support, and Set/Heap parity",
    "[render-gtao-parity]") {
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
                           std::vector<std::array<float, 4>>& outHdr) {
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
            lightGpu.directionAndIntensity = {0.0F, 0.0F, 1.0F, withDirectAndEmissive ? 2.0F : 0.0F};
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
                    matData[idx * 2u + 0u] = 0u;   // metallic = 0
                    matData[idx * 2u + 1u] = 200u; // roughness ~ 0.78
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
            const auto depthUp =
                makeBuf(depthData.size() * sizeof(float), rhi::BufferUsage::TransferSrc, rhi::MemoryDomain::CpuToGpu);
            const auto normUp =
                makeBuf(normalHalf.size() * sizeof(std::uint16_t), rhi::BufferUsage::TransferSrc, rhi::MemoryDomain::CpuToGpu);
            const auto baseUp =
                makeBuf(baseData.size(), rhi::BufferUsage::TransferSrc, rhi::MemoryDomain::CpuToGpu);
            const auto matUp =
                makeBuf(matData.size(), rhi::BufferUsage::TransferSrc, rhi::MemoryDomain::CpuToGpu);
            const auto emisUp =
                makeBuf(emissiveHalf.size() * sizeof(std::uint16_t), rhi::BufferUsage::TransferSrc, rhi::MemoryDomain::CpuToGpu);
            const auto aoRb =
                makeBuf(pixelCount, rhi::BufferUsage::TransferDst, rhi::MemoryDomain::GpuToCpu);
            const auto hdrRb = makeBuf(
                pixelCount * 4u * sizeof(std::uint16_t),
                rhi::BufferUsage::TransferDst,
                rhi::MemoryDomain::GpuToCpu);

            REQUIRE(device.buffers().write(frameBuf, 0u, std::as_bytes(std::span{&frameGpu, 1u})).has_value());
            REQUIRE(device.buffers().write(lightBuf, 0u, std::as_bytes(std::span{&lightGpu, 1u})).has_value());
            REQUIRE(device.buffers().write(depthUp, 0u, std::as_bytes(std::span{depthData})).has_value());
            REQUIRE(device.buffers().write(normUp, 0u, std::as_bytes(std::span{normalHalf})).has_value());
            REQUIRE(device.buffers().write(baseUp, 0u, std::as_bytes(std::span{baseData})).has_value());
            REQUIRE(device.buffers().write(matUp, 0u, std::as_bytes(std::span{matData})).has_value());
            REQUIRE(device.buffers().write(emisUp, 0u, std::as_bytes(std::span{emissiveHalf})).has_value());

            REQUIRE(device.beginFrame());
            arena.reset();
            graph.reset(arena);

            render::FrameBlackboard bb{};
            bb.samplers = shared.slots();
            bb.frameCameraUbo = graph.importBuffer(
                "FrameUbo", device.buffers(), frameBuf,
                {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});
            bb.lightUbo = graph.importBuffer(
                "LightUbo", device.buffers(), lightBuf,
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

            auto impDepthUp = graph.importBuffer("DepthUp", device.buffers(), depthUp, {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});
            auto impNormUp = graph.importBuffer("NormUp", device.buffers(), normUp, {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});
            auto impBaseUp = graph.importBuffer("BaseUp", device.buffers(), baseUp, {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});
            auto impMatUp = graph.importBuffer("MatUp", device.buffers(), matUp, {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});
            auto impEmisUp = graph.importBuffer("EmisUp", device.buffers(), emisUp, {rhi::PipelineStage::Host, rhi::AccessFlags::HostWrite});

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
                        0u, 0u, 0u, rhi::ImageAspect::Depth, 0u, 0u, 1u, {0, 0, 0}, {width, height, 1u}};
                    const rhi::BufferImageCopyRegion colorReg{
                        0u, 0u, 0u, rhi::ImageAspect::Color, 0u, 0u, 1u, {0, 0, 0}, {width, height, 1u}};
                    ctx.copyBufferToImage(d.bDepth, d.tDepth, std::span{&depthReg, 1u});
                    ctx.copyBufferToImage(d.bNorm, d.tNorm, std::span{&colorReg, 1u});
                    ctx.copyBufferToImage(d.bBase, d.tBase, std::span{&colorReg, 1u});
                    ctx.copyBufferToImage(d.bMat, d.tMat, std::span{&colorReg, 1u});
                    ctx.copyBufferToImage(d.bEmis, d.tEmis, std::span{&colorReg, 1u});
                });

            render::PostProcessSettings pp{};
            pp.gtaoEnabled = enableGtao;
            pp.gtaoRadiusMeters = 1.2F;
            pp.gtaoStrength = 1.25F;
            pp.gtaoFalloff = 0.5F;
            if (enableGtao) {
                // Both inputs are live graph handles but have the wrong layout.
                auto invalid = bb;
                invalid.frameCameraUbo = bb.lightUbo;
                auto shortFrame = gtaoPass.addToGraph(graph, invalid, pp);
                REQUIRE_FALSE(shortFrame.has_value());
                CHECK(shortFrame.error().category == core::ErrorCategory::InvalidArguments);
                auto wrongFormat = bb;
                wrongFormat.gbuffer.normal = bb.gbuffer.baseColor;
                auto badNormal = gtaoPass.addToGraph(graph, wrongFormat, pp);
                REQUIRE_FALSE(badNormal.has_value());
                CHECK(badNormal.error().category == core::ErrorCategory::InvalidArguments);
                CHECK_FALSE(graph.hasSetupError());
            }
            auto aoTex = gtaoPass.addToGraph(graph, bb, pp);
            REQUIRE(aoTex.has_value());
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
                "AoRb", device.buffers(), aoRb, {},
                render::RgBufferSyncState{rhi::PipelineStage::Host, rhi::AccessFlags::HostRead});
            auto impHdrRb = graph.importBuffer(
                "HdrRb", device.buffers(), hdrRb, {},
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
                        0u, 0u, 0u, rhi::ImageAspect::Color, 0u, 0u, 1u, {0, 0, 0}, {width, height, 1u}};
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
                    CHECK(stats->alivePasses == 5u);
                }
            }

            auto sp = graph.executeAndSubmit(device, **command, cache);
            REQUIRE(sp.has_value());
            device.endFrame(*sp);
            REQUIRE(device.queues().wait(*sp).has_value());

            outAo.assign(pixelCount, 255u);
            if (enableGtao) {
                REQUIRE(device.buffers().invalidate(aoRb).has_value());
                REQUIRE(device.buffers().read(aoRb, 0u, std::as_writable_bytes(std::span{outAo})).has_value());
            }
            REQUIRE(device.buffers().invalidate(hdrRb).has_value());
            std::vector<std::uint16_t> hdrHalf(pixelCount * 4u);
            REQUIRE(device.buffers().read(hdrRb, 0u, std::as_writable_bytes(std::span{hdrHalf})).has_value());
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
            for (auto b : {frameBuf, lightBuf, depthUp, normUp, baseUp, matUp, emisUp, aoRb, hdrRb}) {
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

        auto aoAt = [&](const std::vector<std::uint8_t>& buf, std::uint32_t w, std::uint32_t x, std::uint32_t y) {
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

        // 3. Direct directional light (without IBL) and pure emissive pixels are unaffected by GTAO.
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
        INFO("cornerIblRatio=" << cornerIblRatio << " cornerAo=" << cornerAo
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
    const auto texA = graphA.createTexture(
        core::NameId::fromLiteral("TexA"), makeColor2D(32u, 32u));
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
    //    W1 overwrites T (Clear) -> E2 consumes W1. R1 must execute before W1 even when R2 is culled.
    arenaA.reset();
    graphA.reset(arenaA);
    const auto sharedTex = graphA.createTexture(
        core::NameId::fromLiteral("Shared"), makeColor2D(32u, 32u));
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

#ifdef AR_ENABLE_TEST_HOOKS
TEST_CASE(
    "RenderPipeline short-circuits prepare, rolls back on failure, and preserves prior formats",
    "[render-graph-gpu-exec-and-rollback]") {
    auto harness = RgGpuHarness::open(
        "rg-pipeline-prepare-rollback", rhi::BindingBackendPreference::Auto);
    auto& device = *harness.device;
    REQUIRE(device.shaders().loadManifest(fs::path(AR_TEST_SHADER_DIR)).has_value());

    render::PassPrepareContext ctx(device);
    render::RenderPipeline pipeline;

    // 1. Mid-core failure short-circuits and rolls back cleanly; subsequent retry succeeds.
    render::detail::failNextPipelinePrepareStepForTesting("Lighting");
    auto failedCore = pipeline.prepare(ctx, rhi::Format::Rgba8Unorm);
    CHECK_FALSE(failedCore.has_value());
    CHECK_FALSE(pipeline.isOutputPrepared(rhi::Format::Rgba8Unorm));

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
    "appendSceneView rejects inactive, mismatched-slot, stale-frame, and wrong-transparency ViewWork",
    "[render-graph-gpu-exec-and-rollback]") {
    auto harness =
        RgGpuHarness::open("rg-viewwork-slot-guard", rhi::BindingBackendPreference::Auto);
    auto& device = *harness.device;
    auto renderer = render::Renderer::create(device, fs::path(AR_TEST_SHADER_DIR));
    REQUIRE(renderer.has_value());

    render::ViewWork work{};
    work.worldFrame.emplace();
    render::ViewDesc view{};
    view.config.transparencyMode = render::TransparencyMode::SortedAlpha;

    // 1. No active frame -> rejected.
    CHECK_FALSE((*renderer)->activeFrameSlot().has_value());
    {
        auto r = render::appendSceneView(**renderer, device, view, work);
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().category == core::ErrorCategory::InvalidState);
    }

    // 2. Active frame slot mismatch against WorldFrame/ViewWork -> rejected.
    auto slot0 = (*renderer)->prepareFrame();
    REQUIRE(slot0.has_value());
    REQUIRE((*renderer)->activeFrameSlot().has_value());
    CHECK((*renderer)->activeFrameSlot()->frameIndex == slot0->frameIndex);
    CHECK((*renderer)->activeFrameSlot()->slotIndex == slot0->slotIndex);

    work.slotIndex = slot0->slotIndex;
    work.worldFrame->slot = slot0->slotIndex + 1u;
    {
        auto r = render::appendSceneView(**renderer, device, view, work);
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().category == core::ErrorCategory::InvalidState);
    }

    work.slotIndex = slot0->slotIndex + 1u;
    work.worldFrame->slot = work.slotIndex;
    {
        auto r = render::appendSceneView(**renderer, device, view, work);
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().category == core::ErrorCategory::InvalidState);
    }

    // 3. Matching slot & frameIndex but mismatched transparencyMode -> InvalidArguments.
    work.slotIndex = slot0->slotIndex;
    work.worldFrame->slot = slot0->slotIndex;
    work.frameIndex = slot0->frameIndex;
    work.preparedTransparencyMode = render::TransparencyMode::WeightedBlendedOIT;
    view.config.transparencyMode = render::TransparencyMode::SortedAlpha;
    {
        auto r = render::appendSceneView(**renderer, device, view, work);
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().category == core::ErrorCategory::InvalidArguments);
    }

    // 4. Cancelled frame -> activeFrameSlot becomes empty and ViewWork is rejected.
    (*renderer)->cancelFrame();
    CHECK_FALSE((*renderer)->activeFrameSlot().has_value());
    work.preparedTransparencyMode = render::TransparencyMode::SortedAlpha;
    {
        auto r = render::appendSceneView(**renderer, device, view, work);
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().category == core::ErrorCategory::InvalidState);
    }

    // 5. Stale ViewWork from a prior frame is rejected even after advancing frames to reuse slot.
    const auto staleWork = work;
    const std::uint32_t maxSlots = device.frameClock().maxFramesInFlight();
    std::optional<render::FrameSlotInfo> sameSlotNextFrame;
    for (std::uint32_t i = 0u; i < maxSlots + 1u; ++i) {
        auto next = (*renderer)->prepareFrame();
        REQUIRE(next.has_value());
        if (next->slotIndex == staleWork.slotIndex && next->frameIndex != *staleWork.frameIndex) {
            sameSlotNextFrame = *next;
            break;
        }
        (*renderer)->cancelFrame();
    }
    REQUIRE(sameSlotNextFrame.has_value());
    {
        auto r = render::appendSceneView(**renderer, device, view, staleWork);
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().category == core::ErrorCategory::InvalidState);
    }
    (*renderer)->cancelFrame();

    REQUIRE((*renderer)->close().has_value());
    renderer->reset();
    harness.closeAndVerifyClean();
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
