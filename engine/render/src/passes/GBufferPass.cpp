#include "passes/GBufferPass.h"

namespace ar::render::passes {

PassDeclaration declareGBufferPass(bool sceneActive, bool deferredLighting) {
    PassDeclaration decl{};
    if (!sceneActive) {
        return decl;
    }
    using Image = rhi::PresentationImage;
    decl.accesses.reserve(deferredLighting ? 5u : 6u);
    decl.accesses.push_back(makeAccess(Image::Albedo, GraphUsage::ColorWrite, true));
    decl.accesses.push_back(makeAccess(Image::Normal, GraphUsage::ColorWrite, true));
    decl.accesses.push_back(makeAccess(Image::Material, GraphUsage::ColorWrite, true));
    decl.accesses.push_back(makeAccess(Image::EmissiveAo, GraphUsage::ColorWrite, true));
    decl.accesses.push_back(makeAccess(Image::Depth, GraphUsage::DepthWrite, true));
    if (!deferredLighting) {
        decl.accesses.push_back(makeAccess(Image::Output, GraphUsage::ColorWrite, true));
    }
    return decl;
}

void planGBufferIndirectBarriers(
    bool sceneActive,
    rhi::IndirectProducer producer,
    bool capture,
    bool readIndirectCounts,
    rhi::PresentationGraphPlan& plan) {
    if (!sceneActive || producer != rhi::IndirectProducer::GpuCompute) {
        return;
    }
    using Buffer = rhi::IndirectBuffer;
    using Use = rhi::IndirectUse;
    using Phase = rhi::IndirectPhase;
    plan.indirectBarriers[std::to_underlying(Phase::Cull)] = {
        {Buffer::Counts, Use::Clear, Use::ComputeReadWrite}};
    plan.indirectBarriers[std::to_underlying(Phase::Geometry)] = {
        {Buffer::Commands, Use::ComputeWrite, Use::DrawRead},
        {Buffer::Counts, Use::ComputeReadWrite, Use::DrawRead},
        {Buffer::Counts, Use::Clear, Use::DrawRead}};
    if (capture) {
        plan.indirectBarriers[std::to_underlying(Phase::Readback)] = {
            {Buffer::Commands, Use::ComputeWrite, Use::HostRead},
            {Buffer::Counts, Use::ComputeReadWrite, Use::HostRead},
            {Buffer::Counts, Use::Clear, Use::HostRead}};
    } else if (readIndirectCounts) {
        plan.indirectBarriers[std::to_underlying(Phase::Readback)] = {
            {Buffer::Counts, Use::ComputeReadWrite, Use::HostRead},
            {Buffer::Counts, Use::Clear, Use::HostRead}};
    }
}

} // namespace ar::render::passes
