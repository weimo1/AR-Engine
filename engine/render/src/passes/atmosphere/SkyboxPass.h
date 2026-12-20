#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>

#include "FrameGpu.h"
#include "core/Error.h"
#include "params/AtmosphereParams.h"
#include "passes/common/FrameBlackboard.h"
#include "passes/common/FullscreenPass.h"
#include "passes/common/RenderContext.h"
#include "rhi/Binding.h"
#include "rhi/Handles.h"

namespace ar::render {

template <> struct ShaderPushContract<gpu::RenderSkyboxPushParams> {
    using P = gpu::RenderSkyboxPushParams;
    static constexpr std::string_view kDefaultLabel = "Skybox";
    static constexpr FullscreenWriteMode kDefaultWriteMode = FullscreenWriteMode::PreserveBlend;
    static constexpr std::array<ShaderSlotSpec<P>, 4> kSlots = {{
        depthSlot(&P::depthSlot, "depthSlot"),
        cubeSlot(&P::environmentSlot, "environmentSlot"),
        bufferSlot<gpu::FrameGpu>(&P::frameSlot, "frameSlot"),
        samplerSlot(&P::samplerSlot, "samplerSlot"),
    }};

    static std::string summarizePush(const P& push) {
        return "intensity=" + std::to_string(push.intensity) +
               " rotation=" + std::to_string(push.rotationRadians);
    }
};

struct SkyboxInputs {
    RgTexture hdr{}, depth{}, environment{};
    RgBuffer frame{};
    float intensity = 1.F;
    float rotationRadians = 0.F;
};

// Perspective FrameGpu only. Load preserves foreground HDR; release before BindingSystem closes.
class SkyboxPass {
public:
    SkyboxPass() = default;
    SkyboxPass(const SkyboxPass&) = delete;
    SkyboxPass& operator=(const SkyboxPass&) = delete;

    [[nodiscard]] std::expected<void, core::Error> prepare(
        PassPrepareContext& context, std::optional<std::uint32_t> sharedSamplerSlot = std::nullopt);
    [[nodiscard]] Texture render(
        RenderContext& ctx,
        TextureTarget& hdrTarget,
        Texture depth,
        Texture environment,
        Buffer camera,
        float intensity = 1.F,
        float rotationRadians = 0.F) const;
    [[nodiscard]] std::expected<RgTexture, core::Error>
    addToGraph(RenderGraph& graph, const SkyboxInputs& inputs) const;
    [[nodiscard]] std::expected<RgTexture, core::Error> addToGraph(
        RenderGraph& graph,
        FrameBlackboard& bb,
        RgTexture environment,
        float intensity = 1.F,
        float rotationRadians = 0.F) const;
    void release(rhi::BindingSystem& binding) noexcept;

private:
    FullscreenProgram<gpu::RenderSkyboxPushParams> m_skybox{};
    PassSamplerSlot m_sampler{};
};

} // namespace ar::render
