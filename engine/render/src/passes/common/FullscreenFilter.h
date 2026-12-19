#pragma once

#include <algorithm>
#include <bit>
#include <utility>

#include "passes/common/CheckedGraphPass.h"
#include "passes/common/FullscreenInputs.h"
#include "passes/common/FullscreenPipeline.h"

namespace ar::render {

// Single color input and output. Multi-input effects keep their own graph declarations.
struct FilterMip {
    RgTexture texture;
    std::uint32_t level = 0;
};

enum class FilterWrite { Replace, Add };

template <FilterWrite write> struct FullscreenFilter {
    rhi::PipelineHandle pipeline{};

    [[nodiscard]] FullscreenStage stage(std::string_view shader, rhi::Format format) {
        rhi::BlendState blend{};
        if (write == FilterWrite::Add) {
            blend.enable = true;
            blend.srcColor = blend.dstColor = rhi::BlendFactor::One;
            blend.srcAlpha = blend.dstAlpha = rhi::BlendFactor::One;
        }
        return {pipeline, {shader, format, blend, shader}};
    }

    // Freeze algorithm parameters now. Resolve the source view and destination size at record time.
    template <typename Params>
    [[nodiscard]] std::expected<RgTexture, core::Error> apply(
        RenderGraph& graph, RgName name, FilterMip source, FilterMip target, Params params) const {
        struct Reads {
            RgSampledTexture source{};
        };
        RgTexture output{};
        auto pass = addCheckedRasterPass<Reads>(
            graph,
            name,
            [&](RasterPassBuilder& builder, Reads& reads) {
                reads.source = builder.readTexture(
                    source.texture, rhi::ImageAspect::Color, RgSubresourceRange::mip(source.level));
                output = builder.writeColor(
                    0,
                    target.texture,
                    write == FilterWrite::Add ? rhi::LoadOp::Load : rhi::LoadOp::DontCare,
                    rhi::StoreOp::Store,
                    {},
                    RgSubresourceRange::mip(target.level));
            },
            [pso = pipeline, params](RasterContext& ctx, const Reads& reads) {
                auto push = params;
                push.sourceSlot = ctx.sampledSlot(reads.source);
                push.dstWidth = ctx.renderArea().extent.width;
                push.dstHeight = ctx.renderArea().extent.height;
                ctx.bindPipeline(pso);
                ctx.pushConstants(push);
                ctx.draw(3u);
            });
        if (!pass) {
            return std::unexpected(pass.error());
        }
        return output;
    }
};

// A sequence owns the latest graph version, never the physical texture.
// After an error no later step touches the graph. finish() returns the original failure.
class FilterChain {
public:
    FilterChain(RenderGraph& graph, RgName name, const RgTextureDesc& desc, std::uint32_t sampler)
        : m_graph(graph), m_output(graph.createTexture(name, desc)), m_sampler(sampler) {}

    // Destination is always a mip of this chain. The filter type fixes the matching PSO.
    template <typename Params>
    void overwriteMip(
        std::uint32_t destinationMip,
        FilterMip source,
        const FullscreenFilter<FilterWrite::Replace>& filter,
        RgName label,
        Params params) {
        apply(filter, label, source, destinationMip, params);
    }

    template <typename Params>
    void addToMip(
        std::uint32_t destinationMip,
        FilterMip source,
        const FullscreenFilter<FilterWrite::Add>& filter,
        RgName label,
        Params params) {
        apply(filter, label, source, destinationMip, params);
    }

    [[nodiscard]] FilterMip readMip(std::uint32_t level) const {
        return {m_output.value_or(RgTexture{}), level};
    }
    [[nodiscard]] std::expected<RgTexture, core::Error> finish() && {
        return std::move(m_output);
    }

private:
    template <FilterWrite write, typename Params>
    void apply(
        const FullscreenFilter<write>& filter,
        RgName label,
        FilterMip source,
        std::uint32_t destinationMip,
        Params params) {
        if (m_output) {
            params.samplerSlot = m_sampler;
            m_output = filter.apply(m_graph, label, source, {*m_output, destinationMip}, params);
        }
    }

    RenderGraph& m_graph;
    std::expected<RgTexture, core::Error> m_output;
    std::uint32_t m_sampler;
};

[[nodiscard]] inline std::uint32_t
halfResolutionLevels(rhi::Extent2D size, std::uint32_t limit) noexcept {
    const auto largest = std::max(1u, std::max(size.width, size.height) / 2u);
    return std::clamp(limit, 1u, static_cast<std::uint32_t>(std::bit_width(largest)));
}

[[nodiscard]] inline std::expected<RgTextureDesc, core::Error> halfResolutionChain(
    const RenderGraph& graph,
    std::string_view effect,
    RgTexture source,
    rhi::Format format,
    std::uint32_t levels) {
    auto input = requireImage2D(graph, effect, "source", source, format);
    if (!input) {
        return std::unexpected(input.error());
    }
    RgTextureDesc desc{};
    desc.format = format;
    desc.width = std::max(1u, input->width / 2u);
    desc.height = std::max(1u, input->height / 2u);
    desc.mipLevels = halfResolutionLevels({input->width, input->height}, levels);
    return desc;
}

struct FilterChainOutput {
    RgTexture texture{};
    std::uint32_t levels{};
};

// Single-source, linear-clamp, half-resolution pyramid. No per-frame state is retained.
class LinearFilterPyramid {
public:
    template <std::size_t N>
    [[nodiscard]] std::expected<void, core::Error>
    prepare(PassPrepareContext& ctx, rhi::Format format, const FullscreenStage (&stages)[N]) {
        const auto* slots = ctx.sharedSamplers();
        if (!slots || !slots->valid() || !slots->bindingEpoch) {
            return std::unexpected(
                core::Error{
                    core::ErrorCategory::InvalidState,
                    core::ErrorStage::Validation,
                    "Linear filter requires live shared samplers"});
        }
        for (const auto& stage : stages) {
            if (stage.desc.colorFormat != format) {
                return std::unexpected(
                    core::Error{
                        core::ErrorCategory::InvalidArguments,
                        core::ErrorStage::Validation,
                        "Filter pipeline and pyramid formats differ"});
            }
        }
        if (auto ok = prepareFullscreenStages(ctx, stages); !ok) {
            return ok;
        }
        m_epoch = slots->bindingEpoch;
        m_sampler = slots->linearClamp;
        m_format = format;
        return {};
    }

    template <typename Settings, typename Build>
    [[nodiscard]] std::expected<FilterChainOutput, core::Error> buildNewChain(
        RenderGraph& graph,
        RgName name,
        RgTexture source,
        std::uint64_t epoch,
        const Settings& settings,
        std::uint32_t requestedLevels,
        Build&& buildSteps) const {
        auto status =
            checkFullscreenEffect(graph, name.label, m_epoch != 0, m_epoch, epoch, settings);
        if (!status) {
            return std::unexpected(status.error());
        }
        if (!settings.active()) {
            return FilterChainOutput{};
        }
        auto desc = halfResolutionChain(graph, name.label, source, m_format, requestedLevels);
        if (!desc) {
            return std::unexpected(desc.error());
        }
        FilterChain chain(graph, name, *desc, m_sampler);
        if (graph.hasSetupError()) {
            return std::unexpected(*graph.setupError());
        }
        buildSteps(chain, desc->mipLevels);
        auto output = std::move(chain).finish();
        if (!output) {
            return std::unexpected(output.error());
        }
        return FilterChainOutput{*output, desc->mipLevels};
    }

private:
    std::uint64_t m_epoch = 0;
    std::uint32_t m_sampler = 0;
    rhi::Format m_format = rhi::Format::Undefined;
};

} // namespace ar::render
