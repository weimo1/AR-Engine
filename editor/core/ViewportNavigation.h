#pragma once

#include "core/Error.h"
#include "render/scene/FreeCameraController.h"
#include "runtime/SceneEdits.h"

#include <cstdint>
#include <expected>
#include <functional>
#include <optional>

namespace ar::app {

struct FocusNodeRequest {
    std::uint64_t targetNodeId = 0u;
    float distanceMeters = 3.2F;
};

struct FocusNodeResult {
    std::uint64_t nodeId = 0u;
    render::StaticCamera camera{};
};

using ApplyCameraFn = std::function<std::expected<void, core::Error>(const render::StaticCamera&)>;

// Two-phase camera transition: validates and resets a staged copy of liveCamera first,
// submits staged.camera() to applyToBackend, and swaps liveCamera only on backend acceptance.
// Failure leaves liveCamera untouched and never mutates scene command history.
[[nodiscard]] std::expected<render::StaticCamera, core::Error> applyCameraTransaction(
    render::FreeCameraController& liveCamera,
    const render::StaticCamera& candidate,
    const ApplyCameraFn& applyToBackend);

// Solves focus framing around the node's world origin using FreeCameraController::focusOnPoint
// and commits through applyCameraTransaction.
[[nodiscard]] std::expected<FocusNodeResult, core::Error> focusSceneNode(
    const runtime::ISceneQueries& queries,
    const std::optional<render::StaticCamera>& activeCamera,
    render::FreeCameraController& liveCamera,
    const FocusNodeRequest& request,
    const ApplyCameraFn& applyToBackend);

} // namespace ar::app
