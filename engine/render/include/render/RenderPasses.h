#pragma once

#include <cstdint>
#include <expected>
#include <span>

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

struct DisplayPassInputs {
    RgTexture hdr{};
    RgTexture baseColor{};
    RgTexture normal{};
    RgTexture material{};
    RgTexture depth{};
    RgTexture shadowDepth{};
    RgTexture emissiveAo{};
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
