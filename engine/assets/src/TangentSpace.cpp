#include "TangentSpace.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace ar::assets::detail {
namespace {

struct Vec3 {
    double x = 0.0;
    double y = 0.0;
    double z = 0.0;
};

constexpr Vec3 operator+(Vec3 a, Vec3 b) noexcept {
    return {a.x + b.x, a.y + b.y, a.z + b.z};
}
constexpr Vec3 operator-(Vec3 a, Vec3 b) noexcept {
    return {a.x - b.x, a.y - b.y, a.z - b.z};
}
constexpr Vec3 operator*(Vec3 a, double s) noexcept {
    return {a.x * s, a.y * s, a.z * s};
}
constexpr double dot(Vec3 a, Vec3 b) noexcept {
    return a.x * b.x + a.y * b.y + a.z * b.z;
}
constexpr Vec3 cross(Vec3 a, Vec3 b) noexcept {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
double length(Vec3 a) noexcept {
    return std::sqrt(dot(a, a));
}

Vec3 fromArray(const std::array<float, 3>& v) noexcept {
    return {static_cast<double>(v[0]), static_cast<double>(v[1]), static_cast<double>(v[2])};
}

std::expected<void, AssetError> ensureNormalsPresent(
    StaticMesh& mesh, const std::filesystem::path& source, std::size_t maxElements) {
    if (!mesh.normals.empty()) {
        if (mesh.normals.size() != mesh.vertices.size()) {
            return std::unexpected(
                AssetError{
                    AssetStage::Geometry, source, "vertex normal count does not match vertices"});
        }
        return {};
    }

    std::vector<StaticVertex> flatVerts;
    std::vector<std::array<float, 3>> flatNormals;
    std::vector<std::uint32_t> flatIndices;
    flatVerts.reserve(mesh.indices.size());
    flatNormals.reserve(mesh.indices.size());
    flatIndices.reserve(mesh.indices.size());

    for (std::size_t t = 0u; t + 2u < mesh.indices.size(); t += 3u) {
        const auto& v0 = mesh.vertices[mesh.indices[t]];
        const auto& v1 = mesh.vertices[mesh.indices[t + 1u]];
        const auto& v2 = mesh.vertices[mesh.indices[t + 2u]];
        const Vec3 e1 = fromArray(v1.position) - fromArray(v0.position);
        const Vec3 e2 = fromArray(v2.position) - fromArray(v0.position);
        const Vec3 n = cross(e1, e2);
        const double len = length(n);
        if (!(len > 1e-12) || !std::isfinite(len)) {
            continue;
        }
        if (flatVerts.size() + 3u > maxElements || flatIndices.size() + 3u > maxElements) {
            return std::unexpected(
                AssetError{
                    AssetStage::Geometry,
                    source,
                    "normal generation split exceeded maximum vertex/index capacity"});
        }
        const std::array<float, 3> unitN{
            static_cast<float>(n.x / len),
            static_cast<float>(n.y / len),
            static_cast<float>(n.z / len)};
        for (const auto* v : {&v0, &v1, &v2}) {
            flatIndices.push_back(static_cast<std::uint32_t>(flatVerts.size()));
            flatVerts.push_back(*v);
            flatNormals.push_back(unitN);
        }
    }
    if (flatIndices.empty()) {
        return std::unexpected(
            AssetError{AssetStage::Geometry, source, "mesh has no non-degenerate triangles"});
    }
    mesh.vertices = std::move(flatVerts);
    mesh.normals = std::move(flatNormals);
    mesh.indices = std::move(flatIndices);
    return {};
}

} // namespace

std::expected<void, AssetError> generateMeshTangents(
    StaticMesh& mesh, const std::filesystem::path& source, std::size_t maxElements) {
    if (mesh.vertices.empty() || mesh.indices.empty() || (mesh.indices.size() % 3u) != 0u) {
        return std::unexpected(
            AssetError{
                AssetStage::Geometry, source, "invalid mesh topology for tangent generation"});
    }
    if (auto normalsOk = ensureNormalsPresent(mesh, source, maxElements); !normalsOk) {
        return normalsOk;
    }

    struct WeldGroup {
        Vec3 refTangent{};
        Vec3 sumTangent{};
        double weightSum = 0.0;
        float handedness = 1.F;
        std::uint32_t outVertex = 0u;
    };

    // Per original vertex index: weld groups split automatically on handedness flip or sharp
    // tangent crease (cos(angle) < 0.5, i.e., angle > 60 deg) so hard UV/mirror seams never bleed.
    std::vector<std::vector<WeldGroup>> groupsByOrigVertex(mesh.vertices.size());
    std::vector<StaticVertex> outVertices;
    std::vector<std::array<float, 3>> outNormals;
    std::vector<std::uint32_t> outIndices;
    outVertices.reserve(mesh.vertices.size());
    outNormals.reserve(mesh.vertices.size());
    outIndices.reserve(mesh.indices.size());

    constexpr double kCreaseCosThreshold = 0.5;
    std::size_t validTriangleCount = 0u;

    for (std::size_t t = 0u; t < mesh.indices.size(); t += 3u) {
        const std::array<std::uint32_t, 3> idx{
            mesh.indices[t], mesh.indices[t + 1u], mesh.indices[t + 2u]};
        const Vec3 p0 = fromArray(mesh.vertices[idx[0]].position);
        const Vec3 p1 = fromArray(mesh.vertices[idx[1]].position);
        const Vec3 p2 = fromArray(mesh.vertices[idx[2]].position);
        const Vec3 e1 = p1 - p0;
        const Vec3 e2 = p2 - p0;
        const double area2 = length(cross(e1, e2));
        if (!(area2 > 1e-12) || !std::isfinite(area2)) {
            continue;
        }
        ++validTriangleCount;

        const double du1 = static_cast<double>(mesh.vertices[idx[1]].uv[0]) -
                           static_cast<double>(mesh.vertices[idx[0]].uv[0]);
        const double dv1 = static_cast<double>(mesh.vertices[idx[1]].uv[1]) -
                           static_cast<double>(mesh.vertices[idx[0]].uv[1]);
        const double du2 = static_cast<double>(mesh.vertices[idx[2]].uv[0]) -
                           static_cast<double>(mesh.vertices[idx[0]].uv[0]);
        const double dv2 = static_cast<double>(mesh.vertices[idx[2]].uv[1]) -
                           static_cast<double>(mesh.vertices[idx[0]].uv[1]);
        const double det = du1 * dv2 - du2 * dv1;
        if (!std::isfinite(det) || std::abs(det) <= 1e-12) {
            return std::unexpected(
                AssetError{
                    AssetStage::Geometry,
                    source,
                    "degenerate UVs cannot generate tangent space for normal-mapped mesh"});
        }

        const double invDet = 1.0 / det;
        const Vec3 triT = (e1 * dv2 - e2 * dv1) * invDet;
        const Vec3 triB = (e2 * du1 - e1 * du2) * invDet;
        const std::array<Vec3, 3> corners{p0, p1, p2};

        for (std::size_t c = 0u; c < 3u; ++c) {
            const std::uint32_t origIdx = idx[c];
            const Vec3 n = fromArray(mesh.normals[origIdx]);
            const Vec3 edgeA = corners[(c + 1u) % 3u] - corners[c];
            const Vec3 edgeB = corners[(c + 2u) % 3u] - corners[c];
            const double lenA = length(edgeA);
            const double lenB = length(edgeB);
            double cornerAngle = 1.0;
            if (lenA > 1e-12 && lenB > 1e-12) {
                const double cosA = std::clamp(dot(edgeA, edgeB) / (lenA * lenB), -1.0, 1.0);
                cornerAngle = std::max(1e-4, std::acos(cosA));
            }

            const Vec3 orthoT = triT - n * dot(n, triT);
            const double orthoLen = length(orthoT);
            if (!std::isfinite(orthoLen) || orthoLen <= 1e-10) {
                return std::unexpected(
                    AssetError{
                        AssetStage::Geometry,
                        source,
                        "degenerate tangent orthogonal to normal in normal-mapped mesh"});
            }
            const Vec3 unitT = orthoT * (1.0 / orthoLen);
            const float handedness = (dot(cross(n, unitT), triB) < 0.0) ? -1.F : 1.F;

            auto& groups = groupsByOrigVertex[origIdx];
            WeldGroup* matched = nullptr;
            for (auto& g : groups) {
                if (g.handedness == handedness && dot(g.refTangent, unitT) >= kCreaseCosThreshold) {
                    matched = &g;
                    break;
                }
            }
            if (matched == nullptr) {
                if (outVertices.size() >= maxElements) {
                    return std::unexpected(
                        AssetError{
                            AssetStage::Geometry,
                            source,
                            "tangent seam splitting exceeded maximum vertex capacity"});
                }
                const auto newIdx = static_cast<std::uint32_t>(outVertices.size());
                outVertices.push_back(mesh.vertices[origIdx]);
                outNormals.push_back(mesh.normals[origIdx]);
                groups.push_back(
                    WeldGroup{unitT, unitT * cornerAngle, cornerAngle, handedness, newIdx});
                outIndices.push_back(newIdx);
            } else {
                matched->sumTangent = matched->sumTangent + unitT * cornerAngle;
                matched->weightSum += cornerAngle;
                outIndices.push_back(matched->outVertex);
            }
        }
    }

    if (validTriangleCount == 0u || outIndices.empty()) {
        return std::unexpected(
            AssetError{AssetStage::Geometry, source, "mesh has no drawable triangles"});
    }
    if (outIndices.size() > maxElements) {
        return std::unexpected(
            AssetError{
                AssetStage::Geometry, source, "rebuilt tangent index buffer exceeded capacity"});
    }

    std::vector<std::array<float, 4>> outTangents(outVertices.size(), {1.F, 0.F, 0.F, 1.F});
    for (const auto& groups : groupsByOrigVertex) {
        for (const auto& g : groups) {
            const Vec3 n = fromArray(outNormals[g.outVertex]);
            const Vec3 ortho = g.sumTangent - n * dot(n, g.sumTangent);
            const double len = length(ortho);
            if (!std::isfinite(len) || len <= 1e-10) {
                return std::unexpected(
                    AssetError{
                        AssetStage::Geometry,
                        source,
                        "accumulated vertex tangent collapsed to zero length"});
            }
            outTangents[g.outVertex] = {
                static_cast<float>(ortho.x / len),
                static_cast<float>(ortho.y / len),
                static_cast<float>(ortho.z / len),
                g.handedness};
        }
    }

    mesh.vertices = std::move(outVertices);
    mesh.normals = std::move(outNormals);
    mesh.indices = std::move(outIndices);
    mesh.tangents = std::move(outTangents);
    return {};
}

} // namespace ar::assets::detail
