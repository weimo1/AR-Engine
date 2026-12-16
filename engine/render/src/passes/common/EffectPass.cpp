#include "passes/common/EffectPass.h"

#include <string>
#include <utility>

#include "passes/common/FullscreenPipeline.h"
#include "rhi/Pipeline.h"

namespace ar::render {

std::expected<void, core::Error>
FullscreenEffectPass::prepare(PassPrepareContext& ctx, std::optional<rhi::Format> formatOverride) {
    const rhi::Format fmt = formatOverride.value_or(outputFormat());
    if (fmt == rhi::Format::Undefined) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                std::string(name()) + "::prepare requires a valid output color format"});
    }
    const SharedSamplerSlots candidateSamplers =
        (ctx.sharedSamplers() != nullptr && ctx.sharedSamplers()->valid()) ? *ctx.sharedSamplers()
                                                                           : SharedSamplerSlots{};
    if (m_pipeline.valid() && m_preparedFormat == fmt) {
        m_samplers = candidateSamplers;
        return {};
    }

    const std::string psoDebugName = std::string(name()) + "PSO";
    FullscreenPipelineDesc desc{};
    desc.fragmentShader = fragmentShader();
    desc.colorFormat = fmt;
    desc.blend = blendState();
    desc.debugName = psoDebugName;
    auto pso = prepareFullscreenPipeline(ctx, desc);
    if (!pso) {
        return std::unexpected(std::move(pso.error()));
    }
    m_pipeline = *pso;
    m_preparedFormat = fmt;
    m_samplers = candidateSamplers;
    return {};
}

std::expected<void, core::Error> ComputeEffectPass::prepare(PassPrepareContext& ctx) {
    const SharedSamplerSlots candidateSamplers =
        (ctx.sharedSamplers() != nullptr && ctx.sharedSamplers()->valid()) ? *ctx.sharedSamplers()
                                                                           : SharedSamplerSlots{};
    if (m_pipeline.valid()) {
        m_samplers = candidateSamplers;
        return {};
    }

    auto shader = ctx.shaders().getOrLoad(computeShader());
    if (!shader) {
        return std::unexpected(std::move(shader.error()));
    }
    const std::string psoDebugName = std::string(name()) + "PSO";
    rhi::ComputePipelineDesc desc{};
    desc.computeShader = *shader;
    desc.debugName = psoDebugName;
    auto pso = ctx.pipelines().getOrCreateComputePipeline(desc);
    if (!pso) {
        return std::unexpected(std::move(pso.error()));
    }
    m_pipeline = *pso;
    m_samplers = candidateSamplers;
    return {};
}

} // namespace ar::render
