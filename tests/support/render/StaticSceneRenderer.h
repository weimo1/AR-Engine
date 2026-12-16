#pragma once

#include <expected>

#include "core/Error.h"
#include "render/StaticRenderInput.h"
#include "render/StaticSceneDraw.h"

namespace ar::render {

[[nodiscard]] std::expected<FrameView, core::Error>
buildFrameView(const StaticCamera& camera, bool enableGBuffer);

} // namespace ar::render
