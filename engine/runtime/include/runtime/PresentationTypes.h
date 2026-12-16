#pragma once

#include "render/EnvironmentUpload.h"
#include "render/FrameProfile.h"
#include "render/FrameTimings.h"
#include "render/OverlayTypes.h"
#include "rhi/Capabilities.h"
#include "rhi/FrameOutput.h"
#include "rhi/PresentationSpec.h"
#include "rhi/StaticSceneDraw.h"
#include "rhi/Types.h"

namespace ar::runtime {
// Public presentation values used by RuntimeSession clients. These are exact aliases,
// not copied DTOs or a separate ABI; resource ownership stays in the existing renderer.
using render::computeViewportRenderExtent;
using render::CpuFrameTimings;
using render::FrameProfile;
using render::GpuFrameTimings;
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
using render::unpackOverlayTextureId;
using render::ViewportRect;
using render::ViewportRequest;
using render::ViewportSnapshot;
using rhi::DebugViewMode;
using rhi::DescriptorHeapStatus;
using rhi::FrameScreenshot;
using rhi::kApiVersion1_4;
using rhi::kDebugViewModeCount;
using rhi::makeApiVersion;
using rhi::PresentMode;
using rhi::StaticCullMode;
} // namespace ar::runtime
