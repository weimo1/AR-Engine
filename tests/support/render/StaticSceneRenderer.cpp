#include "support/render/StaticSceneRenderer.h"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <span>

#include <glm/ext/matrix_clip_space.hpp>
#include <glm/ext/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>
#include <glm/gtc/type_ptr.hpp>

namespace ar::render {
namespace {

bool allFinite(std::span<const float> values) noexcept {
    return std::ranges::all_of(values, [](float value) { return std::isfinite(value); });
}

core::Error invalidCamera(const char* message) {
    return core::Error{
        core::ErrorCategory::InvalidArguments, core::ErrorStage::Validation, message, {}};
}

} // namespace

std::expected<rhi::FrameView, core::Error>
buildFrameView(const StaticCamera& camera, bool enableGBuffer) {
    if (!allFinite(camera.position) || !allFinite(camera.orientation)) {
        return std::unexpected(invalidCamera("camera position or orientation is non-finite"));
    }
    if (!std::isfinite(camera.nearPlane) || !std::isfinite(camera.farPlane) ||
        !(camera.nearPlane > 0.F) || !(camera.farPlane > camera.nearPlane)) {
        return std::unexpected(invalidCamera("camera clip planes require 0 < near < far"));
    }
    if (!std::isfinite(camera.verticalFovRadians) || !(camera.verticalFovRadians > 0.F) ||
        !(camera.verticalFovRadians < std::numbers::pi_v<float>)) {
        return std::unexpected(invalidCamera("camera vertical FOV must be in (0, pi)"));
    }
    const auto& [px, py, pz] = camera.position;
    const auto& [x, y, z, w] = camera.orientation;
    const float lengthSquared = x * x + y * y + z * z + w * w;
    if (!std::isfinite(lengthSquared) || !(lengthSquared > 0.F)) {
        return std::unexpected(invalidCamera("camera orientation quaternion must be non-zero"));
    }
    const float invLength = 1.F / std::sqrt(lengthSquared);
    if (!std::isfinite(invLength)) {
        return std::unexpected(invalidCamera("camera orientation quaternion cannot be normalized"));
    }
    const glm::quat orientation(w * invLength, x * invLength, y * invLength, z * invLength);
    const auto view = glm::mat4_cast(glm::conjugate(orientation)) *
                      glm::translate(glm::mat4(1.F), {-px, -py, -pz});
    auto projection =
        glm::perspectiveRH_ZO(camera.verticalFovRadians, 1.F, camera.farPlane, camera.nearPlane);
    if (!enableGBuffer) {
        projection[1][1] *= -1.F;
    }
    const auto clipFromWorld = projection * view;
    const auto inverseProjection = glm::inverse(projection);
    const auto viewToWorld =
        glm::translate(glm::mat4(1.F), {px, py, pz}) * glm::mat4_cast(orientation);

    rhi::FrameView result{};
    std::copy_n(glm::value_ptr(view), result.view.size(), result.view.begin());
    std::copy_n(
        glm::value_ptr(clipFromWorld), result.clipFromWorld.size(), result.clipFromWorld.begin());
    std::copy_n(
        glm::value_ptr(inverseProjection),
        result.inverseProjection.size(),
        result.inverseProjection.begin());
    std::copy_n(glm::value_ptr(viewToWorld), result.viewToWorld.size(), result.viewToWorld.begin());
    result.nearPlane = camera.nearPlane;
    result.farPlane = camera.farPlane;
    if (!allFinite(result.view) || !allFinite(result.clipFromWorld) ||
        !allFinite(result.inverseProjection) || !allFinite(result.viewToWorld)) {
        return std::unexpected(invalidCamera("camera parameters produce non-finite view matrices"));
    }
    return result;
}

} // namespace ar::render
