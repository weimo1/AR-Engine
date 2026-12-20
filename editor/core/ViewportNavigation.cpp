#include "editor/core/ViewportNavigation.h"

#include "core/Math.h"

#include <glm/gtc/type_ptr.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>

namespace ar::app {

std::expected<render::StaticCamera, core::Error> applyCameraTransaction(
    render::FreeCameraController& liveCamera,
    const render::StaticCamera& candidate,
    const ApplyCameraFn& applyToBackend) {
    if (!applyToBackend) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "camera backend callback is missing"});
    }
    render::FreeCameraController staged = liveCamera;
    if (auto reset = staged.reset(candidate); !reset) {
        return std::unexpected(std::move(reset.error()));
    }
    const render::StaticCamera resolved = staged.camera();
    if (auto applied = applyToBackend(resolved); !applied) {
        return std::unexpected(std::move(applied.error()));
    }
    liveCamera = std::move(staged);
    return resolved;
}

std::expected<FocusNodeResult, core::Error> focusSceneNode(
    const runtime::ISceneQueries& queries,
    const std::optional<render::StaticCamera>& activeCamera,
    render::FreeCameraController& liveCamera,
    const FocusNodeRequest& request,
    const ApplyCameraFn& applyToBackend) {
    if (request.targetNodeId == 0u) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "focus target node ID must be non-zero"});
    }
    const auto targetNode = queries.findSceneNode(request.targetNodeId);
    if (!targetNode) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "focus target node does not exist"});
    }
    const bool finiteMatrix = std::ranges::all_of(
        targetNode->worldMatrix, [](float value) { return std::isfinite(value); });
    if (!finiteMatrix) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "focus target node world transform is not finite"});
    }
    const glm::mat4 world = glm::make_mat4(targetNode->worldMatrix.data());
    const std::array<float, 3> targetOrigin{world[3].x, world[3].y, world[3].z};
    const render::StaticCamera baseCamera = activeCamera.value_or(liveCamera.camera());
    auto candidate = render::FreeCameraController::focusOnPoint(
        baseCamera, targetOrigin, request.distanceMeters);
    if (!candidate) {
        return std::unexpected(std::move(candidate.error()));
    }
    auto applied = applyCameraTransaction(liveCamera, *candidate, applyToBackend);
    if (!applied) {
        return std::unexpected(std::move(applied.error()));
    }
    return FocusNodeResult{targetNode->id, *applied};
}

} // namespace ar::app
