#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>

#include "core/Error.h"
#include "params/PostProcessParams.h"
#include "passes/common/FullscreenPass.h"
#include "passes/common/RenderContext.h"
#include "render/View.h"
#include "rhi/Binding.h"
#include "rhi/Handles.h"
#include "rhi/Types.h"

namespace ar::render {

template <> struct ShaderPushContract<gpu::RenderFxaaPushParams> {
    using P = gpu::RenderFxaaPushParams;
    static constexpr std::string_view kDefaultLabel = "FxaaPass";
    static constexpr std::array<float, 4> kDefaultDebugColor{0.42F, 0.78F, 0.92F, 1.0F};
    static constexpr std::array<ShaderSlotSpec<P>, 2> kSlots = {{
        colorSlot(&P::sourceSlot, "sourceSlot", rhi::Format::Undefined, false),
        samplerSlot(&P::samplerSlot, "samplerSlot"),
    }};

    static std::string summarizePush(const P& push) {
        return "out=" + std::to_string(push.outputWidth) + "x" + std::to_string(push.outputHeight) +
               " subpixel=" + std::to_string(push.subpixelQuality);
    }
};

// Autonomous LDR FXAA 3.11 edge antialiasing pass executed after DisplayPass and before OverlayPass
// so UI text remains crisp. Stateless per invocation: one instance may register multiple times in
// the same RenderGraph with independent inputs, outputs, and settings.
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

    [[nodiscard]] Texture render(
        RenderContext& ctx,
        Texture ldrSource,
        TextureTarget& outputTarget,
        FxaaSettings settings = {},
        std::uint32_t samplerSlotOverride = 0u) const;

    [[nodiscard]] std::expected<RgTexture, core::Error> addToGraph(
        RenderGraph& graph,
        RgTexture ldrSource,
        RgTexture outputTarget,
        FxaaSettings settings = {},
        const SharedSamplerSlots& frameSamplers = {}) const;

    void release(rhi::BindingSystem& binding) noexcept;

    [[nodiscard]] bool isPrepared() const noexcept {
        return m_fxaa.valid() && m_sampler.valid();
    }
    [[nodiscard]] std::uint32_t linearSamplerSlot() const noexcept {
        return m_sampler.slot();
    }

private:
    FullscreenProgram<gpu::RenderFxaaPushParams> m_fxaa{};
    rhi::Format m_format = rhi::Format::Undefined;
    PassSamplerSlot m_sampler{};
};

} // namespace ar::render
