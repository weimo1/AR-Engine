#pragma once

#include <cstdint>
#include <expected>
#include <span>
#include <string_view>

#include "core/Error.h"
#include "render/OverlayData.h"
#include "render/PassContext.h"
#include "render/RenderGraph.h"
#include "render/RenderGraphTypes.h"
#include "render/View.h"
#include "rhi/Binding.h"
#include "rhi/Handles.h"
#include "rhi/Types.h"

namespace ar::render {

// Standard single-target fullscreen triangle PSO specification (loads "fullscreen.vert",
// CullMode::None, depth test/write disabled).
struct FullscreenPipelineDesc {
    std::string_view fragmentShader{};
    rhi::Format colorFormat = rhi::Format::Undefined;
    rhi::BlendState blend{};
    std::string_view debugName{};
};

[[nodiscard]] std::expected<rhi::PipelineHandle, core::Error>
prepareFullscreenPipeline(PassPrepareContext& ctx, const FullscreenPipelineDesc& desc);

// Compatibility triangle migrated from the legacy presentation recorder. Shader words remain
// fixed for this pass lifetime; modules and PSOs belong to the device libraries.
class TrianglePass {
public:
    TrianglePass() = default;
    TrianglePass(const TrianglePass&) = delete;
    TrianglePass& operator=(const TrianglePass&) = delete;
    [[nodiscard]] std::expected<void, core::Error> prepare(
        PassPrepareContext&,
        rhi::Format,
        std::span<const std::uint32_t> vertex,
        std::span<const std::uint32_t> fragment);
    [[nodiscard]] std::expected<RgTexture, core::Error>
    addToGraph(RenderGraph&, RgTexture output, rhi::ClearColorValue clear) const;

private:
    rhi::ShaderHandle m_vertex{}, m_fragment{};
    rhi::PipelineHandle m_pipeline{};
    rhi::Format m_format = rhi::Format::Undefined;
    std::uint64_t m_vertexHash = 0, m_fragmentHash = 0;
};

struct BindingSampleInputs {
    RgBindlessGroup textures{};
    std::uint32_t defaultTextureSlot = rhi::kBindlessDefaultSlot;
    std::uint32_t slot1TextureSlot = rhi::kBindlessDefaultSlot;
    std::uint32_t blueTextureSlot = rhi::kBindlessDefaultSlot;
};

// Compatibility bindless-sampling demonstration migrated from legacy SetBindingSample.
// Preserves the 4-strip sampling contract (default white, slot1 nearest, blue nearest,
// slot1 linear) and supports runtime slot retirement/reuse verification.
// Release its samplers before BindingSystem shutdown.
class BindingSamplePass {
public:
    BindingSamplePass() = default;
    BindingSamplePass(const BindingSamplePass&) = delete;
    BindingSamplePass& operator=(const BindingSamplePass&) = delete;

    [[nodiscard]] std::expected<void, core::Error>
    prepare(PassPrepareContext& ctx, rhi::Format format);

    [[nodiscard]] std::expected<RgTexture, core::Error> addToGraph(
        RenderGraph& graph,
        const BindingSampleInputs& inputs,
        RgTexture output,
        rhi::ClearColorValue clear) const;

    void release(rhi::BindingSystem& bindings) noexcept;

private:
    rhi::PipelineHandle m_pipeline{};
    rhi::BindlessHandle m_nearestSampler{};
    rhi::BindlessHandle m_linearSampler{};
    std::uint32_t m_nearestSamplerSlot = 0u;
    std::uint32_t m_linearSamplerSlot = 0u;
    rhi::Format m_format = rhi::Format::Undefined;
};

struct GpuDrivenDemoInputs {
    RgBuffer planes{};
    RgBuffer objects{};
    RgBuffer vertices{};
    std::uint32_t objectCount = 0u;
    std::uint32_t capacity = 0u;
};

// Compatibility GPU-driven compute-cull + indirect-draw demonstration migrated from legacy
// RhiSession::gpuDriven. Clears indirect commands/counters, culls bounding spheres against
// 6 frustum planes on Compute, and draws surviving triangles indirectly.
class GpuDrivenDemoPass {
public:
    GpuDrivenDemoPass() = default;
    GpuDrivenDemoPass(const GpuDrivenDemoPass&) = delete;
    GpuDrivenDemoPass& operator=(const GpuDrivenDemoPass&) = delete;

    [[nodiscard]] std::expected<void, core::Error>
    prepare(PassPrepareContext& ctx, rhi::Format format);

    [[nodiscard]] std::expected<RgTexture, core::Error> addToGraph(
        RenderGraph& graph,
        const GpuDrivenDemoInputs& inputs,
        RgTexture output,
        rhi::ClearColorValue clear) const;

    // Vulkan vkCmdDrawIndirect requires drawCount <= 1 without multiDrawIndirect, and
    // drawCount <= maxDrawIndirectCount when enabled. Returns the legal per-call batch size.
    [[nodiscard]] static constexpr std::uint32_t maxDrawsPerIndirectCall(
        bool supportsMultiDrawIndirect, std::uint32_t maxDrawIndirectCount) noexcept {
        if (!supportsMultiDrawIndirect || maxDrawIndirectCount <= 1u) {
            return 1u;
        }
        return maxDrawIndirectCount;
    }

private:
    rhi::PipelineHandle m_cullPipeline{};
    rhi::PipelineHandle m_drawPipeline{};
    rhi::Format m_format = rhi::Format::Undefined;
    std::uint32_t m_maxDrawsPerCall = 1u;
};

struct DisplayPassInputs {
    RgTexture hdr{};
    RgTexture bloom{};
    RgTexture baseColor{};
    RgTexture normal{};
    RgTexture material{};
    RgTexture depth{};
    RgTexture shadowDepth{};
    RgTexture emissiveAo{};
};

struct BloomPassOutputs {
    RgTexture bloom{};
    std::uint32_t mipLevels = 0u;
};

// Autonomous HDR multi-mip Bloom pass (Jimenez 13-tap Karis prefilter + downsample + 3x3 tent
// additive upsample). Zero passes and zero transient images are created when disabled.
class BloomPass {
public:
    BloomPass() = default;
    ~BloomPass() = default;

    BloomPass(const BloomPass&) = delete;
    BloomPass& operator=(const BloomPass&) = delete;

    [[nodiscard]] std::expected<void, core::Error> prepare(
        PassPrepareContext& ctx,
        std::optional<std::uint32_t> sharedLinearSamplerSlot = std::nullopt);

    [[nodiscard]] std::expected<BloomPassOutputs, core::Error>
    addToGraph(RenderGraph& graph, RgTexture hdrSource, const PostProcessSettings& settings) const;

    void release(rhi::BindingSystem& binding) noexcept;

    [[nodiscard]] static std::uint32_t
    computeMipCount(rhi::Extent2D hdrExtent, std::uint32_t requestedMips) noexcept;

private:
    rhi::PipelineHandle m_downPipeline{};
    rhi::PipelineHandle m_upPipeline{};
    rhi::BindlessHandle m_linearSamplerBinding{};
    std::uint32_t m_linearSamplerSlot = 0u;
};

// Autonomous LDR FXAA 3.11 edge antialiasing pass executed after DisplayPass and before OverlayPass
// so UI text remains crisp.
class FxaaPass {
public:
    FxaaPass() = default;
    ~FxaaPass() = default;

    FxaaPass(const FxaaPass&) = delete;
    FxaaPass& operator=(const FxaaPass&) = delete;

    [[nodiscard]] std::expected<void, core::Error> prepare(
        PassPrepareContext& ctx,
        rhi::Format outputFormat,
        std::optional<std::uint32_t> sharedLinearSamplerSlot = std::nullopt);

    [[nodiscard]] RgTexture
    addToGraph(RenderGraph& graph, RgTexture ldrSource, RgTexture outputTarget) const;

    void release(rhi::BindingSystem& binding) noexcept;

    [[nodiscard]] bool isPrepared() const noexcept {
        return m_pipeline.valid() && m_linearSamplerSlot != 0u;
    }

private:
    rhi::Format m_preparedFormat = rhi::Format::Undefined;
    rhi::PipelineHandle m_pipeline{};
    rhi::BindlessHandle m_linearSamplerBinding{};
    std::uint32_t m_linearSamplerSlot = 0u;
};

// Autonomous HDR->FilmACES->sRGB & 8-channel DebugView pass.
// Declares ONLY the upstream inputs required by the active DebugViewMode so RenderGraph dead-pass
// culling automatically prunes unused shadow/lighting/skybox passes.
class DisplayPass {
public:
    DisplayPass() = default;
    ~DisplayPass() = default;

    DisplayPass(const DisplayPass&) = delete;
    DisplayPass& operator=(const DisplayPass&) = delete;

    [[nodiscard]] std::expected<void, core::Error> prepare(
        PassPrepareContext& ctx,
        rhi::Format outputFormat,
        std::optional<std::uint32_t> sharedLinearSamplerSlot = std::nullopt);

    [[nodiscard]] RgTexture addToGraph(
        RenderGraph& graph,
        const ViewDesc& view,
        const DisplayPassInputs& inputs,
        RgTexture outputTarget) const;

    void release(rhi::BindingSystem& binding) noexcept;

    [[nodiscard]] bool isPrepared() const noexcept {
        return m_pipeline.valid() && m_linearSamplerSlot != 0u;
    }

private:
    rhi::Format m_preparedFormat = rhi::Format::Undefined;
    rhi::PipelineHandle m_pipeline{};
    rhi::BindlessHandle m_linearSamplerBinding{};
    std::uint32_t m_linearSamplerSlot = 0u;
};

struct OverlayPassInputs {
    RgBuffer vertexBuffer{};
    RgBuffer indexBuffer{};
    std::span<const OverlayTextureBinding> textures;
    OverlayDrawData drawData{};
};

// Autonomous engine-agnostic UI / offscreen viewport compositing pass.
// Samples all declared UI/viewport textures through RenderGraph access tokens (zero hardcoded
// physical heap/set slots, dual-bit sRGB decoding to avoid double-gamma on sRGB swapchains).
class OverlayPass {
public:
    OverlayPass() = default;
    ~OverlayPass() = default;

    OverlayPass(const OverlayPass&) = delete;
    OverlayPass& operator=(const OverlayPass&) = delete;

    [[nodiscard]] std::expected<void, core::Error> prepare(
        PassPrepareContext& ctx,
        rhi::Format outputFormat,
        std::optional<std::uint32_t> sharedLinearSamplerSlot = std::nullopt);

    [[nodiscard]] RgTexture addToGraph(
        RenderGraph& graph,
        const OverlayPassInputs& inputs,
        RgTexture outputTarget,
        bool clearOutput,
        bool targetIsSrgb) const;

    void release(rhi::BindingSystem& binding) noexcept;

    [[nodiscard]] bool isPrepared() const noexcept {
        return m_pipeline.valid() && m_linearSamplerSlot != 0u;
    }

private:
    rhi::Format m_preparedFormat = rhi::Format::Undefined;
    rhi::PipelineHandle m_pipeline{};
    rhi::BindlessHandle m_linearSamplerBinding{};
    std::uint32_t m_linearSamplerSlot = 0u;
};

} // namespace ar::render
