#include "core/Bounds.h"

#include <algorithm>
#include <cmath>

namespace ar::core {

float Aabb::surfaceArea() const noexcept {
    if (!valid()) {
        return 0.0F;
    }
    const glm::vec3 d = size();
    return 2.0F * (d.x * d.y + d.y * d.z + d.z * d.x);
}

Aabb Aabb::transformed(const glm::mat4& matrix) const noexcept {
    if (!valid()) {
        return {};
    }
    const glm::vec3 c = center();
    const glm::vec3 e = extents();

    const glm::vec3 newCenter = glm::vec3(matrix * glm::vec4(c, 1.0F));
    const glm::vec3 axisX = glm::abs(glm::vec3(matrix[0]));
    const glm::vec3 axisY = glm::abs(glm::vec3(matrix[1]));
    const glm::vec3 axisZ = glm::abs(glm::vec3(matrix[2]));
    const glm::vec3 newExtents = axisX * e.x + axisY * e.y + axisZ * e.z;
    return Aabb{newCenter - newExtents, newCenter + newExtents};
}

BoundingSphere BoundingSphere::fromAabb(const Aabb& box) noexcept {
    if (!box.valid()) {
        return {};
    }
    return BoundingSphere{box.center(), glm::length(box.extents())};
}

BoundingSphere BoundingSphere::transformed(const glm::mat4& matrix) const noexcept {
    const glm::vec3 newCenter = glm::vec3(matrix * glm::vec4(center, 1.0F));
    const float sx = glm::length(glm::vec3(matrix[0]));
    const float sy = glm::length(glm::vec3(matrix[1]));
    const float sz = glm::length(glm::vec3(matrix[2]));
    const float maxScale = (std::max)({sx, sy, sz});
    return BoundingSphere{newCenter, radius * maxScale};
}

std::optional<float> Ray::intersect(const Aabb& box) const noexcept {
    if (!box.valid()) {
        return std::nullopt;
    }
    float tMin = 0.0F;
    float tMax = (std::numeric_limits<float>::max)();

    for (int axis = 0; axis < 3; ++axis) {
        const float dir = direction[axis];
        const float orig = origin[axis];
        if (std::abs(dir) < 1e-8F) {
            if (orig < box.min[axis] || orig > box.max[axis]) {
                return std::nullopt;
            }
            continue;
        }
        const float invD = 1.0F / dir;
        float t0 = (box.min[axis] - orig) * invD;
        float t1 = (box.max[axis] - orig) * invD;
        if (t0 > t1) {
            std::swap(t0, t1);
        }
        tMin = (std::max)(tMin, t0);
        tMax = (std::min)(tMax, t1);
        if (tMin > tMax) {
            return std::nullopt;
        }
    }
    return tMin;
}

std::optional<float> Ray::intersect(const BoundingSphere& sphere) const noexcept {
    if (!sphere.valid()) {
        return std::nullopt;
    }
    const glm::vec3 oc = origin - sphere.center;
    const float a = glm::dot(direction, direction);
    if (a < 1e-12F) {
        return std::nullopt;
    }
    const float halfB = glm::dot(oc, direction);
    const float c = glm::dot(oc, oc) - sphere.radius * sphere.radius;
    const float discriminant = halfB * halfB - a * c;
    if (discriminant < 0.0F) {
        return std::nullopt;
    }
    const float sqrtDisc = std::sqrt(discriminant);
    float t = (-halfB - sqrtDisc) / a;
    if (t < 0.0F) {
        t = (-halfB + sqrtDisc) / a;
    }
    if (t < 0.0F) {
        return std::nullopt;
    }
    return t;
}

std::optional<float> Ray::intersectTriangle(
    const glm::vec3& v0, const glm::vec3& v1, const glm::vec3& v2) const noexcept {
    constexpr float kEps = 1e-7F;
    const glm::vec3 edge1 = v1 - v0;
    const glm::vec3 edge2 = v2 - v0;
    const glm::vec3 h = glm::cross(direction, edge2);
    const float det = glm::dot(edge1, h);
    if (std::abs(det) < kEps) {
        return std::nullopt;
    }
    const float invDet = 1.0F / det;
    const glm::vec3 s = origin - v0;
    const float u = invDet * glm::dot(s, h);
    if (u < 0.0F || u > 1.0F) {
        return std::nullopt;
    }
    const glm::vec3 q = glm::cross(s, edge1);
    const float v = invDet * glm::dot(direction, q);
    if (v < 0.0F || (u + v) > 1.0F) {
        return std::nullopt;
    }
    const float t = invDet * glm::dot(edge2, q);
    if (t < 0.0F) {
        return std::nullopt;
    }
    return t;
}

Frustum Frustum::fromViewProjectionReverseZ(const glm::mat4& vp) noexcept {
    auto row = [&vp](int r) noexcept { return glm::vec4(vp[0][r], vp[1][r], vp[2][r], vp[3][r]); };
    const glm::vec4 r0 = row(0);
    const glm::vec4 r1 = row(1);
    const glm::vec4 r2 = row(2);
    const glm::vec4 r3 = row(3);

    Frustum f{};
    f.planes[0] = r3 + r0; // Left:   x + w >= 0
    f.planes[1] = r3 - r0; // Right:  w - x >= 0
    f.planes[2] = r3 + r1; // Bottom: y + w >= 0
    f.planes[3] = r3 - r1; // Top:    w - y >= 0
    f.planes[4] = r3 - r2; // Near (Reverse-Z: z <= w)
    f.planes[5] = r2;      // Far  (Reverse-Z: z >= 0)

    for (glm::vec4& plane : f.planes) {
        const float len = glm::length(glm::vec3(plane));
        if (len > 1e-12F) {
            plane /= len;
        }
    }
    return f;
}

bool Frustum::intersects(const Aabb& box) const noexcept {
    if (!box.valid()) {
        return false;
    }
    for (const glm::vec4& plane : planes) {
        const glm::vec3 p{
            plane.x >= 0.0F ? box.max.x : box.min.x,
            plane.y >= 0.0F ? box.max.y : box.min.y,
            plane.z >= 0.0F ? box.max.z : box.min.z};
        if (glm::dot(glm::vec3(plane), p) + plane.w < 0.0F) {
            return false;
        }
    }
    return true;
}

bool Frustum::intersects(const BoundingSphere& sphere) const noexcept {
    if (!sphere.valid()) {
        return false;
    }
    for (const glm::vec4& plane : planes) {
        if (glm::dot(glm::vec3(plane), sphere.center) + plane.w < -sphere.radius) {
            return false;
        }
    }
    return true;
}

} // namespace ar::core
