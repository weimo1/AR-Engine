#include "passes/DeferredLightingPass.h"

namespace ar::render::passes {

PassDeclaration declareDeferredLightingPass(
    bool lightingActive,
    bool shadowsActive,
    bool environmentReady,
    const PresentationGraphImages& images,
    std::vector<GraphSubresourceState>& imports) {
    PassDeclaration decl{};
    if (!lightingActive) {
        return decl;
    }
    using Image = rhi::PresentationImage;
    decl.accesses.reserve(shadowsActive ? 7u : 6u);
    decl.accesses.push_back(makeAccess(Image::Albedo, GraphUsage::FragmentSample));
    decl.accesses.push_back(makeAccess(Image::Normal, GraphUsage::FragmentSample));
    decl.accesses.push_back(makeAccess(Image::Material, GraphUsage::FragmentSample));
    decl.accesses.push_back(makeAccess(Image::EmissiveAo, GraphUsage::FragmentSample));
    decl.accesses.push_back(makeAccess(Image::Depth, GraphUsage::FragmentSample));
    decl.accesses.push_back(makeAccess(Image::Hdr, GraphUsage::ColorWrite, true));
    if (shadowsActive) {
        decl.accesses.push_back(makeAccess(Image::ShadowDepth, GraphUsage::FragmentSample));
    }
    if (environmentReady) {
        decl.hasIndirectReads = true;
        decl.indirectReads.reserve(
            static_cast<std::size_t>(images[kEnvDiffuseImage].mipCount) *
                images[kEnvDiffuseImage].layerCount +
            static_cast<std::size_t>(images[kEnvSpecularImage].mipCount) *
                images[kEnvSpecularImage].layerCount +
            static_cast<std::size_t>(images[kEnvBrdfImage].mipCount) *
                images[kEnvBrdfImage].layerCount);
        importShaderReadImage(images, kEnvDiffuseImage, imports, decl.indirectReads);
        importShaderReadImage(images, kEnvSpecularImage, imports, decl.indirectReads);
        importShaderReadImage(images, kEnvBrdfImage, imports, decl.indirectReads);
    }
    return decl;
}

} // namespace ar::render::passes
