#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <optional>
#include <string_view>

#include "core/Error.h"
#include "passes/common/EffectPass.h"
#include "passes/common/FrameBlackboard.h"
#include "render/graph/PassContext.h"
#include "render/graph/RenderGraph.h"
#include "render/graph/RenderGraphTypes.h"
#include "render/graph/SharedSamplerSlots.h"
#include "rhi/Binding.h"
#include "rhi/Handles.h"
#include "rhi/Types.h"

namespace ar::render {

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

} // namespace ar::render
