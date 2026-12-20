#include "passes/output/OverlayPass.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <span>
#include <string>
#include <utility>

#include "params/OutputParams.h"
#include "passes/common/CheckedGraphPass.h"
#include "core/Uuid.h"
#include "rhi/Pipeline.h"
#include "rhi/Sampler.h"
#include "rhi/Shader.h"

namespace ar::render {

std::expected<void, core::Error> OverlayPass::prepare(
    PassPrepareContext& ctx,
    rhi::Format outputFormat,
    std::optional<std::uint32_t> sharedLinearSamplerSlot) {
    if (outputFormat == rhi::Format::Undefined) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "OverlayPass::prepare requires a valid output color format"});
    }

    auto stagedSampler = m_sampler.stage(
        ctx,
        "OverlayPass",
        rhi::SamplerPreset::LinearClamp,
        &SharedSamplerSlots::linearClamp,
        sharedLinearSamplerSlot);
    if (!stagedSampler) {
        return std::unexpected(std::move(stagedSampler.error()));
    }

    rhi::PipelineHandle candidatePipeline = m_pipeline;
    if (!m_pipeline.valid() || m_preparedFormat != outputFormat) {
        auto vert = ctx.shaders().getOrLoad(core::NameId::fromLiteral("render_overlay.vert"));
        if (!vert) {
            return std::unexpected(std::move(vert.error()));
        }
        auto frag = ctx.shaders().getOrLoad(core::NameId::fromLiteral("render_overlay.frag"));
        if (!frag) {
            return std::unexpected(std::move(frag.error()));
        }

        rhi::GraphicsPipelineDesc desc{};
        desc.vertexShader = *vert;
        desc.fragmentShader = *frag;
        desc.vertexInput.bindings = {rhi::VertexBindingDesc{
            0u,
            static_cast<std::uint32_t>(sizeof(OverlayVertex)),
            rhi::VertexInputRate::PerVertex}};
        desc.vertexInput.attributes = {
            rhi::VertexAttributeDesc{
                0u,
                0u,
                rhi::Format::Rg32Float,
                static_cast<std::uint32_t>(offsetof(OverlayVertex, x))},
            rhi::VertexAttributeDesc{
                1u,
                0u,
                rhi::Format::Rg32Float,
                static_cast<std::uint32_t>(offsetof(OverlayVertex, u))},
            rhi::VertexAttributeDesc{
                2u,
                0u,
                rhi::Format::Rgba8Unorm,
                static_cast<std::uint32_t>(offsetof(OverlayVertex, rgba8))}};
        desc.raster.cullMode = rhi::CullMode::None;
        desc.depthStencil.depthTestEnable = false;
        desc.depthStencil.depthWriteEnable = false;
        desc.colorFormats[0] = outputFormat;
        desc.colorFormatCount = 1u;
        desc.colorBlends[0].enable = true;
        desc.colorBlends[0].srcColor = rhi::BlendFactor::SrcAlpha;
        desc.colorBlends[0].dstColor = rhi::BlendFactor::OneMinusSrcAlpha;
        desc.colorBlends[0].colorOp = rhi::BlendOp::Add;
        desc.colorBlends[0].srcAlpha = rhi::BlendFactor::One;
        desc.colorBlends[0].dstAlpha = rhi::BlendFactor::OneMinusSrcAlpha;
        desc.colorBlends[0].alphaOp = rhi::BlendOp::Add;
        desc.colorBlends[0].colorWriteMask = 0xFu;
        desc.debugName = "OverlayPassPSO";

        auto pso = ctx.pipelines().getOrCreateGraphicsPipeline(desc);
        if (!pso) {
            return std::unexpected(std::move(pso.error()));
        }
        candidatePipeline = *pso;
    }

    stagedSampler->commit();
    m_pipeline = candidatePipeline;
    m_preparedFormat = outputFormat;
    return {};
}

std::expected<RgTexture, core::Error> OverlayPass::addToGraph(
    RenderGraph& graph,
    const OverlayPassInputs& inputs,
    RgTexture outputTarget,
    bool clearOutput,
    bool targetIsSrgb) const {
    if (!isPrepared()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "OverlayPass requires successful prepare"});
    }
    struct PassData {
        RgVertexBuffer vertexBuf{};
        RgIndexBuffer indexBuf{};
        FrameArray<OverlayPassDrawCommand> commands{};
        bool hasGeometry = false;
        std::uint32_t textureCount = 0u;
        std::array<RgSampledTexture, kMaxOverlayPassTextures> textureTokens{};
        std::array<bool, kMaxOverlayPassTextures> decodeTexelSrgb{};
    };

    const OverlayDrawData& drawData = inputs.drawData;
    const bool hasDraws = !drawData.commands.empty() && !drawData.vertices.empty() &&
                          !drawData.indices.empty() && drawData.displayWidth > 0.0F &&
                          drawData.displayHeight > 0.0F && inputs.vertexBuffer.valid() &&
                          inputs.indexBuffer.valid();
    FrameArray<OverlayPassDrawCommand> frozenCommands{};
    if (hasDraws) {
        auto copied = graph.copyToFrame(drawData.commands, "OverlayPass");
        if (!copied) {
            return std::unexpected(std::move(copied.error()));
        }
        frozenCommands = *copied;
    }
    const float displayWidth = drawData.displayWidth;
    const float displayHeight = drawData.displayHeight;
    const std::size_t indexLimit = drawData.indices.size();
    const rhi::PipelineHandle pso = m_pipeline;
    const std::uint32_t samplerSlot = m_sampler.slot();

    RgTexture outTex{};
    const auto passResult = addCheckedRasterPass<PassData>(
        graph,
        RgName{"OverlayPass"},
        [&](RasterPassBuilder& b, PassData& d) {
            b.setDebugColor({0.30F, 0.78F, 0.72F, 1.0F});
            const rhi::LoadOp loadOp = clearOutput ? rhi::LoadOp::Clear : rhi::LoadOp::Load;
            outTex = b.writeColor(
                0u,
                outputTarget,
                loadOp,
                rhi::StoreOp::Store,
                rhi::ClearColorValue{{0.0F, 0.0F, 0.0F, 1.0F}});

            if (!hasDraws) {
                return;
            }
            d.vertexBuf = b.useVertexBuffer(inputs.vertexBuffer);
            d.indexBuf = b.useIndexBuffer(inputs.indexBuffer);
            d.commands = frozenCommands;
            d.hasGeometry = true;

            const std::uint32_t texCount = static_cast<std::uint32_t>(
                (std::min)(inputs.textures.size(), std::size_t{kMaxOverlayPassTextures}));
            d.textureCount = texCount;
            for (std::uint32_t i = 0u; i < texCount; ++i) {
                d.decodeTexelSrgb[i] = inputs.textures[i].decodeTexelSrgb;
                if (inputs.textures[i].texture.valid()) {
                    d.textureTokens[i] = b.readTexture(inputs.textures[i].texture);
                }
            }
        },
        [pso, samplerSlot, displayWidth, displayHeight, indexLimit, targetIsSrgb](
            RasterContext& ctx, const PassData& d) {
            if (!d.hasGeometry) {
                return;
            }

            const rhi::Extent2D ext = ctx.renderExtent();
            if (ext.width == 0u || ext.height == 0u) {
                return;
            }

            ctx.bindPipeline(pso);
            ctx.bindVertexBuffer(0u, d.vertexBuf, 0u);
            ctx.bindIndexBuffer(d.indexBuf, 0u, rhi::IndexType::Uint16);

            const float scaleX = 2.0F / displayWidth;
            const float scaleY = 2.0F / displayHeight;
            const std::int32_t maxW = static_cast<std::int32_t>(ext.width);
            const std::int32_t maxH = static_cast<std::int32_t>(ext.height);

            std::uint32_t boundSlot = 0xFFFFFFFFu;
            std::uint32_t boundFlags = 0xFFFFFFFFu;
            const bool traceActive = ctx.isBindingTraceActive();
            BindingTracePassSnapshot traceSnap{};
            if (traceActive) [[unlikely]] {
                traceSnap.passName = std::string(ctx.passLabel());
                traceSnap.shaderId = "render_overlay.frag";
                traceSnap.variantLabel = "OVERLAY";
                traceSnap.backend = ctx.bindingBackend();
            }
            bool traceCapturedPush = false;
            std::array<bool, kMaxOverlayPassTextures> tracedTexture{};

            for (const auto& cmd : ctx.readArray(d.commands)) {
                if (cmd.indexCount == 0u || cmd.indexOffset > indexLimit ||
                    cmd.indexCount > indexLimit - cmd.indexOffset) {
                    continue;
                }
                if (cmd.textureIndex >= d.textureCount ||
                    !d.textureTokens[cmd.textureIndex].valid()) {
                    continue;
                }

                const std::int32_t x0 = std::clamp(cmd.clipX, 0, maxW);
                const std::int32_t y0 = std::clamp(cmd.clipY, 0, maxH);
                const std::int64_t rawX1 =
                    static_cast<std::int64_t>(cmd.clipX) + static_cast<std::int64_t>(cmd.clipWidth);
                const std::int64_t rawY1 = static_cast<std::int64_t>(cmd.clipY) +
                                           static_cast<std::int64_t>(cmd.clipHeight);
                const std::int32_t x1 = static_cast<std::int32_t>(
                    std::clamp<std::int64_t>(rawX1, static_cast<std::int64_t>(x0), maxW));
                const std::int32_t y1 = static_cast<std::int32_t>(
                    std::clamp<std::int64_t>(rawY1, static_cast<std::int64_t>(y0), maxH));
                if (x1 <= x0 || y1 <= y0) {
                    continue;
                }

                const std::uint32_t texSlot = ctx.sampledSlot(d.textureTokens[cmd.textureIndex]);
                const std::uint32_t flags =
                    (targetIsSrgb ? 1u : 0u) |
                    ((targetIsSrgb && d.decodeTexelSrgb[cmd.textureIndex]) ? 2u : 0u);

                if (texSlot != boundSlot || flags != boundFlags) {
                    gpu::RenderOverlayPushParams push{};
                    push.scaleX = scaleX;
                    push.scaleY = scaleY;
                    push.translateX = -1.0F;
                    push.translateY = -1.0F;
                    push.flags = flags;
                    push.textureSlot = texSlot;
                    push.samplerSlot = samplerSlot;
                    ctx.pushConstants(push);
                    boundSlot = texSlot;
                    boundFlags = flags;
                    if (traceActive) [[unlikely]] {
                        if (!traceCapturedPush) {
                            const auto bytes = std::as_bytes(std::span{&push, 1u});
                            traceSnap.pushConstantBytes.assign(bytes.begin(), bytes.end());
                            traceSnap.pushSummary =
                                "flags=0x" + std::to_string(flags) + " display=" +
                                std::to_string(static_cast<std::uint32_t>(displayWidth)) + "x" +
                                std::to_string(static_cast<std::uint32_t>(displayHeight));
                            traceCapturedPush = true;
                        }
                        if (!tracedTexture[cmd.textureIndex]) {
                            traceSnap.bindings.push_back(ctx.inspectSampledBinding(
                                d.textureTokens[cmd.textureIndex], "textureSlot", "Color2D"));
                            tracedTexture[cmd.textureIndex] = true;
                        }
                    }
                }

                ctx.setScissor(
                    rhi::Rect2D{
                        {x0, y0},
                        {static_cast<std::uint32_t>(x1 - x0),
                         static_cast<std::uint32_t>(y1 - y0)}});
                ctx.drawIndexed(cmd.indexCount, 1u, cmd.indexOffset, cmd.vertexOffset, 0u);
            }
            if (traceActive && traceCapturedPush) [[unlikely]] {
                traceSnap.bindings.push_back(
                    ctx.inspectSamplerBinding(samplerSlot, "samplerSlot", "Sampler"));
                ctx.emitBindingTracePass(std::move(traceSnap));
            }
        });
    if (!passResult) {
        return std::unexpected(passResult.error());
    }
    return outTex;
}

void OverlayPass::release(rhi::BindingSystem& binding) noexcept {
    m_sampler.release(binding);
    m_pipeline = {};
    m_preparedFormat = rhi::Format::Undefined;
}

} // namespace ar::render
