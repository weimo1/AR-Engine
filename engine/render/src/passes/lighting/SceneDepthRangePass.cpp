#include "passes/lighting/SceneDepthRangePass.h"

#include "render/graph/RenderGraph.h"

namespace ar::render {

std::expected<void, core::Error> SceneDepthRangePass::prepare(PassPrepareContext& ctx) {
    auto nextInit = ComputeProgram<SceneDepthRangeInitPushParams>{};
    auto nextReduce = ComputeProgram<gpu::RenderSceneDepthRangePushParams>{};

    if (auto ok = prepareComputeStages(
            ctx,
            {
                nextInit.stage(
                    "render_scene_depth_range_init.comp",
                    ComputeStageOptions<SceneDepthRangeInitPushParams>{
                        .label = "SceneDepthRangeInit",
                        .variantLabel = "SDSM_DEPTH_RANGE_INIT",
                        .workgroupSize = std::array<std::uint32_t, 3>{1u, 1u, 1u},
                    }),
                nextReduce.stage(
                    "render_scene_depth_range_reduce.comp",
                    ComputeStageOptions<gpu::RenderSceneDepthRangePushParams>{
                        .label = "SceneDepthRangeReduce",
                        .variantLabel = "SDSM_DEPTH_RANGE_REDUCE",
                        .workgroupSize = std::array<std::uint32_t, 3>{16u, 16u, 1u},
                    }),
            });
        !ok) {
        return std::unexpected(std::move(ok.error()));
    }

    m_initProgram = std::move(nextInit);
    m_reduceProgram = std::move(nextReduce);
    return {};
}

void SceneDepthRangePass::release(rhi::BindingSystem&) noexcept {
    m_initProgram.reset();
    m_reduceProgram.reset();
}

Buffer SceneDepthRangePass::render(RenderContext& ctx, Texture finalDepth) const {
    if (ctx.failed()) {
        return {};
    }
    if (!valid()) {
        ctx.fail(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "SceneDepthRangePass requires successful prepare"});
        return {};
    }
    if (!finalDepth.valid()) {
        ctx.fail(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "SceneDepthRangePass requires a valid final main-view depth texture"});
        return {};
    }
    const auto depthDesc = ctx.graph().textureDesc(finalDepth.rg());
    if (!depthDesc.has_value() || depthDesc->format != rhi::Format::D32Sfloat ||
        depthDesc->width == 0u || depthDesc->height == 0u) {
        ctx.fail(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "SceneDepthRangePass requires a non-empty D32Sfloat depth texture"});
        return {};
    }

    auto rangeBuf = ctx.createBuffer<gpu::SceneDepthRangeGpu>("SdsmSceneDepthRange", 1u);
    if (ctx.failed()) {
        return {};
    }

    SceneDepthRangeInitPushParams initPush{};
    initPush.width = depthDesc->width;
    initPush.height = depthDesc->height;
    ctx.compute(m_initProgram)
        .label("SceneDepthRangeInit")
        .writeBuffer(&SceneDepthRangeInitPushParams::rangeBufferSlot, rangeBuf.overwrite())
        .pushConstants(initPush)
        .dispatchGroups(1u, 1u, 1u);

    gpu::RenderSceneDepthRangePushParams reducePush{};
    reducePush.width = depthDesc->width;
    reducePush.height = depthDesc->height;
    // Each 16x16 workgroup covers a 32x32 tile (2x2 pixels per invocation).
    const std::uint32_t tileCols = (depthDesc->width + 1u) / 2u;
    const std::uint32_t tileRows = (depthDesc->height + 1u) / 2u;
    ctx.compute(m_reduceProgram)
        .label("SceneDepthRangeReduce")
        .bindDepth(&gpu::RenderSceneDepthRangePushParams::depthSlot, finalDepth)
        .readWriteBuffer(
            &gpu::RenderSceneDepthRangePushParams::rangeBufferSlot, rangeBuf.readWrite())
        .pushConstants(reducePush)
        .dispatchThreads(tileCols, tileRows, 1u);

    return rangeBuf.current();
}

std::expected<RgBuffer, core::Error>
SceneDepthRangePass::addToGraph(RenderGraph& graph, RgTexture finalDepth) const {
    if (!valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "SceneDepthRangePass requires successful prepare"});
    }
    auto out = buildEffect<Buffer>(graph, "SceneDepthRangePass", {}, [&](RenderContext& ctx) {
        return render(ctx, ctx.texture(finalDepth));
    });
    if (!out) {
        return std::unexpected(std::move(out.error()));
    }
    return out->rg();
}

} // namespace ar::render
