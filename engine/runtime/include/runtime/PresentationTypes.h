#pragma once

#include "render/FrameTelemetry.h"
#include "rhi/Capabilities.h"
#include "rhi/EnvironmentUpload.h"
#include "rhi/FrameOutput.h"
#include "rhi/FrameTimings.h"
#include "rhi/Overlay.h"
#include "rhi/PresentationSpec.h"
#include "rhi/StaticSceneDraw.h"
#include "rhi/Types.h"

namespace ar::runtime {
// Public presentation values used by RuntimeSession clients. These are exact aliases,
// not copied DTOs or a separate ABI; resource ownership stays in the existing renderer.
using render::FrameProfile;
using render::PassSample;
using rhi::computeViewportRenderExtent;
using rhi::CpuFrameTimings;
using rhi::DebugViewMode;
using rhi::DescriptorHeapStatus;
using rhi::FrameScreenshot;
using rhi::GpuFrameTimings;
using rhi::kApiVersion1_4;
using rhi::kDebugViewModeCount;
using rhi::kFontOverlayTextureId;
using rhi::makeApiVersion;
using rhi::OverlayDrawCommand;
using rhi::OverlayDrawList;
using rhi::OverlayFontAtlas;
using rhi::OverlayTextureDesc;
using rhi::OverlayTextureId;
using rhi::OverlayVertex;
using rhi::packOverlayTextureId;
using rhi::PresentMode;
using rhi::SceneOutputMode;
using rhi::SkySettings;
using rhi::StaticCullMode;
using rhi::unpackOverlayTextureId;
using rhi::ViewportRect;
using rhi::ViewportRequest;
using rhi::ViewportSnapshot;
} // namespace ar::runtime
