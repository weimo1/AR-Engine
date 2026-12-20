#include "scene/StaticSceneState.h"

#include <algorithm>
#include <cmath>
#include <limits>

#include <glm/glm.hpp>
#include <glm/gtc/type_ptr.hpp>

namespace ar::runtime {

std::optional<std::uint64_t> StaticSceneSession::pickNodeByRay(
    std::array<float, 3> rayOrigin, std::array<float, 3> rayDirection) const {
    if (!m_state->active || !m_state->active->input) {
        return std::nullopt;
    }
    const glm::vec3 origin(rayOrigin[0], rayOrigin[1], rayOrigin[2]);
    glm::vec3 dir(rayDirection[0], rayDirection[1], rayDirection[2]);
    const float dirLen = glm::length(dir);
    if (!std::isfinite(dirLen) || dirLen <= 1e-6F) {
        return std::nullopt;
    }
    dir /= dirLen;

    std::optional<std::uint64_t> bestId;
    float bestDistance = std::numeric_limits<float>::infinity();

    for (const auto& draw : m_state->active->input->draws) {
        if (!draw.mesh || draw.mesh->vertices.empty()) {
            continue;
        }
        glm::vec3 localMin(std::numeric_limits<float>::infinity());
        glm::vec3 localMax(-std::numeric_limits<float>::infinity());
        for (const auto& v : draw.mesh->vertices) {
            localMin.x = std::min(localMin.x, v.position[0]);
            localMin.y = std::min(localMin.y, v.position[1]);
            localMin.z = std::min(localMin.z, v.position[2]);
            localMax.x = std::max(localMax.x, v.position[0]);
            localMax.y = std::max(localMax.y, v.position[1]);
            localMax.z = std::max(localMax.z, v.position[2]);
        }
        // Pad degenerate thin planes slightly so flat quads remain pickable.
        constexpr float kMinHalfExtent = 1e-3F;
        for (int axis = 0; axis < 3; ++axis) {
            if (localMax[axis] - localMin[axis] < kMinHalfExtent * 2.F) {
                localMin[axis] -= kMinHalfExtent;
                localMax[axis] += kMinHalfExtent;
            }
        }

        const glm::mat4 model = glm::make_mat4(draw.modelMatrix.data());
        const float det = glm::determinant(model);
        if (!std::isfinite(det) || std::abs(det) <= 1e-12F) {
            continue;
        }
        const glm::mat4 invModel = glm::inverse(model);
        const glm::vec3 localOrigin = glm::vec3(invModel * glm::vec4(origin, 1.F));
        const glm::vec3 localDir = glm::vec3(invModel * glm::vec4(dir, 0.F));

        float tMin = 0.F;
        float tMax = std::numeric_limits<float>::infinity();
        bool hit = true;
        for (int axis = 0; axis < 3; ++axis) {
            if (std::abs(localDir[axis]) <= 1e-8F) {
                if (localOrigin[axis] < localMin[axis] || localOrigin[axis] > localMax[axis]) {
                    hit = false;
                    break;
                }
            } else {
                const float invD = 1.F / localDir[axis];
                float t0 = (localMin[axis] - localOrigin[axis]) * invD;
                float t1 = (localMax[axis] - localOrigin[axis]) * invD;
                if (t0 > t1) {
                    std::swap(t0, t1);
                }
                tMin = std::max(tMin, t0);
                tMax = std::min(tMax, t1);
                if (tMin > tMax) {
                    hit = false;
                    break;
                }
            }
        }
        if (!hit || tMax < 0.F) {
            continue;
        }
        const float tLocal = tMin >= 0.F ? tMin : tMax;
        const glm::vec3 hitLocal = localOrigin + localDir * tLocal;
        const glm::vec3 hitWorld = glm::vec3(model * glm::vec4(hitLocal, 1.F));
        const float worldDist = glm::dot(hitWorld - origin, dir);
        if (worldDist >= 0.F && worldDist < bestDistance) {
            bestDistance = worldDist;
            bestId = draw.objectId;
        }
    }
    return bestId;
}

} // namespace ar::runtime
