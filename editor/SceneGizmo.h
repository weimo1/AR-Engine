#pragma once

#include "runtime/PresentationTypes.h"
#include <array>
#include <cstdint>
#include <optional>
#include <vector>

#include "render/scene/StaticRenderInput.h"
#include "scene/StaticScene.h"

namespace ar::app {

enum class GizmoMode {
    Translate,
    Rotate,
    Scale,
};

struct Ray3 {
    std::array<float, 3> origin{0.F, 0.F, 0.F};
    std::array<float, 3> direction{0.F, 0.F, -1.F};
};

struct ScreenPoint {
    float x = 0.F;
    float y = 0.F;
};

// A gesture owns its initial local transform and parent frame until commit/cancel.
// Mouse hit-testing and manipulation are exclusively owned by ImGuizmo.
struct GizmoDragState {
    GizmoMode mode = GizmoMode::Translate;
    std::uint64_t sceneGeneration = 0u;
    std::uint64_t objectId = 0u;
    scene::Transform startLocalTransform{};
    std::array<float, 16> parentWorldMatrix{};
    std::array<float, 16> manipulatedWorldMatrix{};
};

struct GizmoCameraMatrices {
    std::array<float, 16> view{};
    std::array<float, 16> projection{};
};

// ImGuizmo uses standard RH -1..1 depth, independent of the renderer's Reverse-Z.
[[nodiscard]] GizmoCameraMatrices
buildGizmoCameraMatrices(const render::StaticCamera& camera, float width, float height) noexcept;

struct GizmoInteraction {
    bool changed = false;
    bool usingGizmo = false;
    bool hovered = false;
};

// Called inside the Scene View ImGui window, after BeginFrame; rect is in logical pixels.
[[nodiscard]] GizmoInteraction drawSceneGizmo(
    const GizmoCameraMatrices& camera,
    GizmoMode mode,
    const runtime::ViewportRect& rect,
    std::array<float, 16>& world,
    bool enabled);

// Converts the absolute world matrix produced by ImGuizmo to scene-local TRS.
// Singular parents, non-finite matrices and non-representable shear are rejected.
[[nodiscard]] std::optional<scene::Transform> localTransformFromGizmo(
    GizmoMode mode,
    const scene::Transform& initialLocal,
    const std::array<float, 16>& parentWorld,
    const std::array<float, 16>& manipulatedWorld) noexcept;

[[nodiscard]] std::array<float, 16>
buildEditorViewProj(const render::StaticCamera& camera, float width, float height) noexcept;

// Generates a world-space camera ray matching ViewPreparation.cpp (RH, Y-up, Reverse-Z).
// (u, v) are normalized viewport coordinates in [0, 1] with (0, 0) at top-left.
[[nodiscard]] std::optional<Ray3> buildCameraRay(
    const render::StaticCamera& camera, float width, float height, float u, float v) noexcept;

[[nodiscard]] std::optional<ScreenPoint> projectWorldToViewport(
    const std::array<float, 16>& viewProj,
    const std::array<float, 3>& worldPos,
    const runtime::ViewportRect& rect) noexcept;

[[nodiscard]] std::array<float, 3>
quaternionToEulerDegrees(const std::array<float, 4>& xyzw) noexcept;

[[nodiscard]] std::array<float, 4>
eulerDegreesToQuaternion(const std::array<float, 3>& degreesXYZ) noexcept;

} // namespace ar::app
