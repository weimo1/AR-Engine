#include "passes/lighting/GtaoDepthPass.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>

#include "FrameGpu.h"

namespace ar::render {

rhi::Extent2D
computeGtaoDepthDispatchGroups(rhi::Extent2D fullExtent, std::uint32_t levelCount) noexcept {
    if (fullExtent.width == 0u || fullExtent.height == 0u || levelCount == 0u) {
        return rhi::Extent2D{0u, 0u};
    }
    const std::uint32_t clampedLevels = std::clamp(levelCount, 1u, 5u);
    const std::uint32_t lastLevel = clampedLevels - 1u;
    return rhi::Extent2D{
        std::max(1u, fullExtent.width >> lastLevel),
        std::max(1u, fullExtent.height >> lastLevel),
    };
}

GtaoDepthWorkgroupPartition computeGtaoDepthWorkgroupPartition(
    rhi::Extent2D fullExtent,
    std::uint32_t levelCount,
    std::uint32_t groupX,
    std::uint32_t groupY) noexcept {
    GtaoDepthWorkgroupPartition out{};
    if (fullExtent.width == 0u || fullExtent.height == 0u || levelCount == 0u) {
        return out;
    }
    const std::uint32_t clampedLevels = std::clamp(levelCount, 1u, 5u);
    const std::uint32_t lastLevel = clampedLevels - 1u;
    out.levelCount = clampedLevels;
    for (std::uint32_t k = 0u; k < clampedLevels; ++k) {
        out.extents[k] = rhi::Extent2D{
            std::max(1u, fullExtent.width >> k),
            std::max(1u, fullExtent.height >> k),
        };
    }
    out.slices[lastLevel] = GtaoDepthLevelSlice{
        .beginX = groupX,
        .beginY = groupY,
        .endX = groupX + 1u,
        .endY = groupY + 1u,
    };
    for (std::uint32_t k = lastLevel; k > 0u; --k) {
        const auto& child = out.slices[k];
        const auto dstExt = out.extents[k];
        const auto srcExt = out.extents[k - 1u];
        out.slices[k - 1u] = GtaoDepthLevelSlice{
            .beginX = static_cast<std::uint32_t>(
                (static_cast<std::uint64_t>(child.beginX) * srcExt.width) / dstExt.width),
            .beginY = static_cast<std::uint32_t>(
                (static_cast<std::uint64_t>(child.beginY) * srcExt.height) / dstExt.height),
            .endX = static_cast<std::uint32_t>(
                (static_cast<std::uint64_t>(child.endX) * srcExt.width) / dstExt.width),
            .endY = static_cast<std::uint32_t>(
                (static_cast<std::uint64_t>(child.endY) * srcExt.height) / dstExt.height),
        };
    }
    return out;
}

GtaoDepthChain GtaoDepthPass::render(
    RenderContext& ctx,
    Texture depth,
    Buffer camera,
    float radiusMeters,
    float falloff,
    GtaoDepthBackend backend) const {
    if (backend == GtaoDepthBackend::Compute) {
        if (!m_computeSupport.supported || !m_computeDepth.valid()) {
            ctx.fail(
                core::Error{
                    core::ErrorCategory::RequestedApiUnsupported,
                    core::ErrorStage::Capability,
                    m_computeSupport.reason.empty()
                        ? std::string("GTAO Compute depth prefilter is unsupported on this device")
                        : m_computeSupport.reason});
            return {};
        }

        auto chain = ctx.createMipChain({
            .name = "Gtao.ViewDepth",
            .format = rhi::Format::R32Float,
            .extent = depth.extent(),
            .maxLevels = 5u,
        });
        if (ctx.failed() || !chain.valid()) {
            return {};
        }

        using ComputePush = gpu::RenderGtaoDepthComputePushParams;
        auto dispatch = ctx.compute(m_computeDepth);
        ComputePush params{};
        params.levelCount = chain.levels();
        params.fullWidth = depth.extent().width;
        params.fullHeight = depth.extent().height;
        params.radiusMeters = radiusMeters;
        params.falloff = falloff;

        dispatch.bindDepth(&ComputePush::depthSlot, depth);
        dispatch.bindBuffer(&ComputePush::frameSlot, camera);

        constexpr std::array<std::uint32_t ComputePush::*, 5> kOutputSlots{
            &ComputePush::outMip0Slot,
            &ComputePush::outMip1Slot,
            &ComputePush::outMip2Slot,
            &ComputePush::outMip3Slot,
            &ComputePush::outMip4Slot,
        };
        for (std::uint32_t mip = 0u; mip < chain.levels(); ++mip) {
            dispatch.writeStorageTexture(kOutputSlots[mip], chain.overwriteMip(mip));
        }
        dispatch.pushConstants(params);
        const rhi::Extent2D groups = computeGtaoDepthDispatchGroups(depth.extent(), chain.levels());
        dispatch.dispatchGroups(groups.width, groups.height, 1u);
        return GtaoDepthChain{.viewDepth = chain.current(), .levels = chain.levels()};
    }

    auto chain = ctx.createMipChain({
        .name = "Gtao.ViewDepth",
        .format = rhi::Format::R32Float,
        .extent = depth.extent(),
        .maxLevels = 5u,
    });

    using DepthPush = gpu::RenderGtaoDepthPushParams;
    for (std::uint32_t mip = 0u; mip < chain.levels(); ++mip) {
        auto step = ctx.fullscreen(m_depth);
        DepthPush params{};
        params.radiusMeters = radiusMeters;
        params.falloff = falloff;
        params.level = mip;

        if (mip == 0u) {
            step.bindDepth(&DepthPush::sourceSlot, depth);
            step.bindBuffer(&DepthPush::frameSlot, camera);
        } else {
            step.bindTexture(&DepthPush::sourceSlot, chain.readMip(mip - 1u));
        }
        step.pushConstants(params);
        step.drawTo(chain.overwriteMip(mip));
    }

    return GtaoDepthChain{.viewDepth = chain.current(), .levels = chain.levels()};
}

std::expected<void, core::Error> GtaoDepthPass::prepare(PassPrepareContext& ctx) {
    FullscreenProgram<gpu::RenderGtaoDepthPushParams> next{};
    auto ok =
        prepareFullscreenStages(ctx, {next.stage("render_gtao_depth.frag", rhi::Format::R32Float)});
    if (!ok) {
        return ok;
    }

    ComputeProgram<gpu::RenderGtaoDepthComputePushParams> nextCompute{};
    GtaoDepthComputeSupport nextSupport{};
    const rhi::FormatFeatures r32Features = ctx.formatFeatures(rhi::Format::R32Float);
    if ((r32Features & rhi::FormatFeatures::StorageImage) == rhi::FormatFeatures::None) {
        nextSupport = GtaoDepthComputeSupport{
            false,
            "GTAO Compute depth prefilter requires Vulkan StorageImage support for R32Float"};
    } else {
        auto computeOk = prepareComputeStages(ctx, {nextCompute.stage("render_gtao_depth.comp")});
        if (!computeOk) {
            nextCompute.reset();
            nextSupport = GtaoDepthComputeSupport{
                false, "GTAO Compute depth pipeline unavailable: " + computeOk.error().message};
        } else {
            nextSupport = GtaoDepthComputeSupport{true, {}};
        }
    }

    m_depth = std::move(next);
    m_computeDepth = std::move(nextCompute);
    m_computeSupport = std::move(nextSupport);
    return {};
}

std::expected<GtaoDepthChain, core::Error> GtaoDepthPass::addToGraph(
    RenderGraph& graph,
    RgTexture depth,
    RgBuffer camera,
    float radius,
    float falloff,
    GtaoDepthBackend backend) const {
    if (!m_depth.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "GtaoDepth not prepared"});
    }
    if (backend > GtaoDepthBackend::Compute) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "GtaoDepth invalid depth backend"});
    }
    if (backend == GtaoDepthBackend::Compute &&
        (!m_computeSupport.supported || !m_computeDepth.valid())) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::RequestedApiUnsupported,
                core::ErrorStage::Capability,
                m_computeSupport.reason.empty()
                    ? std::string("GTAO Compute depth prefilter is unsupported on this device")
                    : m_computeSupport.reason});
    }
    if (!std::isfinite(radius) || radius <= 0.0F || !(falloff >= 0.0F && falloff <= 1.0F)) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "GtaoDepth invalid radius or falloff"});
    }
    auto desc = requireImage2D(graph, "GtaoDepth", "depth", depth, rhi::Format::D32Sfloat);
    if (!desc) {
        return std::unexpected(desc.error());
    }
    if (auto ok = requireBufferElements<gpu::FrameGpu>(graph, "GtaoDepth", "camera", camera); !ok) {
        return std::unexpected(ok.error());
    }
    return buildEffect<GtaoDepthChain>(graph, "GtaoDepth", {}, [&](RenderContext& ctx) {
        return render(ctx, Texture{depth, *desc}, ctx.buffer(camera), radius, falloff, backend);
    });
}

} // namespace ar::render
