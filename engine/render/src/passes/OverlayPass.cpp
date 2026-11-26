#include "passes/OverlayPass.h"

namespace ar::render::passes {

PassDeclaration declareOverlayPass(bool editorViewport, bool viewportActive, bool overlayActive) {
    PassDeclaration decl{};
    using Image = rhi::PresentationImage;
    if (editorViewport) {
        if (viewportActive) {
            decl.accesses.push_back(makeAccess(Image::ViewportColor, GraphUsage::FragmentSample));
        }
        decl.accesses.push_back(makeAccess(Image::Output, GraphUsage::ColorWrite, true));
    } else if (overlayActive) {
        decl.accesses.push_back(makeAccess(Image::Output, GraphUsage::ColorWrite, false));
    }
    return decl;
}

} // namespace ar::render::passes
