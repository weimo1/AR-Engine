#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <vector>

#include "render/StaticRenderInput.h"
#include "rhi/Overlay.h"
#include "scene/StaticScene.h"

namespace ar::app {

enum class GizmoMode {
    Translate,
    Rotate,
    Scale,
};

enum class GizmoAxis {
    None = 0,
    X = 1,
    Y = 2,
    Z = 3,
};

struct Ray3 {
    std::array<float, 3> origin{0.F, 0.F, 0.F};
    std::array<float, 3> direction{0.F, 0.F, -1.F};
};

struct ScreenPoint {
    float x = 0.F;
    float y = 0.F;
};

struct GizmoDragState {
    GizmoMode mode = GizmoMode::Translate;
    GizmoAxis axis = GizmoAxis::None;
    std::uint64_t sceneGeneration = 0u;
    std::uint64_t objectId = 0u;
    scene::Transform startLocalTransform{};
    std::array<float, 16> parentWorldMatrix{
        1.F, 0.F, 0.F, 0.F, 0.F, 1.F, 0.F, 0.F, 0.F, 0.F, 1.F, 0.F, 0.F, 0.F, 0.F, 1.F};
    std::array<float, 16> startWorldMatrix{
        1.F, 0.F, 0.F, 0.F, 0.F, 1.F, 0.F, 0.F, 0.F, 0.F, 1.F, 0.F, 0.F, 0.F, 0.F, 1.F};
    std::array<float, 3> worldOrigin{0.F, 0.F, 0.F};
    std::array<float, 3> axisDirWorld{1.F, 0.F, 0.F};
    float axisLength = 1.F;
    float startAxisParam = 0.F;
    std::array<float, 3> startRotateRadial{1.F, 0.F, 0.F};
    bool hasStartRotateRadial = false;
};

[[nodiscard]] std::array<float, 16>
buildEditorViewProj(const render::StaticCamera& camera, float width, float height) noexcept;

// Generates a world-space camera ray matching ViewPreparation.cpp (RH, Y-up, Reverse-Z).
// (u, v) are normalized viewport coordinates in [0, 1] with (0, 0) at top-left.
[[nodiscard]] std::optional<Ray3> buildCameraRay(
    const render::StaticCamera& camera, float width, float height, float u, float v) noexcept;

[[nodiscard]] std::optional<ScreenPoint> projectWorldToViewport(
    const std::array<float, 16>& viewProj,
    const std::array<float, 3>& worldPos,
    const rhi::ViewportRect& rect) noexcept;

[[nodiscard]] float computeGizmoAxisLength(
    const std::array<float, 3>& cameraPos,
    const std::array<float, 3>& worldOrigin,
    float verticalFovRadians) noexcept;

[[nodiscard]] std::array<float, 3> gizmoAxisDirectionWorld(
    GizmoMode mode, GizmoAxis axis, const std::array<float, 16>& worldMatrix) noexcept;

[[nodiscard]] std::vector<ScreenPoint> sampleRotateRingScreenPoints(
    const std::array<float, 16>& viewProj,
    const std::array<float, 3>& worldOrigin,
    GizmoAxis axis,
    float radius,
    const rhi::ViewportRect& rect,
    int segments = 48);

[[nodiscard]] GizmoAxis hitTestGizmo(
    GizmoMode mode,
    const std::array<float, 16>& viewProj,
    const std::array<float, 16>& worldMatrix,
    float axisLength,
    const rhi::ViewportRect& rect,
    ScreenPoint mousePos,
    float hitThresholdPx = 12.F);

[[nodiscard]] std::optional<GizmoDragState> beginGizmoDrag(
    GizmoMode mode,
    GizmoAxis axis,
    std::uint64_t sceneGeneration,
    std::uint64_t objectId,
    const scene::Transform& startLocal,
    const std::array<float, 16>& parentWorldMatrix,
    const std::array<float, 16>& startWorldMatrix,
    float axisLength,
    const Ray3& startRay) noexcept;

[[nodiscard]] std::optional<scene::Transform>
evaluateGizmoDrag(const GizmoDragState& drag, const Ray3& currentRay) noexcept;

[[nodiscard]] std::array<float, 3>
quaternionToEulerDegrees(const std::array<float, 4>& xyzw) noexcept;

[[nodiscard]] std::array<float, 4>
eulerDegreesToQuaternion(const std::array<float, 3>& degreesXYZ) noexcept;

} // namespace ar::app
