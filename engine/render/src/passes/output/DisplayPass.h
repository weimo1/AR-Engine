#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>

#include "core/Error.h"
#include "params/OutputParams.h"
#include "passes/common/FrameBlackboard.h"
#include "passes/common/FullscreenPass.h"
#include "passes/common/RenderContext.h"
#include "render/View.h"
#include "rhi/Binding.h"
#include "rhi/Handles.h"
#include "rhi/Types.h"

namespace ar::render {

template <> struct ShaderPushContract<gpu::RenderDisplayPushParams> {
    using P = gpu::RenderDisplayPushParams;
    static constexpr std::string_view kDefaultLabel = "DisplayPass";
    static constexpr FullscreenWriteMode kDefaultWriteMode = FullscreenWriteMode::Clear;
    static constexpr std::array<float, 4> kDefaultDebugColor{0.88F, 0.56F, 0.22F, 1.0F};
    static constexpr std::array<ShaderSlotSpec<P>, 4> kSlots = {{
        depthOrColorSlot(
            &P::sourceImageSlot, "sourceImageSlot", rhi::Format::Undefined, false, false),
        optionalDepthSlot(&P::depthImageSlot, "depthImageSlot", true),
        optionalColorSlot(&P::bloomImageSlot, "bloomImageSlot", rhi::Format::Undefined, true),
        samplerSlot(&P::samplerSlot, "samplerSlot"),
    }};

    static std::string summarizePush(const P& push) {
        return "viewMode=" + std::to_string(push.viewMode) +
               " out=" + std::to_string(push.outputWidth) + "x" +
               std::to_string(push.outputHeight) + " exposureEV=" + std::to_string(push.exposureEV);
    }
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
    RgTexture motion{};
    RgTexture taaDebugVis{};
    RgTexture sharpenDebugVis{};
    RgTexture gtaoDebugVis{};
    RgTexture hzbDebugVis{};
    RgTexture sdsmDebugVis{};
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

    [[nodiscard]] Texture render(
        RenderContext& ctx,
        const ViewDesc& view,
        const DisplayPassInputs& inputs,
        TextureTarget& outputTarget) const;

    [[nodiscard]] std::expected<RgTexture, core::Error> addToGraph(
        RenderGraph& graph,
        const ViewDesc& view,
        const DisplayPassInputs& inputs,
        RgTexture outputTarget) const;

    [[nodiscard]] std::expected<RgTexture, core::Error> addToGraph(
        RenderGraph& graph,
        const ViewDesc& view,
        FrameBlackboard& bb,
        RgTexture outputTarget) const;

    void release(rhi::BindingSystem& binding) noexcept;

    [[nodiscard]] bool isPrepared() const noexcept {
        return m_display.valid() && m_sampler.valid();
    }

private:
    rhi::Format m_preparedFormat = rhi::Format::Undefined;
    FullscreenProgram<gpu::RenderDisplayPushParams> m_display{};
    PassSamplerSlot m_sampler{};
};

} // namespace ar::render
