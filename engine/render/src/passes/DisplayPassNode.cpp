#include "render/RenderPasses.h"

#include <utility>

#include "PushConstants.h"
#include "core/Uuid.h"
#include "rhi/Pipeline.h"
#include "rhi/Sampler.h"
#include "rhi/Shader.h"

namespace ar::render {

std::expected<void, core::Error> DisplayPass::prepare(
    PassPrepareContext& ctx,
    rhi::Format outputFormat,
    std::optional<std::uint32_t> sharedLinearSamplerSlot) {
    if (outputFormat == rhi::Format::Undefined) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "DisplayPass::prepare requires a valid output color format"});
    }
    if (sharedLinearSamplerSlot.has_value() && *sharedLinearSamplerSlot == 0u) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "DisplayPass shared sampler slot must be non-zero"});
    }

    if (sharedLinearSamplerSlot.has_value()) {
        if (m_linearSamplerBinding.valid()) {
            ctx.binding().unregister(m_linearSamplerBinding);
            m_linearSamplerBinding = {};
        }
        m_linearSamplerSlot = *sharedLinearSamplerSlot;
    } else if (!m_linearSamplerBinding.valid()) {
        const rhi::SamplerHandle linearSampler =
            ctx.samplers().preset(rhi::SamplerPreset::LinearClamp);
        if (!linearSampler.valid()) {
            return std::unexpected(
                core::Error{
                    core::ErrorCategory::InitializationFailed,
                    core::ErrorStage::Capability,
                    "DisplayPass::prepare failed to acquire LinearClamp sampler preset"});
        }
        auto reg = ctx.binding().registerSampler(linearSampler);
        if (!reg) {
            return std::unexpected(std::move(reg.error()));
        }
        m_linearSamplerBinding = reg->handle;
        m_linearSamplerSlot = reg->shaderIndex;
    }

    if (m_pipeline.valid() && m_preparedFormat == outputFormat) {
        return {};
    }

    auto vert = ctx.shaders().getOrLoad(core::NameId::fromLiteral("fullscreen.vert"));
    if (!vert) {
        return std::unexpected(std::move(vert.error()));
    }
    auto frag = ctx.shaders().getOrLoad(core::NameId::fromLiteral("render_display.frag"));
    if (!frag) {
        return std::unexpected(std::move(frag.error()));
    }

    rhi::GraphicsPipelineDesc desc{};
    desc.vertexShader = *vert;
    desc.fragmentShader = *frag;
    desc.colorFormats[0] = outputFormat;
    desc.colorFormatCount = 1u;
    desc.raster.cullMode = rhi::CullMode::None;
    desc.depthStencil.depthTestEnable = false;
    desc.depthStencil.depthWriteEnable = false;
    desc.debugName = "DisplayPassPSO";

    auto pso = ctx.pipelines().getOrCreateGraphicsPipeline(desc);
    if (!pso) {
        return std::unexpected(std::move(pso.error()));
    }

    m_pipeline = *pso;
    m_preparedFormat = outputFormat;
    return {};
}

RgTexture DisplayPass::addToGraph(
    RenderGraph& graph,
    const ViewDesc& view,
    const DisplayPassInputs& inputs,
    RgTexture outputTarget) const {
    struct PassData {
        RgSampledTexture source{};
        RgSampledTexture depth{};
        bool hasSource = false;
        bool hasDepth = false;
    };

    const DebugViewMode mode = view.config.debugView;
    const bool encodeSrgb = !view.output.isSrgbFormat;
    const float exposureEV = view.config.exposureEV;
    const float nearPlane = view.camera.nearPlane;
    const float farPlane = view.camera.farPlane;
    const rhi::PipelineHandle pso = m_pipeline;
    const std::uint32_t samplerSlot = m_linearSamplerSlot;

    RgTexture outTex{};
    static_cast<void>(graph.addRasterPass<PassData>(
        RgName{"DisplayPass"},
        [&](RasterPassBuilder& b, PassData& d) {
            b.setDebugColor({0.88F, 0.56F, 0.22F, 1.0F});
            outTex = b.writeColor(0u, outputTarget, rhi::LoadOp::Clear, rhi::StoreOp::Store);

            switch (mode) {
            case DebugViewMode::Final:
                if (inputs.hdr.valid()) {
                    d.source = b.readTexture(inputs.hdr);
                    d.hasSource = true;
                }
                break;
            case DebugViewMode::BaseColor:
                if (inputs.baseColor.valid()) {
                    d.source = b.readTexture(inputs.baseColor);
                    d.hasSource = true;
                }
                if (inputs.depth.valid()) {
                    d.depth = b.readTexture(inputs.depth, rhi::ImageAspect::Depth);
                    d.hasDepth = true;
                }
                break;
            case DebugViewMode::ViewNormal:
                if (inputs.normal.valid()) {
                    d.source = b.readTexture(inputs.normal);
                    d.hasSource = true;
                }
                if (inputs.depth.valid()) {
                    d.depth = b.readTexture(inputs.depth, rhi::ImageAspect::Depth);
                    d.hasDepth = true;
                }
                break;
            case DebugViewMode::MetallicRoughness:
                if (inputs.material.valid()) {
                    d.source = b.readTexture(inputs.material);
                    d.hasSource = true;
                }
                if (inputs.depth.valid()) {
                    d.depth = b.readTexture(inputs.depth, rhi::ImageAspect::Depth);
                    d.hasDepth = true;
                }
                break;
            case DebugViewMode::MainDepth:
                if (inputs.depth.valid()) {
                    d.depth = b.readTexture(inputs.depth, rhi::ImageAspect::Depth);
                    d.hasDepth = true;
                }
                break;
            case DebugViewMode::ShadowDepth:
                if (inputs.shadowDepth.valid()) {
                    d.source = b.readTexture(inputs.shadowDepth, rhi::ImageAspect::Depth);
                    d.hasSource = true;
                }
                break;
            case DebugViewMode::Emissive:
            case DebugViewMode::AmbientOcclusion:
                if (inputs.emissiveAo.valid()) {
                    d.source = b.readTexture(inputs.emissiveAo);
                    d.hasSource = true;
                }
                if (inputs.depth.valid()) {
                    d.depth = b.readTexture(inputs.depth, rhi::ImageAspect::Depth);
                    d.hasDepth = true;
                }
                break;
            default:
                break;
            }
        },
        [pso, samplerSlot, mode, encodeSrgb, exposureEV, nearPlane, farPlane](
            RasterContext& ctx, const PassData& d) {
            const rhi::Extent2D ext = ctx.renderExtent();
            gpu::RenderDisplayPushParams params{};
            params.sourceImageSlot =
                d.hasSource ? ctx.sampledSlot(d.source) : rhi::kBindlessDefaultSlot;
            params.depthImageSlot =
                d.hasDepth ? ctx.sampledSlot(d.depth) : rhi::kBindlessDefaultSlot;
            params.samplerSlot = samplerSlot;
            params.viewMode = static_cast<std::uint32_t>(mode);
            params.encodeSrgb = encodeSrgb ? 1u : 0u;
            params.exposureEV = exposureEV;
            params.cameraNear = nearPlane;
            params.cameraFar = farPlane;
            params.outputWidth = ext.width;
            params.outputHeight = ext.height;

            ctx.bindPipeline(pso);
            ctx.pushConstants(params);
            ctx.draw(3u);
        }));

    return outTex;
}

void DisplayPass::release(rhi::BindingSystem& binding) noexcept {
    if (m_linearSamplerBinding.valid()) {
        if (binding.resolve(m_linearSamplerBinding).has_value()) {
            binding.unregister(m_linearSamplerBinding);
        }
        m_linearSamplerBinding = {};
    }
    m_linearSamplerSlot = 0u;
    m_pipeline = {};
    m_preparedFormat = rhi::Format::Undefined;
}

} // namespace ar::render
