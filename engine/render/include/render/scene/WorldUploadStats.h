#pragma once
#include <cstdint>
namespace ar::render {
struct WorldUploadStats {
    std::uint64_t geometryBytes = 0, textureBytes = 0;
    std::uint64_t mainInstanceBytes = 0, shadowInstanceBytes = 0, transparentInstanceBytes = 0,
                  materialBytes = 0, lightBytes = 0;
};

// Factual CPU & candidate-copy telemetry from the last accepted RenderWorld::applyDelta().
// Used by N5 / T134 benchmarks to measure real edit costs before deciding storage changes.
struct WorldEditCostStats {
    std::uint32_t totalBindings = 0u;
    std::uint32_t requestedUpserts = 0u;
    std::uint32_t requestedRemovals = 0u;
    std::uint32_t syncedMaterialSiblings = 0u;
    std::uint32_t forkedStreamCount = 0u;
    bool forkedMain = false;
    bool forkedCasters = false;
    bool forkedMaskCasters = false;
    bool forkedTransparent = false;
    bool forkedMaterials = false;
    std::uint64_t candidateTableCopyBytes = 0u;
    std::uint64_t frozenSnapshotAllocatedBytes = 0u;
    double applyCpuMicroseconds = 0.0;
};
} // namespace ar::render
