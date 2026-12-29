#pragma once

#include <cstdint>
#include <expected>
#include <optional>

#include "core/Error.h"
#include "passes/common/FullscreenPass.h"
#include "passes/common/RenderContext.h"
#include "render/frame/RenderPipelineTypes.h"
#include "render/graph/RenderGraphTypes.h"
#include "render/lighting/DirectionalShadow.h"
#include "rhi/Binding.h"
#include "rhi/Handles.h"

namespace ar::render {

// Dual-variant directional shadow pass:
// - Opaque casters execute on the pure depth-only pipeline (position-only, no FS, zero alpha
//   reads).
// - Optional Alpha-Mask casters execute inside the same depth pass on the independent cutout
//   pipeline (position + UV, shared material_alpha.glsl discard rule).
// Optional indirect commands must be generated for the LIGHT view, not the main camera.
class ShadowPass {
public:
    ShadowPass() = default;
    ~ShadowPass() = default;
    ShadowPass(const ShadowPass&) = delete;
    ShadowPass& operator=(const ShadowPass&) = delete;

    [[nodiscard]] std::expected<void, core::Error>
    prepare(PassPrepareContext& ctx, std::optional<std::uint32_t> sharedSamplerSlot = std::nullopt);
    [[nodiscard]] Texture render(
        RenderContext& ctx,
        const SceneGeometryInputs& casters,
        const DirectionalShadowView& light,
        std::optional<SceneGeometryInputs> maskCasters = std::nullopt) const;
    [[nodiscard]] std::expected<RgTexture, core::Error> addToGraph(
        RenderGraph& graph,
        const SceneGeometryInputs& casters,
        const DirectionalShadowView& light,
        std::optional<SceneGeometryInputs> maskCasters = std::nullopt) const;
    [[nodiscard]] Texture renderCascades(
        RenderContext& ctx,
        const CascadeShadowSet& cascades,
        std::span<const SceneGeometryInputs> cascadeCasters,
        std::span<const std::optional<SceneGeometryInputs>> cascadeMaskCasters = {}) const;
    [[nodiscard]] std::expected<RgTexture, core::Error> addCascadesToGraph(
        RenderGraph& graph,
        const CascadeShadowSet& cascades,
        std::span<const SceneGeometryInputs> cascadeCasters,
        std::span<const std::optional<SceneGeometryInputs>> cascadeMaskCasters = {}) const;
    // T145.3 GPU-driven cascade depth rendering: reads lightViewProj[c] directly from the
    // GPU-produced ShadowCascadeGpu SSBO with zero CPU readback.
    [[nodiscard]] Texture renderGpuCascades(
        RenderContext& ctx,
        RgBuffer shadowCascadeBuffer,
        std::uint32_t cascadeCount,
        std::uint32_t resolution,
        std::span<const SceneGeometryInputs> cascadeCasters,
        std::span<const std::optional<SceneGeometryInputs>> cascadeMaskCasters = {}) const;
    [[nodiscard]] std::expected<RgTexture, core::Error> addGpuCascadesToGraph(
        RenderGraph& graph,
        RgBuffer shadowCascadeBuffer,
        std::uint32_t cascadeCount,
        std::uint32_t resolution,
        std::span<const SceneGeometryInputs> cascadeCasters,
        std::span<const std::optional<SceneGeometryInputs>> cascadeMaskCasters = {}) const;
    void release(rhi::BindingSystem& binding) noexcept;

private:
    rhi::PipelineHandle m_pipeline{};
    rhi::PipelineHandle m_alphaMaskPipeline{};
    PassSamplerSlot m_sampler{};
    std::uint32_t m_maxIndirectDraws = 0u;
    bool m_supportsIndirect = false;
};

} // namespace ar::render
