#pragma once

#include <cstdint>
#include <utility>
#include <vector>

#include "render/RenderGraph.h"
#include "rhi/PresentationGraph.h"

namespace ar::render {

inline constexpr std::uint32_t kPresentationEnvDiffuseImage =
    static_cast<std::uint32_t>(std::to_underlying(rhi::PresentationImage::Count)) + 0u;
inline constexpr std::uint32_t kPresentationEnvSpecularImage =
    static_cast<std::uint32_t>(std::to_underlying(rhi::PresentationImage::Count)) + 1u;
inline constexpr std::uint32_t kPresentationEnvBrdfImage =
    static_cast<std::uint32_t>(std::to_underlying(rhi::PresentationImage::Count)) + 2u;
inline constexpr std::uint32_t kPresentationEnvSkyboxImage =
    static_cast<std::uint32_t>(std::to_underlying(rhi::PresentationImage::Count)) + 3u;

struct PresentationGraphInspection {
    rhi::PresentationGraphPlan plan;
    std::vector<GraphSubresourceState> environmentSubresources;
};

[[nodiscard]] std::expected<PresentationGraphInspection, core::Error>
planPresentationGraphDetailed(const rhi::PresentationGraphInput& input);

[[nodiscard]] std::expected<rhi::PresentationGraphPlan, core::Error>
planPresentationGraph(const rhi::PresentationGraphInput& input);

} // namespace ar::render
