#include "passes/postprocess/BloomPass.h"

#include <array>

#include "params/PostProcessParams.h"

namespace ar::render {
namespace {
constexpr auto kHdr = rhi::Format::Rgba16Float;

// BloomSettings accepts up to eight levels. Keep labels stable in GPU captures.
constexpr std::array kDownNames{
    "BloomDown.0",
    "BloomDown.1",
    "BloomDown.2",
    "BloomDown.3",
    "BloomDown.4",
    "BloomDown.5",
    "BloomDown.6",
    "BloomDown.7"};
constexpr std::array kUpNames{
    "BloomUp.0", "BloomUp.1", "BloomUp.2", "BloomUp.3", "BloomUp.4", "BloomUp.5", "BloomUp.6"};

} // namespace

std::expected<BloomPassOutputs, core::Error>
BloomPass::addToGraph(RenderGraph& graph, BloomInputs inputs, const BloomSettings& settings) const {
    return m_pyramid
        .buildNewChain(
            graph,
            "PostProcess.BloomChain",
            inputs.hdr,
            inputs.bindingEpoch,
            settings,
            settings.mipCount,
            [&](FilterChain& bloom, std::uint32_t levels) {
                // Extract highlights once, into half-resolution mip 0.
                gpu::RenderBloomPushParams params{};
                params.threshold = settings.threshold;
                params.knee = settings.knee;
                bloom.overwriteMip(0, {inputs.hdr}, m_prefilter, kDownNames[0], params);

                for (std::uint32_t mip = 1; mip < levels; ++mip) {
                    bloom.overwriteMip(
                        mip, bloom.readMip(mip - 1), m_downsample, kDownNames[mip], params);
                }

                // Add coarse light back into finer levels. Display applies intensity to mip 0.
                params.filterRadius = 1.0F;
                for (std::uint32_t mip = levels - 1; mip > 0; --mip) {
                    bloom.addToMip(
                        mip - 1, bloom.readMip(mip), m_upsample, kUpNames[mip - 1], params);
                }
            })
        .transform([](FilterChainOutput result) {
            return BloomPassOutputs{result.texture, result.levels};
        });
}

std::expected<void, core::Error> BloomPass::prepare(PassPrepareContext& ctx) {
    return m_pyramid.prepare(
        ctx,
        kHdr,
        {
            m_prefilter.stage("render_bloom_prefilter.frag", kHdr),
            m_downsample.stage("render_bloom_downsample.frag", kHdr),
            m_upsample.stage("render_bloom_upsample.frag", kHdr),
        });
}

std::uint32_t
BloomPass::computeMipCount(rhi::Extent2D hdrExtent, std::uint32_t requestedMips) noexcept {
    return halfResolutionLevels(hdrExtent, requestedMips);
}

void BloomPass::release() noexcept {
    m_pyramid = {};
    m_prefilter.pipeline = {};
    m_downsample.pipeline = {};
    m_upsample.pipeline = {};
}
} // namespace ar::render
