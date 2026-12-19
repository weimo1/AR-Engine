#pragma once
#include <expected>
#include "core/Error.h"

#include "render/lighting/EnvironmentUpload.h"
#include "render/frame/FrameOutput.h"
#include "render/frame/FrameProfile.h"
#include "render/frame/FrameTimings.h"
#include "render/presentation/OverlayTypes.h"
#include "render/presentation/PresentationSpec.h"
#include "render/scene/StaticSceneDraw.h"
#include "render/View.h"
#include "rhi/Capabilities.h"
#include "rhi/Types.h"

namespace ar::runtime {
// Public presentation values used by RuntimeSession clients. These are exact aliases,
// not copied DTOs or a separate ABI; resource ownership stays in the existing renderer.
using render::computeViewportRenderExtent;
using render::CpuFrameTimings;
using render::DebugViewMode;
using render::FrameProfile;
using render::FrameScreenshot;
using render::GpuFrameTimings;
using render::kDebugViewModeCount;
using render::kFontOverlayTextureId;
using render::OverlayDrawCommand;
using render::OverlayDrawList;
using render::OverlayFontAtlas;
using render::OverlayTextureDesc;
using render::OverlayTextureId;
using render::OverlayVertex;
using render::packOverlayTextureId;
using render::PassSample;
using render::SceneOutputMode;
using render::SkySettings;
using render::StaticCullMode;
using render::unpackOverlayTextureId;
using render::ViewportRect;
using render::ViewportRequest;
using render::ViewportSnapshot;
using rhi::DescriptorHeapStatus;
using rhi::kApiVersion1_4;
using rhi::makeApiVersion;
using rhi::PresentMode;

// Borrowed after presentation, when viewport and thumbnail textures may be replaced.
class IViewportResources {
public:
    virtual ~IViewportResources() = default;
    [[nodiscard]] virtual ViewportSnapshot viewportSnapshot() const noexcept = 0;
    [[nodiscard]] virtual std::expected<ViewportSnapshot, core::Error>
    configureViewport(ViewportRequest request) = 0;
    [[nodiscard]] virtual std::expected<OverlayTextureId, core::Error>
    registerOverlayTexture(const OverlayTextureDesc& desc) = 0;
    [[nodiscard]] virtual std::expected<void, core::Error>
    unregisterOverlayTexture(OverlayTextureId id) = 0;
};
} // namespace ar::runtime
