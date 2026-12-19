#pragma once

#include <cstdint>
#include <expected>

#include "core/Error.h"
#include "passes/common/FullscreenFilter.h"
#include "render/View.h"

namespace ar::render {

struct BloomInputs {
    RgTexture hdr{};
    std::uint64_t bindingEpoch = 0;
};

struct BloomPassOutputs {
    RgTexture bloom{};
    std::uint32_t mipLevels = 0u;
};

// Autonomous HDR multi-mip Bloom pass (Jimenez 13-tap Karis prefilter + downsample + 3x3 tent
// additive upsample). Zero passes and zero transient images are created when disabled.
class BloomPass {
public:
    BloomPass() = default;
    ~BloomPass() = default;

    BloomPass(const BloomPass&) = delete;
    BloomPass& operator=(const BloomPass&) = delete;

    [[nodiscard]] std::expected<void, core::Error> prepare(PassPrepareContext& ctx);

    [[nodiscard]] std::expected<BloomPassOutputs, core::Error>
    addToGraph(RenderGraph& graph, BloomInputs inputs, const BloomSettings& settings) const;

    void release() noexcept;

    [[nodiscard]] static std::uint32_t
    computeMipCount(rhi::Extent2D hdrExtent, std::uint32_t requestedMips) noexcept;

private:
    LinearFilterPyramid m_pyramid;
    FullscreenFilter<FilterWrite::Replace> m_prefilter{};
    FullscreenFilter<FilterWrite::Replace> m_downsample{};
    FullscreenFilter<FilterWrite::Add> m_upsample{};
};

} // namespace ar::render
