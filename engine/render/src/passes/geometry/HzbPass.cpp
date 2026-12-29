#include "passes/geometry/HzbPass.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <string>
#include <utility>

namespace ar::render {

std::uint32_t computeHzbMipCount(rhi::Extent2D extent) noexcept {
    return mipChainLevels(extent, 0u);
}

rhi::Extent2D computeHzbMipExtent(rhi::Extent2D baseExtent, std::uint32_t level) noexcept {
    if (baseExtent.width == 0u || baseExtent.height == 0u) {
        return {0u, 0u};
    }
    if (level >= 32u) {
        return {1u, 1u};
    }
    return {
        std::max(1u, baseExtent.width >> level),
        std::max(1u, baseExtent.height >> level),
    };
}

std::uint64_t estimateHzbPyramidBytes(rhi::Extent2D extent, bool withClosest) noexcept {
    const std::uint32_t levels = computeHzbMipCount(extent);
    std::uint64_t singleChain = 0u;
    for (std::uint32_t m = 0u; m < levels; ++m) {
        const auto ext = computeHzbMipExtent(extent, m);
        singleChain +=
            static_cast<std::uint64_t>(ext.width) * static_cast<std::uint64_t>(ext.height) * 4u;
    }
    return withClosest ? (singleChain * 2u) : singleChain;
}

// ============================================================================
// HzbPass RenderGraph implementation
// ============================================================================

std::expected<void, core::Error> HzbPass::prepare(PassPrepareContext& ctx) {
    release();

    const rhi::FormatFeatures r32Feat = ctx.formatFeatures(rhi::Format::R32Float);
    const bool hasSampled = (r32Feat & rhi::FormatFeatures::Sampled) != rhi::FormatFeatures::None;
    const bool hasStorage =
        (r32Feat & rhi::FormatFeatures::StorageImage) != rhi::FormatFeatures::None;
    if (!hasSampled || !hasStorage) {
        m_support = HzbSupport{
            false,
            "HZB depth pyramid requires Vulkan Sampled and StorageImage support for R32Float"};
        return {};
    }

    ComputeProgram<gpu::RenderHzbCopyPushParams> nextCopy{};
    ComputeProgram<gpu::RenderHzbReducePushParams> nextReduce{};
    ComputeProgram<gpu::RenderHzbQueryPushParams> nextQuery{};
    ComputeProgram<gpu::RenderHzbCullPushParams> nextCull{};
    ComputeProgram<gpu::RenderHzbTwoPassClassifyPushParams> nextClassify{};
    ComputeProgram<gpu::RenderHzbTwoPassRetestPushParams> nextRetest{};
    ComputeProgram<gpu::RenderHzbDebugVisPushParams> nextDebugVis{};

    auto ok = prepareComputeStages(
        ctx,
        {
            nextCopy.stage("render_hzb_copy.comp"),
            nextReduce.stage("render_hzb_reduce.comp"),
            nextQuery.stage("render_hzb_occlusion_query.comp"),
            nextCull.stage("render_hzb_cull.comp"),
            nextClassify.stage("render_hzb_twopass_classify.comp"),
            nextRetest.stage("render_hzb_twopass_retest.comp"),
            nextDebugVis.stage("render_hzb_debug_vis.comp"),
        });
    if (!ok) {
        m_support = HzbSupport{false, ok.error().message};
        return {};
    }

    m_copyMip0 = nextCopy;
    m_reduceMip = nextReduce;
    m_query = nextQuery;
    m_cull = nextCull;
    m_twoPassClassify = nextClassify;
    m_twoPassRetest = nextRetest;
    m_debugVis = nextDebugVis;
    m_support = HzbSupport{true, {}};
    return {};
}

void HzbPass::release() noexcept {
    m_copyMip0.reset();
    m_reduceMip.reset();
    m_query.reset();
    m_cull.reset();
    m_twoPassClassify.reset();
    m_twoPassRetest.reset();
    m_debugVis.reset();
    m_support = {};
}

void HzbPass::buildChain(RenderContext& ctx, Texture depth, MipChain& chain, bool closest) const {
    const rhi::Extent2D baseExtent = depth.extent();
    const std::uint32_t levels = chain.levels();
    const std::uint32_t modeFlags = closest ? gpu::kHzbBuildFlagClosest : 0u;
    const std::string_view prefix = closest ? "HzbClosestMip" : "HzbFurthestMip";

    {
        using CopyPush = gpu::RenderHzbCopyPushParams;
        auto step = ctx.compute(m_copyMip0);
        step.label(std::string(prefix) + "0");
        CopyPush params{};
        params.width = baseExtent.width;
        params.height = baseExtent.height;
        params.modeFlags = modeFlags;

        step.bindDepth(&CopyPush::depthSlot, depth);
        step.writeStorageTexture(&CopyPush::dstSlot, chain.overwriteMip(0u));
        step.pushConstants(params);
        step.dispatchThreads(baseExtent.width, baseExtent.height, 1u);
    }

    for (std::uint32_t mip = 1u; mip < levels; ++mip) {
        const rhi::Extent2D srcExt = computeHzbMipExtent(baseExtent, mip - 1u);
        const rhi::Extent2D dstExt = computeHzbMipExtent(baseExtent, mip);

        using ReducePush = gpu::RenderHzbReducePushParams;
        auto step = ctx.compute(m_reduceMip);
        step.label(std::string(prefix) + std::to_string(mip));
        ReducePush params{};
        params.srcWidth = srcExt.width;
        params.srcHeight = srcExt.height;
        params.dstWidth = dstExt.width;
        params.dstHeight = dstExt.height;
        params.modeFlags = modeFlags;

        step.bindTexture(&ReducePush::srcSlot, chain.readMip(mip - 1u));
        step.writeStorageTexture(&ReducePush::dstSlot, chain.overwriteMip(mip));
        step.pushConstants(params);
        step.dispatchThreads(dstExt.width, dstExt.height, 1u);
    }
}

HzbPyramidOutput
HzbPass::renderPyramid(RenderContext& ctx, Texture depth, bool buildClosest) const {
    if (!m_support.supported || !m_copyMip0.valid() || !m_reduceMip.valid()) {
        ctx.fail(
            core::Error{
                core::ErrorCategory::RequestedApiUnsupported,
                core::ErrorStage::Capability,
                m_support.reason.empty() ? std::string("HZB depth pyramid is unsupported on device")
                                         : m_support.reason});
        return {};
    }
    if (!depth.valid() || depth.extent().width == 0u || depth.extent().height == 0u) {
        ctx.fail(makeContractError("HzbPass", "depth", "valid non-empty depth texture", "invalid"));
        return {};
    }

    auto furthestChain = ctx.createMipChain({
        .name = "Hzb.Furthest",
        .format = rhi::Format::R32Float,
        .extent = depth.extent(),
        .maxLevels = 0u,
    });
    if (ctx.failed() || !furthestChain.valid()) {
        return {};
    }
    buildChain(ctx, depth, furthestChain, false);

    HzbPyramidOutput out{};
    out.furthest = furthestChain.current();
    out.mipCount = furthestChain.levels();

    if (buildClosest && !ctx.failed()) {
        auto closestChain = ctx.createMipChain({
            .name = "Hzb.Closest",
            .format = rhi::Format::R32Float,
            .extent = depth.extent(),
            .maxLevels = 0u,
        });
        if (!ctx.failed() && closestChain.valid()) {
            buildChain(ctx, depth, closestChain, true);
            out.closest = closestChain.current();
        }
    }
    return out;
}

HzbQueryOutput
HzbPass::renderDiagnosticQuery(RenderContext& ctx, const HzbQueryInput& input) const {
    if (!m_support.supported || !m_query.valid()) {
        ctx.fail(
            core::Error{
                core::ErrorCategory::RequestedApiUnsupported,
                core::ErrorStage::Capability,
                m_support.reason.empty() ? std::string("HZB occlusion query is unsupported")
                                         : m_support.reason});
        return {};
    }
    if (input.instanceCount == 0u) {
        return {};
    }
    if (!input.furthestHzb.valid() || input.furthestHzb.extent().width == 0u ||
        input.furthestHzb.extent().height == 0u ||
        input.furthestHzb.mipLevels() != computeHzbMipCount(input.furthestHzb.extent())) {
        ctx.fail(makeContractError(
            "HzbPass", "furthestHzb", "valid full-chain R32Float HZB texture", "invalid"));
        return {};
    }

    auto results =
        ctx.createBuffer<gpu::HzbOcclusionResultGpu>("Hzb.OcclusionDiag", input.instanceCount);
    auto summary = ctx.createBuffer<gpu::HzbOcclusionSummaryGpu>("Hzb.OcclusionSummary", 1u);
    ctx.clear(summary, 0u, "HzbSummaryClear");

    using QueryPush = gpu::RenderHzbQueryPushParams;
    auto step = ctx.compute(m_query);
    QueryPush params{};
    params.instanceCount = input.instanceCount;
    params.fullWidth = input.furthestHzb.extent().width;
    params.fullHeight = input.furthestHzb.extent().height;
    params.mipCount = input.furthestHzb.mipLevels();
    params.rectGuardPixels = input.rectGuardPixels;
    params.depthBias = input.depthBias;
    params.flags = input.flippedYViewport ? gpu::kHzbQueryFlagFlippedYViewport : 0u;

    step.bindBuffer(&QueryPush::instancesSlot, input.instances, input.instanceCount);
    step.bindBuffer(&QueryPush::frameSlot, input.frame, 1u);
    step.bindTexture(&QueryPush::hzbSlot, TextureMip{input.furthestHzb, 0u, false});
    step.writeBuffer(&QueryPush::resultsSlot, results.overwrite(), input.instanceCount);
    step.readWriteBuffer(&QueryPush::summarySlot, summary.readWrite(), 1u);
    step.pushConstants(params);
    step.dispatchThreads(input.instanceCount, 1u, 1u);

    return HzbQueryOutput{.results = results.current(), .summary = summary.current()};
}

std::expected<HzbPyramidGraphOutput, core::Error>
HzbPass::addPyramidToGraph(RenderGraph& graph, RgTexture depth, bool buildClosest) const {
    auto res = buildEffect<HzbPyramidOutput>(graph, "HzbPass", {}, [&](RenderContext& ctx) {
        return renderPyramid(ctx, ctx.texture(depth), buildClosest);
    });
    if (!res) {
        return std::unexpected(std::move(res.error()));
    }
    return HzbPyramidGraphOutput{
        .furthest = res->furthest.rg(),
        .closest = res->closest.rg(),
        .mipCount = res->mipCount,
    };
}

std::expected<HzbQueryGraphOutput, core::Error>
HzbPass::addQueryToGraph(RenderGraph& graph, const HzbQueryGraphInput& inputs) const {
    auto res = buildEffect<HzbQueryOutput>(graph, "HzbPass", {}, [&](RenderContext& ctx) {
        return renderDiagnosticQuery(
            ctx,
            HzbQueryInput{
                .instances = ctx.buffer(inputs.instances),
                .frame = ctx.buffer(inputs.frame),
                .furthestHzb = ctx.texture(inputs.furthestHzb),
                .instanceCount = inputs.instanceCount,
                .rectGuardPixels = inputs.rectGuardPixels,
                .depthBias = inputs.depthBias,
                .flippedYViewport = inputs.flippedYViewport,
            });
    });
    if (!res) {
        return std::unexpected(std::move(res.error()));
    }
    return HzbQueryGraphOutput{.results = res->results.rg(), .summary = res->summary.rg()};
}

std::expected<HzbCullGraphOutput, core::Error>
HzbPass::addCullToGraph(RenderGraph& graph, const HzbCullGraphInput& inputs) const {
    if (!m_support.supported || !m_cull.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::RequestedApiUnsupported,
                core::ErrorStage::Capability,
                m_support.reason.empty() ? std::string("HZB occlusion cull is unsupported")
                                         : m_support.reason});
    }
    return buildEffect<HzbCullGraphOutput>(graph, "HzbCullPass", {}, [&](RenderContext& ctx) {
        const Texture hzbTex = ctx.texture(inputs.furthestHzb);
        if (!hzbTex.valid() || hzbTex.extent().width == 0u || hzbTex.extent().height == 0u ||
            hzbTex.mipLevels() != computeHzbMipCount(hzbTex.extent())) {
            ctx.fail(makeContractError(
                "HzbCullPass", "furthestHzb", "valid full-chain R32Float HZB texture", "invalid"));
            return HzbCullGraphOutput{};
        }
        const std::uint32_t safeCap = (std::max)(1u, inputs.capacity);
        auto commands = ctx.createBuffer<SceneDrawCommand>("HzbCullCommands", safeCap);
        auto counts = ctx.createBuffer<CullCounts>("HzbCullCounts", 1u);
        auto stats = ctx.createBuffer<gpu::HzbCullStatsGpu>("HzbCullStats", 1u);
        ctx.clear(counts, 0u, "HzbCullCountsClear");
        ctx.clear(stats, 0u, "HzbCullStatsClear");
        if (inputs.instanceCount == 0u) {
            ctx.clear(commands, 0u, "HzbCullCommandsClear");
        }

        std::optional<BufferTarget> diagTarget;
        if (inputs.emitDiagnostics && inputs.instanceCount > 0u) {
            diagTarget.emplace(
                ctx.createBuffer<gpu::HzbOcclusionResultGpu>("Hzb.CullDiag", inputs.instanceCount));
        }

        if (inputs.instanceCount > 0u) {
            using CullPush = gpu::RenderHzbCullPushParams;
            auto step = ctx.compute(m_cull);
            step.label("HzbOcclusionCull");
            CullPush params{};
            params.instanceCount = inputs.instanceCount;
            params.capacity = inputs.capacity;
            params.fullWidth = hzbTex.extent().width;
            params.fullHeight = hzbTex.extent().height;
            params.mipCount = hzbTex.mipLevels();
            params.rectGuardPixels = inputs.rectGuardPixels;
            params.depthBias = inputs.depthBias;
            params.flags = (inputs.flippedYViewport ? gpu::kHzbQueryFlagFlippedYViewport : 0u) |
                           (diagTarget.has_value() ? gpu::kHzbQueryFlagWriteDiag : 0u);

            step.bindBuffer(
                &CullPush::instancesSlot, ctx.buffer(inputs.instances), inputs.instanceCount);
            step.bindBuffer(&CullPush::cullFrameSlot, ctx.buffer(inputs.cullFrame), 1u);
            step.bindBuffer(&CullPush::rasterFrameSlot, ctx.buffer(inputs.rasterFrame), 1u);
            step.bindTexture(&CullPush::hzbSlot, TextureMip{hzbTex, 0u, false});
            step.writeBuffer(&CullPush::commandsSlot, commands.overwrite(), safeCap);
            step.readWriteBuffer(&CullPush::countsSlot, counts.readWrite(), 1u);
            step.readWriteBuffer(&CullPush::statsSlot, stats.readWrite(), 1u);
            if (diagTarget.has_value()) {
                step.writeBuffer(
                    &CullPush::diagResultsSlot, diagTarget->overwrite(), inputs.instanceCount);
            }
            step.pushConstants(params);
            step.dispatchThreads(inputs.instanceCount, 1u, 1u);
        }

        return HzbCullGraphOutput{
            .drawList = GpuCullOutputs{commands.current().rg(), counts.current().rg()},
            .stats = stats.current().rg(),
            .diagResults = diagTarget ? diagTarget->current().rg() : RgBuffer{},
        };
    });
}

std::expected<HzbTwoPassClassifyGraphOutput, core::Error> HzbPass::addTwoPassClassifyToGraph(
    RenderGraph& graph, const HzbTwoPassClassifyGraphInput& inputs) const {
    if (!m_support.supported || !m_twoPassClassify.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::RequestedApiUnsupported,
                core::ErrorStage::Capability,
                m_support.reason.empty() ? std::string("HZB two-pass classify is unsupported")
                                         : m_support.reason});
    }
    return buildEffect<HzbTwoPassClassifyGraphOutput>(
        graph, "TwoPassClassifyPass", {}, [&](RenderContext& ctx) {
            const std::uint32_t safeCap = (std::max)(1u, inputs.capacity);
            const std::uint32_t safeInst = (std::max)(1u, inputs.instanceCount);
            auto commands = ctx.createBuffer<SceneDrawCommand>("TwoPassCommands", safeCap);
            auto counts = ctx.createBuffer<CullCounts>("TwoPassCounts", 1u);
            auto stats = ctx.createBuffer<gpu::HzbCullStatsGpu>("TwoPassStats", 1u);
            auto curVis = inputs.curVisibility.valid()
                              ? ctx.borrowBufferTarget(inputs.curVisibility)
                              : ctx.createBuffer<std::uint32_t>("TwoPassCurVis", safeInst);
            ctx.clear(counts, 0u, "TwoPassCountsClear");
            ctx.clear(stats, 0u, "TwoPassStatsClear");
            if (inputs.instanceCount == 0u) {
                ctx.clear(commands, 0u, "TwoPassCommandsClear");
                ctx.clear(curVis, 0u, "TwoPassCurVisClear");
            }

            std::optional<BufferTarget> diagTarget;
            if (inputs.emitDiagnostics && inputs.instanceCount > 0u) {
                diagTarget.emplace(ctx.createBuffer<gpu::HzbOcclusionResultGpu>(
                    "Hzb.TwoPassDiag", inputs.instanceCount));
            }

            if (inputs.instanceCount > 0u) {
                const bool useHistory = inputs.hasValidHistory && inputs.prevSlotMap.valid() &&
                                        inputs.prevVisibility.valid() &&
                                        inputs.prevVisibilityCount > 0u;
                using ClassifyPush = gpu::RenderHzbTwoPassClassifyPushParams;
                auto step = ctx.compute(m_twoPassClassify);
                step.label("TwoPassClassify");
                ClassifyPush params{};
                params.instanceCount = inputs.instanceCount;
                params.capacity = inputs.capacity;
                params.prevVisibilityCount = useHistory ? inputs.prevVisibilityCount : 0u;
                params.flags = (useHistory ? gpu::kHzbTwoPassFlagHasValidHistory : 0u) |
                               (diagTarget.has_value() ? gpu::kHzbQueryFlagWriteDiag : 0u);

                step.bindBuffer(
                    &ClassifyPush::instancesSlot,
                    ctx.buffer(inputs.instances),
                    inputs.instanceCount);
                step.bindBuffer(&ClassifyPush::cullFrameSlot, ctx.buffer(inputs.cullFrame), 1u);
                if (useHistory) {
                    step.bindBuffer(
                        &ClassifyPush::prevSlotMapSlot,
                        ctx.buffer(inputs.prevSlotMap),
                        inputs.instanceCount);
                    step.bindBuffer(
                        &ClassifyPush::prevVisibilitySlot,
                        ctx.buffer(inputs.prevVisibility),
                        inputs.prevVisibilityCount);
                }
                step.writeBuffer(&ClassifyPush::mainCommandsSlot, commands.overwrite(), safeCap);
                step.readWriteBuffer(&ClassifyPush::mainCountsSlot, counts.readWrite(), 1u);
                step.writeBuffer(
                    &ClassifyPush::curVisibilitySlot, curVis.overwrite(), inputs.instanceCount);
                step.readWriteBuffer(&ClassifyPush::statsSlot, stats.readWrite(), 1u);
                if (diagTarget.has_value()) {
                    step.writeBuffer(
                        &ClassifyPush::diagResultsSlot,
                        diagTarget->overwrite(),
                        inputs.instanceCount);
                }
                step.pushConstants(params);
                step.dispatchThreads(inputs.instanceCount, 1u, 1u);
            }

            return HzbTwoPassClassifyGraphOutput{
                .mainList = GpuCullOutputs{commands.current().rg(), counts.current().rg()},
                .curVisibility = curVis.current().rg(),
                .stats = stats.current().rg(),
                .diagResults = diagTarget ? diagTarget->current().rg() : RgBuffer{},
            };
        });
}

std::expected<HzbTwoPassRetestGraphOutput, core::Error> HzbPass::addTwoPassRetestToGraph(
    RenderGraph& graph, const HzbTwoPassRetestGraphInput& inputs) const {
    if (!m_support.supported || !m_twoPassRetest.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::RequestedApiUnsupported,
                core::ErrorStage::Capability,
                m_support.reason.empty() ? std::string("HZB two-pass retest is unsupported")
                                         : m_support.reason});
    }
    return buildEffect<HzbTwoPassRetestGraphOutput>(
        graph, "TwoPassRetestPass", {}, [&](RenderContext& ctx) {
            const Texture hzbTex = ctx.texture(inputs.furthestHzb);
            if (!hzbTex.valid() || hzbTex.extent().width == 0u || hzbTex.extent().height == 0u ||
                hzbTex.mipLevels() != computeHzbMipCount(hzbTex.extent())) {
                ctx.fail(makeContractError(
                    "TwoPassRetestPass",
                    "furthestHzb",
                    "valid full-chain R32Float HZB texture",
                    "invalid"));
                return HzbTwoPassRetestGraphOutput{};
            }

            if (inputs.instanceCount == 0u) {
                return HzbTwoPassRetestGraphOutput{
                    .finalList = inputs.mainList,
                    .curVisibility = inputs.curVisibility,
                    .stats = inputs.stats,
                    .diagResults = inputs.diagResults,
                };
            }

            auto commands = ctx.borrowBufferTarget(inputs.mainList.commands);
            auto counts = ctx.borrowBufferTarget(inputs.mainList.counts);
            auto curVis = ctx.borrowBufferTarget(inputs.curVisibility);
            auto stats = ctx.borrowBufferTarget(inputs.stats);
            std::optional<BufferTarget> diagTarget;
            if (inputs.diagResults.valid()) {
                diagTarget.emplace(ctx.borrowBufferTarget(inputs.diagResults));
            }

            const std::uint32_t safeCap = (std::max)(1u, inputs.capacity);
            using RetestPush = gpu::RenderHzbTwoPassRetestPushParams;
            auto step = ctx.compute(m_twoPassRetest);
            step.label("TwoPassRetest");
            RetestPush params{};
            params.instanceCount = inputs.instanceCount;
            params.capacity = inputs.capacity;
            params.fullWidth = hzbTex.extent().width;
            params.fullHeight = hzbTex.extent().height;
            params.mipCount = hzbTex.mipLevels();
            params.rectGuardPixels = inputs.rectGuardPixels;
            params.depthBias = inputs.depthBias;
            params.flags = (inputs.flippedYViewport ? gpu::kHzbQueryFlagFlippedYViewport : 0u) |
                           (diagTarget.has_value() ? gpu::kHzbQueryFlagWriteDiag : 0u);

            step.bindBuffer(
                &RetestPush::instancesSlot, ctx.buffer(inputs.instances), inputs.instanceCount);
            step.bindBuffer(&RetestPush::rasterFrameSlot, ctx.buffer(inputs.rasterFrame), 1u);
            step.bindTexture(&RetestPush::hzbSlot, TextureMip{hzbTex, 0u, false});
            step.readWriteBuffer(&RetestPush::finalCommandsSlot, commands.readWrite(), safeCap);
            step.readWriteBuffer(&RetestPush::finalCountsSlot, counts.readWrite(), 1u);
            step.readWriteBuffer(
                &RetestPush::curVisibilitySlot, curVis.readWrite(), inputs.instanceCount);
            step.readWriteBuffer(&RetestPush::statsSlot, stats.readWrite(), 1u);
            if (diagTarget.has_value()) {
                step.readWriteBuffer(
                    &RetestPush::diagResultsSlot, diagTarget->readWrite(), inputs.instanceCount);
            }
            step.pushConstants(params);
            step.dispatchThreads(inputs.instanceCount, 1u, 1u);

            return HzbTwoPassRetestGraphOutput{
                .finalList = GpuCullOutputs{commands.current().rg(), counts.current().rg()},
                .curVisibility = curVis.current().rg(),
                .stats = stats.current().rg(),
                .diagResults = diagTarget ? diagTarget->current().rg() : RgBuffer{},
            };
        });
}

std::expected<RgTexture, core::Error>
HzbPass::addDebugVisToGraph(RenderGraph& graph, const HzbDebugVisGraphInput& inputs) const {
    if (!m_support.supported || !m_debugVis.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::RequestedApiUnsupported,
                core::ErrorStage::Capability,
                m_support.reason.empty() ? std::string("HZB debug visualization is unsupported")
                                         : m_support.reason});
    }
    return buildEffect<RgTexture>(graph, "HzbDebugVisPass", {}, [&](RenderContext& ctx) {
        const Texture hzbTex = ctx.texture(inputs.hzbSource);
        if (!hzbTex.valid() || inputs.outputExtent.width == 0u ||
            inputs.outputExtent.height == 0u) {
            ctx.fail(makeContractError(
                "HzbDebugVisPass", "hzbSource", "valid HZB texture and output extent", "invalid"));
            return RgTexture{};
        }
        auto outTex =
            ctx.createTexture({"Hzb.DebugVis", rhi::Format::Rgba16Float, inputs.outputExtent});
        if (ctx.failed()) {
            return RgTexture{};
        }

        using VisPush = gpu::RenderHzbDebugVisPushParams;
        auto step = ctx.compute(m_debugVis);
        step.label("HzbDebugVis");
        VisPush params{};
        params.outputWidth = inputs.outputExtent.width;
        params.outputHeight = inputs.outputExtent.height;
        params.mipLevel = inputs.mipLevel;
        params.mipCount = hzbTex.mipLevels();
        params.debugMode = static_cast<std::uint32_t>(inputs.debugView);
        params.instanceCount = inputs.instanceCount;
        params.inspectedInstance = inputs.inspectedInstanceIndex.value_or(0xFFFFFFFFu);

        step.bindTexture(&VisPush::hzbSlot, TextureMip{hzbTex, 0u, false});
        if (inputs.diagResults.valid() && inputs.instanceCount > 0u) {
            step.bindBuffer(
                &VisPush::diagResultsSlot, ctx.buffer(inputs.diagResults), inputs.instanceCount);
        }
        step.writeStorageTexture(&VisPush::outDebugSlot, outTex.overwrite());
        step.pushConstants(params);
        step.dispatchThreads(inputs.outputExtent.width, inputs.outputExtent.height, 1u);
        return outTex.current().rg();
    });
}

} // namespace ar::render
