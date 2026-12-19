#pragma once
#include "render/frame/RenderPipelineTypes.h"
#include "render/graph/PassContext.h"

namespace ar::render::detail {

// For raster effects reconstructing view-space surfaces. Each pass declares its own tokens.
// A token stays local to this graph pass. Only recording resolves a physical binding.
struct SurfaceReads {
    RgSampledTexture depth;
    RgSampledTexture viewNormal;
    RgBufferRead camera;

    [[nodiscard]] static SurfaceReads declare(
        RasterPassBuilder& builder,
        RgTexture depthTexture,
        RgTexture normalTexture,
        RgBuffer frame) {
        return {
            .depth = builder.readTexture(depthTexture, rhi::ImageAspect::Depth),
            .viewNormal = builder.readTexture(normalTexture),
            .camera = builder.readBuffer(frame, rhi::ShaderStage::Fragment)};
    }

    template <class Params> void bind(RasterContext& context, Params& params) const {
        params.depthSlot = context.sampledSlot(depth);
        params.normalSlot = context.sampledSlot(viewNormal);
        params.frameSlot = context.bufferSlot(camera);
    }
};

} // namespace ar::render::detail
