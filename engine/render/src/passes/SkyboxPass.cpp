#include "passes/SkyboxPass.h"

namespace ar::render::passes {

PassDeclaration declareSkyboxPass(
    bool skyboxActive,
    const PresentationGraphImages& images,
    std::vector<GraphSubresourceState>& imports) {
    PassDeclaration decl{};
    if (!skyboxActive) {
        return decl;
    }
    using Image = rhi::PresentationImage;
    decl.accesses.push_back(makeAccess(Image::Depth, GraphUsage::FragmentSample));
    decl.accesses.push_back(makeAccess(Image::Hdr, GraphUsage::ColorWrite, false));
    decl.hasIndirectReads = true;
    decl.indirectReads.reserve(
        static_cast<std::size_t>(images[kEnvSkyboxImage].mipCount) *
        images[kEnvSkyboxImage].layerCount);
    importShaderReadImage(images, kEnvSkyboxImage, imports, decl.indirectReads);
    return decl;
}

} // namespace ar::render::passes
