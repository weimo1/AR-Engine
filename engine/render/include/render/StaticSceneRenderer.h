#pragma once

#include <expected>

#include "core/Error.h"
#include "render/StaticRenderInput.h"
#include "rhi/StaticSceneDraw.h"

namespace ar::render {

[[nodiscard]] std::expected<rhi::FrameView, core::Error>
buildFrameView(const StaticCamera& camera, bool enableGBuffer);

} // namespace ar::render
