#pragma once

#include <array>
#include <limits>
#include <optional>

#include "core/Math.h"

namespace ar::core {

struct Aabb {
    glm::vec3 min{(std::numeric_limits<float>::max)()};
    glm::vec3 max{-(std::numeric_limits<float>::max)()};

    [[nodiscard]] bool valid() const noexcept {
        return min.x <= max.x && min.y <= max.y && min.z <= max.z;
    }

    void expand(const glm::vec3& point) noexcept {
        min = glm::min(min, point);
        max = glm::max(max, point);
    }

    void expand(const Aabb& other) noexcept {
        if (!other.valid()) {
            return;
        }
        min = glm::min(min, other.min);
        max = glm::max(max, other.max);
    }

    [[nodiscard]] glm::vec3 center() const noexcept {
        return 0.5F * (min + max);
    }
    [[nodiscard]] glm::vec3 extents() const noexcept {
        return 0.5F * (max - min);
    }
    [[nodiscard]] glm::vec3 size() const noexcept {
        return max - min;
    }
    [[nodiscard]] float surfaceArea() const noexcept;

    // Fast Arvo axis-projection transform (matches exact 8-corner transformed envelope).
    [[nodiscard]] Aabb transformed(const glm::mat4& matrix) const noexcept;
};

struct BoundingSphere {
    glm::vec3 center{0.0F};
    float radius = 0.0F;

    [[nodiscard]] bool valid() const noexcept {
        return radius >= 0.0F && isFinite(center);
    }
    [[nodiscard]] static BoundingSphere fromAabb(const Aabb& box) noexcept;
    [[nodiscard]] BoundingSphere transformed(const glm::mat4& matrix) const noexcept;
};

struct Ray {
    glm::vec3 origin{0.0F};
    glm::vec3 direction{0.0F, 0.0F, -1.0F};

    [[nodiscard]] glm::vec3 at(float t) const noexcept {
        return origin + direction * t;
    }

    // Returns nearest non-negative hit distance t, or std::nullopt on miss.
    [[nodiscard]] std::optional<float> intersect(const Aabb& box) const noexcept;
    [[nodiscard]] std::optional<float> intersect(const BoundingSphere& sphere) const noexcept;
    [[nodiscard]] std::optional<float>
    intersectTriangle(const glm::vec3& v0, const glm::vec3& v1, const glm::vec3& v2) const noexcept;
};

struct Frustum {
    // 6 normalized inward-pointing planes (xyz = unit normal, w = distance).
    // Order: Left, Right, Bottom, Top, Near, Far.
    std::array<glm::vec4, 6> planes{};

    [[nodiscard]] static Frustum fromViewProjectionReverseZ(const glm::mat4& viewProj) noexcept;
    [[nodiscard]] bool intersects(const Aabb& box) const noexcept;
    [[nodiscard]] bool intersects(const BoundingSphere& sphere) const noexcept;
};

} // namespace ar::core
