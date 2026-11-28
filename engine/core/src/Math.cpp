#include "core/Math.h"

#include <cmath>

namespace ar::core {

glm::mat4
perspectiveReverseZ(float fovYRad, float aspect, float nearMeters, float farMeters) noexcept {
    // Swapping near/far in RH_ZO maps -near -> 1.0 and -far -> 0.0.
    return glm::perspectiveRH_ZO(fovYRad, aspect, farMeters, nearMeters);
}

glm::mat4 orthoReverseZ(
    float left, float right, float bottom, float top, float nearMeters, float farMeters) noexcept {
    return glm::orthoRH_ZO(left, right, bottom, top, farMeters, nearMeters);
}

float linearizeReverseZDepth(float deviceDepth, float nearMeters, float farMeters) noexcept {
    const float denom = deviceDepth * (farMeters - nearMeters) + nearMeters;
    if (std::abs(denom) < 1e-12F) {
        return farMeters;
    }
    return (nearMeters * farMeters) / denom;
}

glm::mat4 composeTrs(
    const glm::vec3& translation, const glm::quat& rotation, const glm::vec3& scale) noexcept {
    const glm::mat4 t = glm::translate(glm::mat4(1.0F), translation);
    const glm::quat unitRot = (glm::dot(rotation, rotation) > 1e-12F)
                                  ? glm::normalize(rotation)
                                  : glm::quat(1.0F, 0.0F, 0.0F, 0.0F);
    const glm::mat4 r = glm::mat4_cast(unitRot);
    const glm::mat4 s = glm::scale(glm::mat4(1.0F), scale);
    return t * r * s;
}

bool decomposeTrs(
    const glm::mat4& matrix,
    glm::vec3& outTranslation,
    glm::quat& outRotation,
    glm::vec3& outScale) noexcept {
    if (!isFinite(matrix)) {
        return false;
    }

    outTranslation = glm::vec3(matrix[3]);

    glm::vec3 col0(matrix[0]);
    glm::vec3 col1(matrix[1]);
    glm::vec3 col2(matrix[2]);

    float sx = glm::length(col0);
    float sy = glm::length(col1);
    float sz = glm::length(col2);
    if (sx < 1e-7F || sy < 1e-7F || sz < 1e-7F) {
        return false;
    }

    glm::mat3 rotMat(col0 / sx, col1 / sy, col2 / sz);
    if (glm::determinant(rotMat) < 0.0F) {
        sx = -sx;
        rotMat[0] = -rotMat[0];
    }

    outScale = glm::vec3(sx, sy, sz);
    outRotation = glm::normalize(glm::quat_cast(rotMat));
    return isFinite(outRotation);
}

} // namespace ar::core
