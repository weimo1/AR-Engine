#include "runtime/PresentationTypes.h"
#include "editor/SceneGizmo.h"
#include "core/Math.h"

#include <imgui.h>
#include <ImGuizmo.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>

#include <glm/ext/matrix_clip_space.hpp>
#include <glm/ext/matrix_transform.hpp>
#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
#include <glm/gtc/type_ptr.hpp>

namespace ar::app {
namespace {

constexpr float kPi = std::numbers::pi_v<float>;

glm::vec3 toVec3(const std::array<float, 3>& v) noexcept {
    return glm::vec3(v[0], v[1], v[2]);
}

std::array<float, 3> fromVec3(const glm::vec3& v) noexcept {
    return {v.x, v.y, v.z};
}

glm::quat toQuat(const std::array<float, 4>& xyzw) noexcept {
    glm::quat q(xyzw[3], xyzw[0], xyzw[1], xyzw[2]);
    const float len = glm::length(q);
    if (!std::isfinite(len) || len <= 1e-6F) {
        return glm::quat(1.F, 0.F, 0.F, 0.F);
    }
    return q / len;
}

std::array<float, 4> fromQuat(const glm::quat& q) noexcept {
    const float len = glm::length(q);
    if (!std::isfinite(len) || len <= 1e-6F) {
        return {0.F, 0.F, 0.F, 1.F};
    }
    const glm::quat n = q / len;
    return {n.x, n.y, n.z, n.w};
}

} // namespace

std::array<float, 16>
buildEditorViewProj(const render::StaticCamera& camera, float width, float height) noexcept {
    const glm::quat orient = toQuat(camera.orientation);
    const glm::vec3 pos = toVec3(camera.position);
    const glm::mat4 view =
        glm::mat4_cast(glm::conjugate(orient)) * glm::translate(glm::mat4(1.F), -pos);
    const float aspect = (height > 0.F) ? (width / height) : 1.F;
    const glm::mat4 proj =
        glm::perspectiveRH_ZO(camera.verticalFovRadians, aspect, camera.farPlane, camera.nearPlane);
    const glm::mat4 vp = proj * view;
    std::array<float, 16> out{};
    const float* ptr = glm::value_ptr(vp);
    std::copy_n(ptr, 16u, out.begin());
    return out;
}

std::optional<Ray3> buildCameraRay(
    const render::StaticCamera& camera, float width, float height, float u, float v) noexcept {
    if (!(width > 0.F) || !(height > 0.F) || !std::isfinite(u) || !std::isfinite(v)) {
        return std::nullopt;
    }
    const auto vpArr = buildEditorViewProj(camera, width, height);
    const glm::mat4 vp = glm::make_mat4(vpArr.data());
    const float det = glm::determinant(vp);
    if (!std::isfinite(det) || std::abs(det) <= 1e-12F) {
        return std::nullopt;
    }
    const glm::mat4 invVp = glm::inverse(vp);
    const float ndcX = 2.F * u - 1.F;
    const float ndcY = 1.F - 2.F * v;
    const glm::vec4 nearH = invVp * glm::vec4(ndcX, ndcY, 1.F, 1.F);
    const glm::vec4 midH = invVp * glm::vec4(ndcX, ndcY, 0.5F, 1.F);
    if (std::abs(nearH.w) <= 1e-6F || std::abs(midH.w) <= 1e-6F) {
        return std::nullopt;
    }
    const glm::vec3 pNear = glm::vec3(nearH) / nearH.w;
    const glm::vec3 pMid = glm::vec3(midH) / midH.w;
    const glm::vec3 delta = pMid - pNear;
    const float len = glm::length(delta);
    if (!std::isfinite(len) || len <= 1e-6F) {
        return std::nullopt;
    }
    return Ray3{camera.position, fromVec3(delta / len)};
}

std::optional<ScreenPoint> projectWorldToViewport(
    const std::array<float, 16>& viewProj,
    const std::array<float, 3>& worldPos,
    const runtime::ViewportRect& rect) noexcept {
    if (!(rect.width > 0.F) || !(rect.height > 0.F)) {
        return std::nullopt;
    }
    const glm::mat4 vp = glm::make_mat4(viewProj.data());
    const glm::vec4 clip = vp * glm::vec4(toVec3(worldPos), 1.F);
    if (!std::isfinite(clip.w) || clip.w <= 1e-5F) {
        return std::nullopt;
    }
    const glm::vec3 ndc = glm::vec3(clip) / clip.w;
    const float u = ndc.x * 0.5F + 0.5F;
    const float v = 0.5F - ndc.y * 0.5F;
    return ScreenPoint{rect.x + u * rect.width, rect.y + v * rect.height};
}

GizmoCameraMatrices
buildGizmoCameraMatrices(const render::StaticCamera& camera, float width, float height) noexcept {
    GizmoCameraMatrices out{};
    const glm::mat4 view = glm::mat4_cast(glm::conjugate(toQuat(camera.orientation))) *
                           glm::translate(glm::mat4(1.F), -toVec3(camera.position));
    const glm::mat4 projection = glm::perspectiveRH_NO(
        camera.verticalFovRadians, width / height, camera.nearPlane, camera.farPlane);
    std::copy_n(glm::value_ptr(view), 16u, out.view.begin());
    std::copy_n(glm::value_ptr(projection), 16u, out.projection.begin());
    return out;
}

GizmoInteraction drawSceneGizmo(
    const GizmoCameraMatrices& camera,
    GizmoMode mode,
    const runtime::ViewportRect& rect,
    std::array<float, 16>& world,
    bool enabled) {
    const ImGuizmo::OPERATION operation =
        mode == GizmoMode::Translate
            ? ImGuizmo::TRANSLATE
            : (mode == GizmoMode::Rotate ? ImGuizmo::ROTATE : ImGuizmo::SCALE);
    ImGuizmo::SetOrthographic(false);
    ImGuizmo::SetDrawlist(ImGui::GetWindowDrawList());
    ImGuizmo::SetRect(rect.x, rect.y, rect.width, rect.height);
    ImGuizmo::Enable(enabled);
    const bool changed = ImGuizmo::Manipulate(
        camera.view.data(),
        camera.projection.data(),
        operation,
        mode == GizmoMode::Scale ? ImGuizmo::LOCAL : ImGuizmo::WORLD,
        world.data());
    return {changed, ImGuizmo::IsUsing(), ImGuizmo::IsOver()};
}

std::optional<scene::Transform> localTransformFromGizmo(
    GizmoMode mode,
    const scene::Transform& initialLocal,
    const std::array<float, 16>& parentWorld,
    const std::array<float, 16>& manipulatedWorld) noexcept {
    const glm::mat4 parent = glm::make_mat4(parentWorld.data());
    const glm::mat4 world = glm::make_mat4(manipulatedWorld.data());
    if (!core::isFinite(parent) || !core::isFinite(world)) {
        return std::nullopt;
    }
    const float determinant = glm::determinant(parent);
    if (!std::isfinite(determinant) || std::abs(determinant) < 1e-8F) {
        return std::nullopt;
    }
    const glm::mat4 local = glm::inverse(parent) * world;
    scene::Transform result = initialLocal;
    if (mode == GizmoMode::Translate) {
        result.position = fromVec3(glm::vec3(local[3]));
        return core::isFinite(local) ? std::optional(result) : std::nullopt;
    }
    glm::vec3 position, scale;
    glm::quat rotation;
    if (!core::decomposeTrs(local, position, rotation, scale)) {
        return std::nullopt;
    }
    const glm::mat4 reconstructed = core::composeTrs(position, rotation, scale);
    for (int c = 0; c < 4; ++c) {
        for (int r = 0; r < 4; ++r) {
            if (std::abs(local[c][r] - reconstructed[c][r]) >
                1e-4F * std::max(1.F, std::abs(local[c][r]))) {
                return std::nullopt;
            }
        }
    }
    result.position = fromVec3(position);
    result.rotation = fromQuat(rotation);
    result.scale = fromVec3(scale);
    return result;
}

std::array<float, 3> quaternionToEulerDegrees(const std::array<float, 4>& xyzw) noexcept {
    const glm::vec3 rad = glm::eulerAngles(toQuat(xyzw));
    constexpr float kRadToDeg = 180.F / kPi;
    return {rad.x * kRadToDeg, rad.y * kRadToDeg, rad.z * kRadToDeg};
}

std::array<float, 4> eulerDegreesToQuaternion(const std::array<float, 3>& degreesXYZ) noexcept {
    constexpr float kDegToRad = kPi / 180.F;
    const glm::quat q(
        glm::vec3(degreesXYZ[0] * kDegToRad, degreesXYZ[1] * kDegToRad, degreesXYZ[2] * kDegToRad));
    return fromQuat(q);
}

} // namespace ar::app
