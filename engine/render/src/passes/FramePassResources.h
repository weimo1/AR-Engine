#pragma once

#include <array>
#include <cstdint>
#include <utility>
#include <vector>

#include "render/PresentationGraph.h"
#include "render/RenderGraph.h"
#include "rhi/PresentationGraph.h"

namespace ar::render::passes {

inline constexpr std::uint32_t kEnvDiffuseImage = kPresentationEnvDiffuseImage;
inline constexpr std::uint32_t kEnvSpecularImage = kPresentationEnvSpecularImage;
inline constexpr std::uint32_t kEnvBrdfImage = kPresentationEnvBrdfImage;
inline constexpr std::uint32_t kEnvSkyboxImage = kPresentationEnvSkyboxImage;
inline constexpr std::uint32_t kPresentationImageCount =
    static_cast<std::uint32_t>(std::to_underlying(rhi::PresentationImage::Count)) + 4u;

using PresentationGraphImages = std::array<GraphImage, kPresentationImageCount>;

constexpr PresentationGraphImages
makePresentationGraphImages(std::uint32_t environmentSpecularMipCount) noexcept {
    return PresentationGraphImages{
        GraphImage{},                               // Output (swapchain SDR)
        GraphImage{},                               // Albedo (GBuffer 0)
        GraphImage{},                               // Normal (GBuffer 1)
        GraphImage{},                               // Material (GBuffer 2)
        GraphImage{},                               // EmissiveAo (GBuffer 3)
        GraphImage{1, 1, GraphAspect::Depth},       // Depth (Reverse-Z D32F)
        GraphImage{},                               // Hdr (linear RGBA16F)
        GraphImage{1, 1, GraphAspect::Depth},       // ShadowDepth (D32F)
        GraphImage{},                               // ViewportColor (editor offscreen SDR)
        GraphImage{1, 6},                           // Env Diffuse cubemap (1 mip x 6 faces)
        GraphImage{environmentSpecularMipCount, 6}, // Env Specular cubemap (actual mips x 6 faces)
        GraphImage{},                               // Env BRDF LUT (2D)
        GraphImage{1, 6},                           // Env Skybox cubemap (1 mip x 6 faces)
    };
}

struct PassDeclaration {
    std::vector<GraphAccess> accesses;
    bool hasIndirectReads = false;
    std::vector<GraphAccess> indirectReads;

    [[nodiscard]] GraphPass asGraphPass() const noexcept {
        return GraphPass{accesses, hasIndirectReads, indirectReads};
    }
};

constexpr GraphAccess makeAccess(
    rhi::PresentationImage image,
    GraphUsage usage,
    bool discard = false,
    std::uint32_t mip = 0u,
    std::uint32_t layer = 0u) noexcept {
    return GraphAccess{std::to_underlying(image), mip, layer, usage, discard};
}

inline void importShaderReadImage(
    const PresentationGraphImages& images,
    std::uint32_t imageIndex,
    std::vector<GraphSubresourceState>& imports,
    std::vector<GraphAccess>& reads) {
    const GraphImage& desc = images[imageIndex];
    for (std::uint32_t mip = 0u; mip < desc.mipCount; ++mip) {
        for (std::uint32_t layer = 0u; layer < desc.layerCount; ++layer) {
            imports.push_back(
                {imageIndex,
                 mip,
                 layer,
                 GraphLayout::ShaderRead,
                 usageMask(GraphUsage::FragmentSample)});
            reads.push_back({imageIndex, mip, layer, GraphUsage::FragmentSample, false});
        }
    }
}

} // namespace ar::render::passes
