#include "passes/DisplayPass.h"

namespace ar::render::passes {

PassDeclaration declareDisplayPass(bool lightingActive, bool shadowsActive, bool editorViewport) {
    PassDeclaration decl{};
    if (!lightingActive) {
        return decl;
    }
    using Image = rhi::PresentationImage;
    // display_sdr.frag statically binds Hdr + GBuffer[4] + Depth (+ ShadowDepth when active) in
    // a single shader; keep all statically bound descriptors in ShaderRead across all views so
    // Vulkan VUID-vkCmdDraw-imageLayout-00344 is satisfied on Descriptor Set and Heap alike.
    decl.accesses.reserve(shadowsActive ? 8u : 7u);
    decl.accesses.push_back(makeAccess(Image::Hdr, GraphUsage::FragmentSample));
    decl.accesses.push_back(makeAccess(Image::Albedo, GraphUsage::FragmentSample));
    decl.accesses.push_back(makeAccess(Image::Normal, GraphUsage::FragmentSample));
    decl.accesses.push_back(makeAccess(Image::Material, GraphUsage::FragmentSample));
    decl.accesses.push_back(makeAccess(Image::EmissiveAo, GraphUsage::FragmentSample));
    decl.accesses.push_back(makeAccess(Image::Depth, GraphUsage::FragmentSample));
    if (shadowsActive) {
        decl.accesses.push_back(makeAccess(Image::ShadowDepth, GraphUsage::FragmentSample));
    }
    decl.accesses.push_back(makeAccess(
        editorViewport ? Image::ViewportColor : Image::Output, GraphUsage::ColorWrite, true));
    return decl;
}

} // namespace ar::render::passes
