#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>

#include "FrameGpu.h"
#include "LightGpu.h"
#include "ShadowCascadeGpu.h"
#include "core/Error.h"
#include "params/LightingParams.h"
#include "passes/common/RenderContext.h"
#include "render/frame/RenderPipelineTypes.h"
#include "render/graph/RenderGraphTypes.h"
#include "rhi/Binding.h"
#include "rhi/Handles.h"
#include "rhi/Types.h"

namespace ar::render {

template <> struct ShaderPushContract<gpu::RenderLightingPushParams> {
    using P = gpu::RenderLightingPushParams;
    static constexpr std::string_view kDefaultLabel = "DeferredLighting";
    static constexpr FullscreenWriteMode kDefaultWriteMode = FullscreenWriteMode::Clear;
    static constexpr std::array<ShaderSlotSpec<P>, 16> kSlots = {{
        colorSlot(&P::baseSlot, "baseSlot", rhi::Format::Rgba8Unorm, false),
        colorSlot(&P::normalSlot, "normalSlot", rhi::Format::Rgba16Float, false),
        colorSlot(&P::materialSlot, "materialSlot", rhi::Format::Rg8Unorm, false),
        colorSlot(&P::emissiveSlot, "emissiveSlot", rhi::Format::Rgba16Float, false),
        depthSlot(&P::depthSlot, "depthSlot", true, false),
        bufferSlot<gpu::FrameGpu>(&P::frameSlot, "frameSlot"),
        bufferSlot<gpu::LightGpu>(&P::lightSlot, "lightSlot"),
        samplerSlot(&P::linearSampler, "linearSampler"),
        samplerSlot(&P::shadowSampler, "shadowSampler"),
        optionalBufferSlot<gpu::LocalLightGpu>(&P::localLightsSlot, "localLightsSlot"),
        optionalDepthOrArraySlot(&P::shadowSlot, "shadowSlot", true),
        optionalBufferSlot<gpu::ShadowCascadeGpu>(&P::shadowCascadeSlot, "shadowCascadeSlot"),
        optionalCubeSlot(&P::irradianceSlot, "irradianceSlot"),
        optionalCubeSlot(&P::specularSlot, "specularSlot"),
        optionalColorSlot(&P::brdfSlot, "brdfSlot", rhi::Format::Undefined, true),
        optionalColorSlot(&P::gtaoSlot, "gtaoSlot", rhi::Format::Undefined, true),
    }};

    static std::string summarizePush(const P& push) {
        return "flags=0x" + std::to_string(push.flags) +
               " localLights=" + std::to_string(push.localLightCount) +
               " bias=" + std::to_string(push.depthBias);
    }
};
struct FrameBlackboard;

struct DeferredLightingInputs {
    GBufferOutputs gbuffer{};
    RgBuffer frame{}, light{};
    RgBuffer localLights{};
    std::uint32_t localLightCount = 0u;
    std::optional<RgTexture> shadow{};
    std::optional<RgBuffer> shadowCascades{};
    std::uint32_t shadowCascadeCount = 1u;
    bool visualizeCascades = false;
    std::optional<LightingEnvironmentInputs> environment{};
    std::optional<RgTexture> screenSpaceAo{};
    float receiverDepthBias = .0005F;
    float pcfRadiusTexels = 1.F;
    bool debugVisualizeGtao = false;
};

// FrameGpu.view is a rigid camera transform; normal GBuffer values are in view space.
// Graph owns HDR/texture bindings; call release before BindingSystem shutdown.
class DeferredLightingPass {
public:
    DeferredLightingPass() = default;
    DeferredLightingPass(const DeferredLightingPass&) = delete;
    DeferredLightingPass& operator=(const DeferredLightingPass&) = delete;

    [[nodiscard]] std::expected<void, core::Error> prepare(
        PassPrepareContext& ctx,
        std::optional<std::array<std::uint32_t, 2>> sharedSamplerSlots = std::nullopt);
    [[nodiscard]] Texture
    render(RenderContext& ctx, const DeferredLightingInputs& inputs, rhi::Extent2D extent) const;
    [[nodiscard]] std::expected<RgTexture, core::Error> addToGraph(
        RenderGraph& graph, const DeferredLightingInputs& inputs, rhi::Extent2D extent) const;
    [[nodiscard]] std::expected<RgTexture, core::Error> addToGraph(
        RenderGraph& graph,
        FrameBlackboard& bb,
        rhi::Extent2D extent,
        std::optional<LightingEnvironmentInputs> environment = std::nullopt,
        float receiverDepthBias = .0005F,
        float pcfRadiusTexels = 1.F,
        bool debugVisualizeGtao = false) const;
    void release(rhi::BindingSystem& binding) noexcept;

private:
    FullscreenProgram<gpu::RenderLightingPushParams> m_lighting{};
    std::array<rhi::BindlessHandle, 2> m_samplers{};
    std::array<std::uint32_t, 2> m_samplerSlots{};
};

} // namespace ar::render
