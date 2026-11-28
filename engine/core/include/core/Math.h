#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <type_traits>

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4201)
#endif
#include <glm/glm.hpp>
#include <glm/gtc/constants.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

namespace ar::core {

template <typename T>
    requires std::is_unsigned_v<T>
[[nodiscard]] constexpr bool isPowerOfTwo(T value) noexcept {
    return value != T{0} && (value & (value - T{1})) == T{0};
}

template <typename T>
    requires std::is_unsigned_v<T>
[[nodiscard]] constexpr T alignUp(T value, T alignment) noexcept {
    if (!isPowerOfTwo(alignment)) {
        return value;
    }
    const T mask = alignment - T{1};
    return (value + mask) & ~mask;
}

template <typename T>
    requires std::is_unsigned_v<T>
[[nodiscard]] constexpr T alignDown(T value, T alignment) noexcept {
    if (!isPowerOfTwo(alignment)) {
        return value;
    }
    const T mask = alignment - T{1};
    return value & ~mask;
}

[[nodiscard]] constexpr float saturate(float value) noexcept {
    return std::clamp(value, 0.0F, 1.0F);
}

[[nodiscard]] inline bool nearlyEqual(float a, float b, float epsilon = 1e-5F) noexcept {
    return std::abs(a - b) <= epsilon;
}

[[nodiscard]] inline bool isFinite(float v) noexcept {
    return std::isfinite(v);
}

[[nodiscard]] inline bool isFinite(const glm::vec2& v) noexcept {
    return std::isfinite(v.x) && std::isfinite(v.y);
}

[[nodiscard]] inline bool isFinite(const glm::vec3& v) noexcept {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

[[nodiscard]] inline bool isFinite(const glm::vec4& v) noexcept {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z) && std::isfinite(v.w);
}

[[nodiscard]] inline bool isFinite(const glm::quat& q) noexcept {
    return std::isfinite(q.x) && std::isfinite(q.y) && std::isfinite(q.z) && std::isfinite(q.w);
}

[[nodiscard]] inline bool isFinite(const glm::mat4& m) noexcept {
    for (int col = 0; col < 4; ++col) {
        if (!isFinite(m[col])) {
            return false;
        }
    }
    return true;
}

// Right-handed, 0..1 depth, Reverse-Z perspective projection (near -> 1.0, far -> 0.0).
// Callers pass physical distances satisfying 0 < nearMeters < farMeters.
[[nodiscard]] glm::mat4
perspectiveReverseZ(float fovYRad, float aspect, float nearMeters, float farMeters) noexcept;

// Right-handed, 0..1 depth, Reverse-Z orthographic projection (near -> 1.0, far -> 0.0).
[[nodiscard]] glm::mat4 orthoReverseZ(
    float left, float right, float bottom, float top, float nearMeters, float farMeters) noexcept;

// Reconstructs positive view-space linear distance from Reverse-Z device depth in [0, 1].
[[nodiscard]] float
linearizeReverseZDepth(float deviceDepth, float nearMeters, float farMeters) noexcept;

// Composes local TRS matrix using AR Engine convention: M_local = T * R * S.
[[nodiscard]] glm::mat4 composeTrs(
    const glm::vec3& translation, const glm::quat& rotation, const glm::vec3& scale) noexcept;

// Decomposes a non-degenerate affine TRS matrix into translation, unit quaternion, and scale.
[[nodiscard]] bool decomposeTrs(
    const glm::mat4& matrix,
    glm::vec3& outTranslation,
    glm::quat& outRotation,
    glm::vec3& outScale) noexcept;

} // namespace ar::core
