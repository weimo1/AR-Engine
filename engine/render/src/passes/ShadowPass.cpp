#include "passes/ShadowPass.h"

namespace ar::render::passes {

PassDeclaration declareShadowPass(bool active) {
    PassDeclaration decl{};
    if (!active) {
        return decl;
    }
    decl.accesses.push_back(
        makeAccess(rhi::PresentationImage::ShadowDepth, GraphUsage::DepthWrite, true));
    return decl;
}

} // namespace ar::render::passes
