#include "passes/postprocess/SharpenPass.h"

#include <array>
#include <optional>
#include <string>
#include <utility>

namespace ar::render {

template <> struct ShaderPushContract<gpu::RenderSharpenPushParams> {
    using Push = gpu::RenderSharpenPushParams;
    static constexpr std::string_view kDefaultLabel = "Sharpen";
    static constexpr std::array<float, 4> kDefaultDebugColor{0.85F, 0.55F, 0.25F, 1.0F};
    static constexpr std::array<std::uint32_t, 3> kDefaultWorkgroupSize{8u, 8u, 1u};
    static constexpr std::array<ShaderSlotSpec<Push>, 3> kSlots = {{
        colorSlot(&Push::sourceSlot, "sourceSlot", rhi::Format::Rgba16Float),
        writeStorageTextureSlot(&Push::outHdrSlot, "outHdrSlot", rhi::Format::Rgba16Float),
        optionalWriteStorageTextureSlot(
            &Push::outDebugSlot, "outDebugSlot", rhi::Format::Rgba16Float),
    }};

    static std::string summarizePush(const Push& push) {
        return "out=" + std::to_string(push.outputWidth) + "x" + std::to_string(push.outputHeight) +
               " mode=" + std::to_string(push.modeFlags & 7u) +
               " strength=" + std::to_string(push.strength);
    }
};

SharpenSupport evaluateSharpenSupport(const rhi::DeviceCaps& caps) {
    const auto idx = static_cast<std::size_t>(rhi::Format::Rgba16Float);
    const bool hasStorage =
        idx < caps.formatFeatures.size() &&
        (caps.formatFeatures[idx] & rhi::FormatFeatures::StorageImage) != rhi::FormatFeatures::None;
    if (!hasStorage) {
        return SharpenSupport{
            false,
            "Adaptive Sharpen Compute pass requires Vulkan StorageImage support for RGBA16F"};
    }
    return SharpenSupport{true, {}};
}

std::expected<void, core::Error> SharpenPass::prepare(PassPrepareContext& ctx) {
    const SharpenSupport nextSupport = evaluateSharpenSupport(ctx.caps());
    if (!nextSupport.supported) {
        m_sharpen.reset();
        m_support = nextSupport;
        m_prepared = true;
        return {};
    }

    ComputeProgram<gpu::RenderSharpenPushParams> nextSharpen{};
    if (auto ok = prepareComputeStages(
            ctx,
            {nextSharpen.stage(
                "render_sharpen.comp",
                {
                    .label = "Sharpen",
                    .workgroupSize = std::array<std::uint32_t, 3>{8u, 8u, 1u},
                })});
        !ok) {
        m_sharpen.reset();
        m_support = SharpenSupport{
            false, "Adaptive Sharpen compute pipeline unavailable: " + ok.error().message};
        m_prepared = true;
        return {};
    }

    m_sharpen = std::move(nextSharpen);
    m_support = nextSupport;
    m_prepared = true;
    return {};
}

void SharpenPass::release() noexcept {
    m_sharpen.reset();
    m_support = {};
    m_prepared = false;
}

std::expected<SharpenOutputs, core::Error> SharpenPass::addToGraph(
    RenderGraph& graph, const SharpenInputs& inputs, const SharpenSettings& settings) const {
    if (!settings.active()) {
        return SharpenOutputs{.sharpenedHdr = inputs.sourceHdr};
    }
    if (!m_prepared) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "SharpenPass requires prepare before addToGraph"});
    }
    if (!m_support.supported || !m_sharpen.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::RequestedApiUnsupported,
                core::ErrorStage::Capability,
                m_support.reason.empty()
                    ? std::string("Adaptive Sharpen is unsupported on this device")
                    : m_support.reason});
    }
    if (!settings.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "SharpenPass received invalid SharpenSettings"});
    }
    if (!inputs.sourceHdr.valid() || inputs.extent.width == 0u || inputs.extent.height == 0u) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "SharpenPass requires a valid sourceHdr texture and non-empty extent"});
    }

    const bool hasDebug = (settings.debugView != SharpenDebugView::None);
    auto result = buildEffect<SharpenOutputs>(
        graph, "Sharpen", {}, [&](RenderContext& ctx) -> SharpenOutputs {
            Texture srcHdr = ctx.texture(inputs.sourceHdr);
            TextureTarget outHdr = ctx.createTexture({
                .name = "PostProcess.SharpenedHdr",
                .format = rhi::Format::Rgba16Float,
                .extent = inputs.extent,
            });
            std::optional<TextureTarget> outDebug;
            if (hasDebug) {
                outDebug.emplace(ctx.createTexture({
                    .name = "PostProcess.SharpenDebugVis",
                    .format = rhi::Format::Rgba16Float,
                    .extent = inputs.extent,
                }));
            }
            if (ctx.failed()) {
                return {};
            }

            using Push = gpu::RenderSharpenPushParams;
            Push params{};
            params.outputWidth = inputs.extent.width;
            params.outputHeight = inputs.extent.height;
            params.modeFlags = (static_cast<std::uint32_t>(settings.mode) & 7u) |
                               ((static_cast<std::uint32_t>(settings.debugView) & 7u) << 4u);
            params.strength = settings.strength;

            auto dispatch = ctx.compute(m_sharpen);
            dispatch.bindTexture(&Push::sourceSlot, srcHdr);
            dispatch.writeStorageTexture(&Push::outHdrSlot, outHdr.overwrite());
            if (outDebug.has_value()) {
                dispatch.writeStorageTexture(&Push::outDebugSlot, outDebug->overwrite());
            }
            dispatch.pushConstants(params);
            dispatch.dispatchGroups(
                (inputs.extent.width + 7u) / 8u, (inputs.extent.height + 7u) / 8u, 1u);

            SharpenOutputs out{};
            out.sharpenedHdr = outHdr.current().rg();
            if (outDebug.has_value()) {
                out.debugVis = outDebug->current().rg();
            }
            return out;
        });

    if (!result) {
        return std::unexpected(std::move(result.error()));
    }
    return *result;
}

} // namespace ar::render
