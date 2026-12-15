#pragma once

#include <cstdint>
#include <expected>
#include <span>
#include <string_view>

#include "core/Error.h"
#include "render/EffectPass.h"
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

    [[nodiscard]] std::expected<BloomPassOutputs, core::Error>
    addToGraph(RenderGraph& graph, FrameBlackboard& bb, const PostProcessSettings& settings) const;

    void release(rhi::BindingSystem& binding) noexcept;

    [[nodiscard]] static std::uint32_t
    computeMipCount(rhi::Extent2D hdrExtent, std::uint32_t requestedMips) noexcept;

private:
    rhi::PipelineHandle m_downPipeline{};
    rhi::PipelineHandle m_upPipeline{};
    rhi::BindlessHandle m_linearSamplerBinding{};
    std::uint32_t m_linearSamplerSlot = 0u;
    std::uint64_t m_bindingEpoch = 0u;
};

struct FxaaSettings {
    float contrastThreshold = 0.0312F;
    float relativeThreshold = 0.125F;
    float subpixelQuality = 0.75F;
};

// Autonomous LDR FXAA 3.11 edge antialiasing pass executed after DisplayPass and before OverlayPass
// so UI text remains crisp. Stateless per invocation: one instance may register multiple times in
// the same RenderGraph with independent inputs, outputs, and settings.
class FxaaPass final : public FullscreenEffectPass {
public:
    FxaaPass() = default;
    ~FxaaPass() override = default;

    FxaaPass(const FxaaPass&) = delete;
    FxaaPass& operator=(const FxaaPass&) = delete;

    [[nodiscard]] std::string_view name() const noexcept override {
        return "FxaaPass";
    }
    [[nodiscard]] std::string_view fragmentShader() const noexcept override {
        return "render_fxaa.frag";
    }
    [[nodiscard]] rhi::Format outputFormat() const noexcept override {
        return m_format;
    }
    [[nodiscard]] std::array<float, 4> debugColor() const noexcept override {
        return {0.42F, 0.78F, 0.92F, 1.0F};
    }

    [[nodiscard]] std::expected<void, core::Error> prepare(
        PassPrepareContext& ctx,
        rhi::Format outputFormat,
        std::optional<std::uint32_t> sharedLinearSamplerSlot = std::nullopt);

    [[nodiscard]] std::expected<RgTexture, core::Error> addToGraph(
        RenderGraph& graph,
        RgTexture ldrSource,
        RgTexture outputTarget,
        FxaaSettings settings = {},
        const SharedSamplerSlots& frameSamplers = {}) const;

    [[nodiscard]] std::expected<RgTexture, core::Error> addToGraph(
        RenderGraph& graph,
        FrameBlackboard& bb,
        RgTexture outputTarget,
        FxaaSettings settings = {}) const;

    void release(rhi::BindingSystem& binding) noexcept;

    [[nodiscard]] bool isPrepared() const noexcept {
        return prepared();
    }
    [[nodiscard]] std::uint32_t linearSamplerSlot() const noexcept {
        return m_samplerSlotOverride != 0u ? m_samplerSlotOverride : preparedSamplers().linearClamp;
    }

private:
    rhi::Format m_format = rhi::Format::Undefined;
    rhi::BindlessHandle m_ownedSampler{};
    std::uint32_t m_samplerSlotOverride = 0u;
};

// Interactive Shader Lab HDR experiment pass (P1.3). Executes between HDR lighting/skybox and Bloom
// when ViewConfig::postProcess.shaderLab.enabled is true; zero passes when disabled.
class ShaderLabPass final : public FullscreenEffectPass {
public:
    ShaderLabPass() = default;
    ~ShaderLabPass() override = default;

    ShaderLabPass(const ShaderLabPass&) = delete;
    ShaderLabPass& operator=(const ShaderLabPass&) = delete;

    [[nodiscard]] std::string_view name() const noexcept override {
        return "ShaderLabPass";
    }
    [[nodiscard]] std::string_view fragmentShader() const noexcept override {
        return "render_shader_lab.frag";
    }
    [[nodiscard]] rhi::Format outputFormat() const noexcept override {
        return rhi::Format::Rgba16Float;
    }
    [[nodiscard]] std::array<float, 4> debugColor() const noexcept override {
        return {0.85F, 0.35F, 0.85F, 1.0F};
    }

    [[nodiscard]] std::expected<void, core::Error> prepare(PassPrepareContext& ctx);

    [[nodiscard]] std::expected<RgTexture, core::Error> addToGraph(
        RenderGraph& graph,
        RgTexture hdrSource,
        RgTexture outputTarget,
        const ShaderLabParams& params,
        const SharedSamplerSlots& frameSamplers = {}) const;

    [[nodiscard]] std::expected<RgTexture, core::Error>
    addToGraph(RenderGraph& graph, FrameBlackboard& bb, const ShaderLabParams& params) const;
};

// Autonomous 2-stage Ground Truth Ambient Occlusion pass (E1c):
//   Stage 1 (GtaoMain): spatial horizon-based GTAO in view space (R8Unorm).
//   Stage 2 (GtaoBlur): 5x5 depth/normal-aware edge-preserving bilateral filter (R8Unorm).
// Writes filtered AO to FrameBlackboard::post.screenSpaceAo; zero passes when disabled.
class GtaoPass {
public:
    GtaoPass() = default;
    ~GtaoPass() = default;

    GtaoPass(const GtaoPass&) = delete;
    GtaoPass& operator=(const GtaoPass&) = delete;

    [[nodiscard]] std::expected<void, core::Error> prepare(PassPrepareContext& ctx);

    [[nodiscard]] std::expected<RgTexture, core::Error>
    addToGraph(RenderGraph& graph, FrameBlackboard& bb, const PostProcessSettings& settings) const;

    void release() noexcept;

    [[nodiscard]] bool isPrepared() const noexcept {
        return m_mainPipeline.valid() && m_blurPipeline.valid();
    }

private:
    rhi::PipelineHandle m_mainPipeline{};
    rhi::PipelineHandle m_blurPipeline{};
    std::uint64_t m_bindingEpoch = 0u;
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

    [[nodiscard]] RgTexture addToGraph(
        RenderGraph& graph,
        const ViewDesc& view,
        FrameBlackboard& bb,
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
