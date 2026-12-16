#include "passes/common/FullscreenPipeline.h"

#include <utility>

#include "core/Uuid.h"
#include "rhi/Pipeline.h"
#include "rhi/Shader.h"

namespace ar::render {

std::expected<rhi::PipelineHandle, core::Error>
prepareFullscreenPipeline(PassPrepareContext& ctx, const FullscreenPipelineDesc& desc) {
    if (desc.fragmentShader.empty() || desc.colorFormat == rhi::Format::Undefined) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "prepareFullscreenPipeline requires a fragment shader and valid color format"});
    }

    auto vert = ctx.shaders().getOrLoad(core::NameId::fromLiteral("fullscreen.vert"));
    if (!vert) {
        return std::unexpected(std::move(vert.error()));
    }
    auto frag = ctx.shaders().getOrLoad(desc.fragmentShader);
    if (!frag) {
        return std::unexpected(std::move(frag.error()));
    }

    rhi::GraphicsPipelineDesc psoDesc{};
    psoDesc.vertexShader = *vert;
    psoDesc.fragmentShader = *frag;
    psoDesc.colorFormats[0] = desc.colorFormat;
    psoDesc.colorFormatCount = 1u;
    psoDesc.colorBlends[0] = desc.blend;
    psoDesc.raster.cullMode = rhi::CullMode::None;
    psoDesc.depthStencil.depthTestEnable = false;
    psoDesc.depthStencil.depthWriteEnable = false;
    psoDesc.debugName = desc.debugName.empty() ? desc.fragmentShader : desc.debugName;
    return ctx.pipelines().getOrCreateGraphicsPipeline(psoDesc);
}

} // namespace ar::render
