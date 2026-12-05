#include "editor/SceneGizmo.h"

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

glm::quat extractRotationFromMatrix(const glm::mat4& m) noexcept {
    glm::mat3 basis(m);
    for (int col = 0; col < 3; ++col) {
        const float len = glm::length(basis[col]);
        if (std::isfinite(len) && len > 1e-6F) {
            basis[col] /= len;
        } else {
            basis[col] =
                glm::vec3(col == 0 ? 1.F : 0.F, col == 1 ? 1.F : 0.F, col == 2 ? 1.F : 0.F);
        }
    }
    if (glm::determinant(basis) < 0.F) {
        basis[0] = -basis[0];
    }
    return glm::normalize(glm::quat_cast(basis));
}

// Closest parameter t along axis line (axisOrigin + axisDir * t) to ray (rayOrigin + rayDir * s).
std::optional<float> closestAxisParamToRay(
    const glm::vec3& axisOrigin,
    const glm::vec3& axisDir,
    const glm::vec3& rayOrigin,
    const glm::vec3& rayDir) noexcept {
    const glm::vec3 w0 = axisOrigin - rayOrigin;
    const float b = glm::dot(axisDir, rayDir);
    const float d = glm::dot(axisDir, w0);
    const float e = glm::dot(rayDir, w0);
    const float denom = 1.F - b * b;
    if (!std::isfinite(denom) || std::abs(denom) <= 1e-5F) {
        return std::nullopt;
    }
    const float t = (b * e - d) / denom;
    return std::isfinite(t) ? std::optional<float>(t) : std::nullopt;
}

std::optional<glm::vec3> intersectRayPlane(
    const glm::vec3& rayOrigin,
    const glm::vec3& rayDir,
    const glm::vec3& planePoint,
    const glm::vec3& planeNormal) noexcept {
    const float denom = glm::dot(rayDir, planeNormal);
    if (!std::isfinite(denom) || std::abs(denom) <= 1e-5F) {
        return std::nullopt;
    }
    const float t = glm::dot(planePoint - rayOrigin, planeNormal) / denom;
    if (!std::isfinite(t) || t < 0.F) {
        return std::nullopt;
    }
    return rayOrigin + rayDir * t;
}

float pointToSegmentDistancePx(ScreenPoint p, ScreenPoint a, ScreenPoint b) noexcept {
    const float abx = b.x - a.x;
    const float aby = b.y - a.y;
    const float apx = p.x - a.x;
    const float apy = p.y - a.y;
    const float lenSq = abx * abx + aby * aby;
    if (lenSq <= 1e-6F) {
        return std::hypot(apx, apy);
    }
    const float t = std::clamp((apx * abx + apy * aby) / lenSq, 0.F, 1.F);
    const float cx = a.x + abx * t;
    const float cy = a.y + aby * t;
    return std::hypot(p.x - cx, p.y - cy);
}

glm::vec3 unitAxisVec(GizmoAxis axis) noexcept {
    switch (axis) {
    case GizmoAxis::X:
        return glm::vec3(1.F, 0.F, 0.F);
    case GizmoAxis::Y:
        return glm::vec3(0.F, 1.F, 0.F);
    case GizmoAxis::Z:
        return glm::vec3(0.F, 0.F, 1.F);
    case GizmoAxis::None:
        break;
    }
    return glm::vec3(1.F, 0.F, 0.F);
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
    const rhi::ViewportRect& rect) noexcept {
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

float computeGizmoAxisLength(
    const std::array<float, 3>& cameraPos,
    const std::array<float, 3>& worldOrigin,
    float verticalFovRadians) noexcept {
    const float dist = glm::length(toVec3(worldOrigin) - toVec3(cameraPos));
    const float halfTan = std::tan(std::clamp(verticalFovRadians, 0.1F, 2.8F) * 0.5F);
    return std::clamp(dist * halfTan * 0.24F, 0.15F, 25.F);
}

std::array<float, 3> gizmoAxisDirectionWorld(
    GizmoMode mode, GizmoAxis axis, const std::array<float, 16>& worldMatrix) noexcept {
    const glm::vec3 base = unitAxisVec(axis);
    if (mode == GizmoMode::Scale) {
        const glm::mat4 world = glm::make_mat4(worldMatrix.data());
        const glm::vec3 localDir = glm::vec3(world * glm::vec4(base, 0.F));
        const float len = glm::length(localDir);
        if (std::isfinite(len) && len > 1e-6F) {
            return fromVec3(localDir / len);
        }
    }
    return fromVec3(base);
}

std::vector<ScreenPoint> sampleRotateRingScreenPoints(
    const std::array<float, 16>& viewProj,
    const std::array<float, 3>& worldOrigin,
    GizmoAxis axis,
    float radius,
    const rhi::ViewportRect& rect,
    int segments) {
    std::vector<ScreenPoint> points;
    if (axis == GizmoAxis::None || segments < 8 || !(radius > 0.F)) {
        return points;
    }
    const glm::vec3 n = unitAxisVec(axis);
    const glm::vec3 u =
        (axis == GizmoAxis::Y) ? glm::vec3(1.F, 0.F, 0.F) : glm::vec3(0.F, 1.F, 0.F);
    const glm::vec3 tangentA = glm::normalize(glm::cross(n, u));
    const glm::vec3 tangentB = glm::normalize(glm::cross(n, tangentA));
    const glm::vec3 origin = toVec3(worldOrigin);

    points.reserve(static_cast<std::size_t>(segments) + 1u);
    for (int i = 0; i <= segments; ++i) {
        const float angle = (2.F * kPi * static_cast<float>(i)) / static_cast<float>(segments);
        const glm::vec3 p =
            origin + (tangentA * std::cos(angle) + tangentB * std::sin(angle)) * radius;
        if (const auto projected = projectWorldToViewport(viewProj, fromVec3(p), rect)) {
            points.push_back(*projected);
        }
    }
    return points;
}

GizmoAxis hitTestGizmo(
    GizmoMode mode,
    const std::array<float, 16>& viewProj,
    const std::array<float, 16>& worldMatrix,
    float axisLength,
    const rhi::ViewportRect& rect,
    ScreenPoint mousePos,
    float hitThresholdPx) {
    const glm::mat4 world = glm::make_mat4(worldMatrix.data());
    const std::array<float, 3> origin{world[3][0], world[3][1], world[3][2]};
    const auto originPx = projectWorldToViewport(viewProj, origin, rect);
    if (!originPx) {
        return GizmoAxis::None;
    }

    GizmoAxis bestAxis = GizmoAxis::None;
    float bestDist = hitThresholdPx;
    constexpr std::array<GizmoAxis, 3> kAxes{GizmoAxis::X, GizmoAxis::Y, GizmoAxis::Z};

    if (mode == GizmoMode::Rotate) {
        for (GizmoAxis axis : kAxes) {
            const auto pts =
                sampleRotateRingScreenPoints(viewProj, origin, axis, axisLength, rect, 48);
            for (std::size_t i = 1u; i < pts.size(); ++i) {
                const float dist = pointToSegmentDistancePx(mousePos, pts[i - 1u], pts[i]);
                if (dist < bestDist) {
                    bestDist = dist;
                    bestAxis = axis;
                }
            }
        }
        return bestAxis;
    }

    for (GizmoAxis axis : kAxes) {
        const glm::vec3 dir = toVec3(gizmoAxisDirectionWorld(mode, axis, worldMatrix));
        const glm::vec3 tipWorld = toVec3(origin) + dir * axisLength;
        const auto tipPx = projectWorldToViewport(viewProj, fromVec3(tipWorld), rect);
        if (!tipPx) {
            continue;
        }
        const float dist = pointToSegmentDistancePx(mousePos, *originPx, *tipPx);
        if (dist < bestDist) {
            bestDist = dist;
            bestAxis = axis;
        }
    }
    return bestAxis;
}

std::optional<GizmoDragState> beginGizmoDrag(
    GizmoMode mode,
    GizmoAxis axis,
    std::uint64_t sceneGeneration,
    std::uint64_t objectId,
    const scene::Transform& startLocal,
    const std::array<float, 16>& parentWorldMatrix,
    const std::array<float, 16>& startWorldMatrix,
    float axisLength,
    const Ray3& startRay) noexcept {
    if (axis == GizmoAxis::None || objectId == 0u || sceneGeneration == 0u) {
        return std::nullopt;
    }
    const glm::mat4 world = glm::make_mat4(startWorldMatrix.data());
    const glm::vec3 origin(world[3]);
    const glm::vec3 axisDir = toVec3(gizmoAxisDirectionWorld(mode, axis, startWorldMatrix));
    const glm::vec3 rayO = toVec3(startRay.origin);
    const glm::vec3 rayD = glm::normalize(toVec3(startRay.direction));

    GizmoDragState state{};
    state.mode = mode;
    state.axis = axis;
    state.sceneGeneration = sceneGeneration;
    state.objectId = objectId;
    state.startLocalTransform = startLocal;
    state.parentWorldMatrix = parentWorldMatrix;
    state.startWorldMatrix = startWorldMatrix;
    state.worldOrigin = fromVec3(origin);
    state.axisDirWorld = fromVec3(axisDir);
    state.axisLength = std::max(axisLength, 0.1F);

    if (mode == GizmoMode::Rotate) {
        const auto hit = intersectRayPlane(rayO, rayD, origin, axisDir);
        if (!hit) {
            return std::nullopt;
        }
        const glm::vec3 radial = *hit - origin;
        const float rLen = glm::length(radial);
        if (!std::isfinite(rLen) || rLen <= 1e-5F) {
            return std::nullopt;
        }
        state.startRotateRadial = fromVec3(radial / rLen);
        state.hasStartRotateRadial = true;
    } else {
        const auto t = closestAxisParamToRay(origin, axisDir, rayO, rayD);
        if (!t) {
            return std::nullopt;
        }
        state.startAxisParam = *t;
    }
    return state;
}

std::optional<scene::Transform>
evaluateGizmoDrag(const GizmoDragState& drag, const Ray3& currentRay) noexcept {
    const glm::vec3 origin = toVec3(drag.worldOrigin);
    const glm::vec3 axisDir = toVec3(drag.axisDirWorld);
    const glm::vec3 rayO = toVec3(currentRay.origin);
    const glm::vec3 rayD = glm::normalize(toVec3(currentRay.direction));
    const glm::mat4 parentWorld = glm::make_mat4(drag.parentWorldMatrix.data());

    scene::Transform result = drag.startLocalTransform;
    switch (drag.mode) {
    case GizmoMode::Translate: {
        const auto tNow = closestAxisParamToRay(origin, axisDir, rayO, rayD);
        if (!tNow) {
            return std::nullopt;
        }
        const float det = glm::determinant(parentWorld);
        if (!std::isfinite(det) || std::abs(det) <= 1e-12F) {
            return std::nullopt;
        }
        const float delta = *tNow - drag.startAxisParam;
        const glm::vec3 newWorldPos = origin + axisDir * delta;
        const glm::vec3 newLocalPos =
            glm::vec3(glm::inverse(parentWorld) * glm::vec4(newWorldPos, 1.F));
        if (!std::isfinite(newLocalPos.x) || !std::isfinite(newLocalPos.y) ||
            !std::isfinite(newLocalPos.z)) {
            return std::nullopt;
        }
        result.position = fromVec3(newLocalPos);
        return result;
    }
    case GizmoMode::Rotate: {
        if (!drag.hasStartRotateRadial) {
            return std::nullopt;
        }
        const auto hit = intersectRayPlane(rayO, rayD, origin, axisDir);
        if (!hit) {
            return std::nullopt;
        }
        const glm::vec3 radial = *hit - origin;
        const float rLen = glm::length(radial);
        if (!std::isfinite(rLen) || rLen <= 1e-5F) {
            return std::nullopt;
        }
        const glm::vec3 curRadial = radial / rLen;
        const glm::vec3 startRadial = toVec3(drag.startRotateRadial);
        const float sinA = glm::dot(glm::cross(startRadial, curRadial), axisDir);
        const float cosA = std::clamp(glm::dot(startRadial, curRadial), -1.F, 1.F);
        const float deltaAngle = std::atan2(sinA, cosA);

        const glm::quat parentRot = extractRotationFromMatrix(parentWorld);
        const glm::quat startLocalRot = toQuat(drag.startLocalTransform.rotation);
        const glm::quat startWorldRot = glm::normalize(parentRot * startLocalRot);
        const glm::quat deltaWorldRot = glm::angleAxis(deltaAngle, axisDir);
        const glm::quat newWorldRot = glm::normalize(deltaWorldRot * startWorldRot);
        const glm::quat newLocalRot = glm::normalize(glm::conjugate(parentRot) * newWorldRot);
        result.rotation = fromQuat(newLocalRot);
        return result;
    }
    case GizmoMode::Scale: {
        const auto tNow = closestAxisParamToRay(origin, axisDir, rayO, rayD);
        if (!tNow) {
            return std::nullopt;
        }
        const float delta = *tNow - drag.startAxisParam;
        const float factor = std::clamp(1.F + delta / drag.axisLength, 0.05F, 100.F);
        const std::size_t idx =
            drag.axis == GizmoAxis::X ? 0u : (drag.axis == GizmoAxis::Y ? 1u : 2u);
        result.scale[idx] = std::clamp(drag.startLocalTransform.scale[idx] * factor, 0.01F, 1000.F);
        return result;
    }
    }
    return std::nullopt;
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
