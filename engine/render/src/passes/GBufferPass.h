#pragma once

#include "passes/FramePassResources.h"

namespace ar::render::passes {

// Geometry / GBuffer pass: clears and writes Albedo, Normal, Material, EmissiveAo, and Reverse-Z
// Depth (plus swapchain Output directly when deferred lighting is off).
[[nodiscard]] PassDeclaration declareGBufferPass(bool sceneActive, bool deferredLighting);

// Populates GPU compute-cull indirect command/count buffer barriers for Cull, Geometry, and
// optional Host Readback phases.
void planGBufferIndirectBarriers(
    bool sceneActive,
    rhi::IndirectProducer producer,
    bool capture,
    bool readIndirectCounts,
    rhi::PresentationGraphPlan& plan);

} // namespace ar::render::passes
