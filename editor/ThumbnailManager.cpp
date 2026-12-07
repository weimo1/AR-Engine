#include "runtime/PresentationTypes.h"
#include "editor/ThumbnailManager.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <limits>
#include <nlohmann/json.hpp>
#include <set>
#include <utility>

#include <glm/ext/matrix_clip_space.hpp>
#include <glm/ext/matrix_transform.hpp>
#include <glm/glm.hpp>
#include <stb_image.h>

#include "assets/StaticAssetCache.h"

namespace ar::app {
namespace {

std::string keyOf(const std::filesystem::path& rel) {
    const auto u8 = rel.generic_u8string();
    return std::string(u8.begin(), u8.end());
}

std::uint8_t linearToSrgbByte(float v) noexcept {
    const float c = std::clamp(std::isfinite(v) ? v : 0.F, 0.F, 1.F);
    const float s = (c <= 0.0031308F) ? (c * 12.92F) : (1.055F * std::pow(c, 1.F / 2.4F) - 0.055F);
    return static_cast<std::uint8_t>(std::clamp(std::lround(s * 255.F), 0L, 255L));
}

float srgbByteToLinear(std::uint8_t b) noexcept {
    const float s = static_cast<float>(b) / 255.F;
    return (s <= 0.04045F) ? (s / 12.92F) : std::pow((s + 0.055F) / 1.055F, 2.4F);
}

glm::vec3 acesFilmic(const glm::vec3& x) noexcept {
    constexpr float a = 2.51F;
    constexpr float b = 0.03F;
    constexpr float c = 2.43F;
    constexpr float d = 0.59F;
    constexpr float e = 0.14F;
    const glm::vec3 clamped = glm::max(x, glm::vec3(0.F));
    return glm::clamp((clamped * (a * clamped + b)) / (clamped * (c * clamped + d) + e), 0.F, 1.F);
}

std::expected<std::vector<std::uint8_t>, std::string>
readFileBytes(const std::filesystem::path& path, std::size_t maxBytes) {
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec || size == 0u || size > maxBytes) {
        return std::unexpected("file missing, empty, or exceeds thumbnail size limit");
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return std::unexpected("failed to open asset file for thumbnail");
    }
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
    if (!in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size))) {
        return std::unexpected("failed to read asset file bytes");
    }
    return bytes;
}

std::expected<runtime::OverlayTextureDesc, std::string>
generateTextureThumb(const std::filesystem::path& fullPath, std::uint32_t sizePx) {
    auto bytes = readFileBytes(fullPath, 64u * 1024u * 1024u);
    if (!bytes) {
        return std::unexpected(bytes.error());
    }
    int srcW = 0;
    int srcH = 0;
    int comp = 0;
    stbi_uc* pixels = stbi_load_from_memory(
        bytes->data(), static_cast<int>(bytes->size()), &srcW, &srcH, &comp, 4);
    if (pixels == nullptr || srcW <= 0 || srcH <= 0) {
        if (pixels != nullptr) {
            stbi_image_free(pixels);
        }
        return std::unexpected("failed to decode texture image");
    }

    runtime::OverlayTextureDesc out{};
    out.width = sizePx;
    out.height = sizePx;
    out.srgb = true;
    out.rgba.resize(static_cast<std::size_t>(sizePx) * sizePx * 4u);

    const float aspect = static_cast<float>(srcW) / static_cast<float>(srcH);
    float drawW = static_cast<float>(sizePx);
    float drawH = static_cast<float>(sizePx);
    if (aspect > 1.F) {
        drawH = drawW / aspect;
    } else {
        drawW = drawH * aspect;
    }
    const float offX = (static_cast<float>(sizePx) - drawW) * 0.5F;
    const float offY = (static_cast<float>(sizePx) - drawH) * 0.5F;

    for (std::uint32_t y = 0u; y < sizePx; ++y) {
        for (std::uint32_t x = 0u; x < sizePx; ++x) {
            const bool checker = (((x / 8u) + (y / 8u)) & 1u) == 0u;
            const float bg = checker ? 0.22F : 0.14F;
            float r = bg;
            float g = bg;
            float b = bg;

            const float fx = (static_cast<float>(x) + 0.5F - offX) / drawW;
            const float fy = (static_cast<float>(y) + 0.5F - offY) / drawH;
            if (fx >= 0.F && fx <= 1.F && fy >= 0.F && fy <= 1.F) {
                const float sx = std::clamp(
                    fx * static_cast<float>(srcW) - 0.5F, 0.F, static_cast<float>(srcW - 1));
                const float sy = std::clamp(
                    fy * static_cast<float>(srcH) - 0.5F, 0.F, static_cast<float>(srcH - 1));
                const int x0 = static_cast<int>(sx);
                const int y0 = static_cast<int>(sy);
                const int x1 = std::min(x0 + 1, srcW - 1);
                const int y1 = std::min(y0 + 1, srcH - 1);
                const float tx = sx - static_cast<float>(x0);
                const float ty = sy - static_cast<float>(y0);

                const auto fetch = [&](int px, int py) {
                    const std::size_t idx =
                        (static_cast<std::size_t>(py) * static_cast<std::size_t>(srcW) +
                         static_cast<std::size_t>(px)) *
                        4u;
                    return glm::vec4(
                        static_cast<float>(pixels[idx + 0u]) / 255.F,
                        static_cast<float>(pixels[idx + 1u]) / 255.F,
                        static_cast<float>(pixels[idx + 2u]) / 255.F,
                        static_cast<float>(pixels[idx + 3u]) / 255.F);
                };
                const glm::vec4 c00 = fetch(x0, y0);
                const glm::vec4 c10 = fetch(x1, y0);
                const glm::vec4 c01 = fetch(x0, y1);
                const glm::vec4 c11 = fetch(x1, y1);
                const glm::vec4 sample =
                    glm::mix(glm::mix(c00, c10, tx), glm::mix(c01, c11, tx), ty);
                const float alpha = std::clamp(sample.a, 0.F, 1.F);
                r = sample.r * alpha + bg * (1.F - alpha);
                g = sample.g * alpha + bg * (1.F - alpha);
                b = sample.b * alpha + bg * (1.F - alpha);
            }
            const std::size_t dst =
                (static_cast<std::size_t>(y) * sizePx + static_cast<std::size_t>(x)) * 4u;
            out.rgba[dst + 0u] =
                static_cast<std::uint8_t>(std::clamp(std::lround(r * 255.F), 0L, 255L));
            out.rgba[dst + 1u] =
                static_cast<std::uint8_t>(std::clamp(std::lround(g * 255.F), 0L, 255L));
            out.rgba[dst + 2u] =
                static_cast<std::uint8_t>(std::clamp(std::lround(b * 255.F), 0L, 255L));
            out.rgba[dst + 3u] = 255u;
        }
    }
    stbi_image_free(pixels);
    return out;
}

std::expected<runtime::OverlayTextureDesc, std::string>
generateHdrThumb(const std::filesystem::path& fullPath, std::uint32_t sizePx) {
    auto bytes = readFileBytes(fullPath, 128u * 1024u * 1024u);
    if (!bytes) {
        return std::unexpected(bytes.error());
    }
    int srcW = 0;
    int srcH = 0;
    int comp = 0;
    float* hdr = stbi_loadf_from_memory(
        bytes->data(), static_cast<int>(bytes->size()), &srcW, &srcH, &comp, 3);
    if (hdr == nullptr || srcW <= 0 || srcH <= 0) {
        if (hdr != nullptr) {
            stbi_image_free(hdr);
        }
        return std::unexpected("failed to decode HDR environment image");
    }

    runtime::OverlayTextureDesc out{};
    out.width = sizePx;
    out.height = sizePx;
    out.srgb = true;
    out.rgba.resize(static_cast<std::size_t>(sizePx) * sizePx * 4u);

    for (std::uint32_t y = 0u; y < sizePx; ++y) {
        const float v = (static_cast<float>(y) + 0.5F) / static_cast<float>(sizePx);
        const int sy = std::clamp(static_cast<int>(v * static_cast<float>(srcH)), 0, srcH - 1);
        for (std::uint32_t x = 0u; x < sizePx; ++x) {
            const float u = (static_cast<float>(x) + 0.5F) / static_cast<float>(sizePx);
            const int sx = std::clamp(static_cast<int>(u * static_cast<float>(srcW)), 0, srcW - 1);
            const std::size_t srcIdx =
                (static_cast<std::size_t>(sy) * static_cast<std::size_t>(srcW) +
                 static_cast<std::size_t>(sx)) *
                3u;
            const glm::vec3 lin(hdr[srcIdx + 0u], hdr[srcIdx + 1u], hdr[srcIdx + 2u]);
            const glm::vec3 mapped = acesFilmic(lin);
            const std::size_t dst =
                (static_cast<std::size_t>(y) * sizePx + static_cast<std::size_t>(x)) * 4u;
            out.rgba[dst + 0u] = linearToSrgbByte(mapped.r);
            out.rgba[dst + 1u] = linearToSrgbByte(mapped.g);
            out.rgba[dst + 2u] = linearToSrgbByte(mapped.b);
            out.rgba[dst + 3u] = 255u;
        }
    }
    stbi_image_free(hdr);
    return out;
}

std::expected<runtime::OverlayTextureDesc, std::string> generateMeshThumb(
    const std::filesystem::path& assetRoot,
    const std::filesystem::path& relativePath,
    std::uint32_t sizePx) {
    assets::StaticAssetCache cache(assetRoot, assets::StaticMaterialMode::Opaque);
    auto loaded = cache.load(relativePath);
    if (!loaded || !(*loaded) || (*loaded)->vertices.empty() || (*loaded)->indices.size() < 3u) {
        return std::unexpected(loaded ? "mesh has no drawable geometry" : loaded.error().message);
    }
    const auto& mesh = **loaded;

    glm::vec3 bMin(std::numeric_limits<float>::infinity());
    glm::vec3 bMax(-std::numeric_limits<float>::infinity());
    for (const auto& v : mesh.vertices) {
        bMin = glm::min(bMin, glm::vec3(v.position[0], v.position[1], v.position[2]));
        bMax = glm::max(bMax, glm::vec3(v.position[0], v.position[1], v.position[2]));
    }
    const glm::vec3 center = (bMin + bMax) * 0.5F;
    const float radius = std::max(glm::length(bMax - bMin) * 0.5F, 1e-3F);

    constexpr float kFovY = 0.65F;
    const float dist = (radius / std::sin(kFovY * 0.5F)) * 1.18F;
    const glm::vec3 camDir = glm::normalize(glm::vec3(0.68F, 0.48F, 0.78F));
    const glm::vec3 camPos = center + camDir * dist;
    const glm::mat4 view = glm::lookAt(camPos, center, glm::vec3(0.F, 1.F, 0.F));
    const glm::mat4 proj = glm::perspectiveRH_ZO(
        kFovY, 1.F, std::max(0.01F, dist - radius * 2.5F), dist + radius * 3.F);
    const glm::mat4 vp = proj * view;

    runtime::OverlayTextureDesc out{};
    out.width = sizePx;
    out.height = sizePx;
    out.srgb = true;
    out.rgba.resize(static_cast<std::size_t>(sizePx) * sizePx * 4u);
    std::vector<float> depth(static_cast<std::size_t>(sizePx) * sizePx, 1.F);

    // Studio gradient background.
    for (std::uint32_t y = 0u; y < sizePx; ++y) {
        const float t = static_cast<float>(y) / static_cast<float>(std::max(1u, sizePx - 1u));
        const glm::vec3 bg =
            glm::mix(glm::vec3(0.14F, 0.16F, 0.21F), glm::vec3(0.06F, 0.07F, 0.09F), t);
        const std::uint8_t r = linearToSrgbByte(bg.r);
        const std::uint8_t g = linearToSrgbByte(bg.g);
        const std::uint8_t b = linearToSrgbByte(bg.b);
        for (std::uint32_t x = 0u; x < sizePx; ++x) {
            const std::size_t dst = (static_cast<std::size_t>(y) * sizePx + x) * 4u;
            out.rgba[dst + 0u] = r;
            out.rgba[dst + 1u] = g;
            out.rgba[dst + 2u] = b;
            out.rgba[dst + 3u] = 255u;
        }
    }

    const auto& mat = mesh.material;
    const glm::vec3 baseFactor(
        mat.baseColorFactor[0], mat.baseColorFactor[1], mat.baseColorFactor[2]);
    const float metallic = std::clamp(mat.metallicFactor, 0.F, 1.F);
    const float roughness = std::clamp(mat.roughnessFactor, 0.04F, 1.F);
    const glm::vec3 emissive(mat.emissiveFactor[0], mat.emissiveFactor[1], mat.emissiveFactor[2]);
    const glm::vec3 keyLightDir = glm::normalize(glm::vec3(0.55F, 0.78F, 0.45F));
    const glm::vec3 fillLightDir = glm::normalize(glm::vec3(-0.65F, 0.25F, -0.55F));

    const auto sampleBaseTex = [&](float u, float v) -> glm::vec3 {
        if (mesh.width == 0u || mesh.height == 0u || mesh.rgba.empty()) {
            return glm::vec3(1.F);
        }
        const float wu = u - std::floor(u);
        const float wv = v - std::floor(v);
        const std::uint32_t tx = std::min(
            mesh.width - 1u, static_cast<std::uint32_t>(wu * static_cast<float>(mesh.width)));
        const std::uint32_t ty = std::min(
            mesh.height - 1u, static_cast<std::uint32_t>(wv * static_cast<float>(mesh.height)));
        const std::size_t idx =
            (static_cast<std::size_t>(ty) * mesh.width + static_cast<std::size_t>(tx)) * 4u;
        return glm::vec3(
            srgbByteToLinear(mesh.rgba[idx + 0u]),
            srgbByteToLinear(mesh.rgba[idx + 1u]),
            srgbByteToLinear(mesh.rgba[idx + 2u]));
    };

    const bool hasNormals = mesh.normals.size() == mesh.vertices.size();
    const float wF = static_cast<float>(sizePx);
    const float hF = static_cast<float>(sizePx);

    const std::size_t triCount = mesh.indices.size() / 3u;
    for (std::size_t tri = 0u; tri < triCount; ++tri) {
        const std::uint32_t i0 = mesh.indices[tri * 3u + 0u];
        const std::uint32_t i1 = mesh.indices[tri * 3u + 1u];
        const std::uint32_t i2 = mesh.indices[tri * 3u + 2u];
        if (i0 >= mesh.vertices.size() || i1 >= mesh.vertices.size() ||
            i2 >= mesh.vertices.size()) {
            continue;
        }
        const glm::vec3 p0(
            mesh.vertices[i0].position[0],
            mesh.vertices[i0].position[1],
            mesh.vertices[i0].position[2]);
        const glm::vec3 p1(
            mesh.vertices[i1].position[0],
            mesh.vertices[i1].position[1],
            mesh.vertices[i1].position[2]);
        const glm::vec3 p2(
            mesh.vertices[i2].position[0],
            mesh.vertices[i2].position[1],
            mesh.vertices[i2].position[2]);

        const glm::vec4 c0 = vp * glm::vec4(p0, 1.F);
        const glm::vec4 c1 = vp * glm::vec4(p1, 1.F);
        const glm::vec4 c2 = vp * glm::vec4(p2, 1.F);
        if (c0.w <= 1e-5F || c1.w <= 1e-5F || c2.w <= 1e-5F) {
            continue;
        }
        const glm::vec3 ndc0 = glm::vec3(c0) / c0.w;
        const glm::vec3 ndc1 = glm::vec3(c1) / c1.w;
        const glm::vec3 ndc2 = glm::vec3(c2) / c2.w;

        const glm::vec2 s0((ndc0.x * 0.5F + 0.5F) * wF, (0.5F - ndc0.y * 0.5F) * hF);
        const glm::vec2 s1((ndc1.x * 0.5F + 0.5F) * wF, (0.5F - ndc1.y * 0.5F) * hF);
        const glm::vec2 s2((ndc2.x * 0.5F + 0.5F) * wF, (0.5F - ndc2.y * 0.5F) * hF);

        const float area = (s1.x - s0.x) * (s2.y - s0.y) - (s1.y - s0.y) * (s2.x - s0.x);
        if (std::abs(area) <= 1e-4F) {
            continue;
        }
        if (!mat.doubleSided && area > 0.F) {
            continue;
        }

        const int minX = std::max(0, static_cast<int>(std::floor(std::min({s0.x, s1.x, s2.x}))));
        const int maxX = std::min(
            static_cast<int>(sizePx) - 1,
            static_cast<int>(std::ceil(std::max({s0.x, s1.x, s2.x}))));
        const int minY = std::max(0, static_cast<int>(std::floor(std::min({s0.y, s1.y, s2.y}))));
        const int maxY = std::min(
            static_cast<int>(sizePx) - 1,
            static_cast<int>(std::ceil(std::max({s0.y, s1.y, s2.y}))));

        const glm::vec3 faceN = glm::normalize(glm::cross(p1 - p0, p2 - p0));
        const glm::vec3 n0 =
            hasNormals ? glm::vec3(mesh.normals[i0][0], mesh.normals[i0][1], mesh.normals[i0][2])
                       : faceN;
        const glm::vec3 n1 =
            hasNormals ? glm::vec3(mesh.normals[i1][0], mesh.normals[i1][1], mesh.normals[i1][2])
                       : faceN;
        const glm::vec3 n2 =
            hasNormals ? glm::vec3(mesh.normals[i2][0], mesh.normals[i2][1], mesh.normals[i2][2])
                       : faceN;
        const glm::vec2 uv0(mesh.vertices[i0].uv[0], mesh.vertices[i0].uv[1]);
        const glm::vec2 uv1(mesh.vertices[i1].uv[0], mesh.vertices[i1].uv[1]);
        const glm::vec2 uv2(mesh.vertices[i2].uv[0], mesh.vertices[i2].uv[1]);

        const float invArea = 1.F / area;
        for (int py = minY; py <= maxY; ++py) {
            for (int px = minX; px <= maxX; ++px) {
                const glm::vec2 sp(static_cast<float>(px) + 0.5F, static_cast<float>(py) + 0.5F);
                const float w0 =
                    ((s1.x - sp.x) * (s2.y - sp.y) - (s1.y - sp.y) * (s2.x - sp.x)) * invArea;
                const float w1 =
                    ((s2.x - sp.x) * (s0.y - sp.y) - (s2.y - sp.y) * (s0.x - sp.x)) * invArea;
                const float w2 = 1.F - w0 - w1;
                if (w0 < 0.F || w1 < 0.F || w2 < 0.F) {
                    continue;
                }
                const float z = w0 * ndc0.z + w1 * ndc1.z + w2 * ndc2.z;
                const std::size_t pidx =
                    static_cast<std::size_t>(py) * sizePx + static_cast<std::size_t>(px);
                if (z < 0.F || z >= depth[pidx]) {
                    continue;
                }
                depth[pidx] = z;

                const glm::vec3 worldPos = w0 * p0 + w1 * p1 + w2 * p2;
                glm::vec3 N = w0 * n0 + w1 * n1 + w2 * n2;
                const float nLen = glm::length(N);
                N = (nLen > 1e-5F) ? (N / nLen) : faceN;
                const glm::vec3 V = glm::normalize(camPos - worldPos);
                if (glm::dot(N, V) < 0.F) {
                    N = -N;
                }
                const glm::vec2 uv = w0 * uv0 + w1 * uv1 + w2 * uv2;
                const glm::vec3 albedo = baseFactor * sampleBaseTex(uv.x, uv.y);

                const glm::vec3 diffuseCol = albedo * (1.F - metallic);
                const glm::vec3 f0 = glm::mix(glm::vec3(0.04F), albedo, metallic);
                const float shininess = std::clamp(
                    2.F / (roughness * roughness * roughness * roughness) - 2.F, 4.F, 256.F);

                const auto evalLight = [&](const glm::vec3& L, const glm::vec3& radiance) {
                    const float ndl = std::max(glm::dot(N, L), 0.F);
                    if (ndl <= 0.F) {
                        return glm::vec3(0.F);
                    }
                    const glm::vec3 H = glm::normalize(L + V);
                    const float ndh = std::max(glm::dot(N, H), 0.F);
                    const float specNorm = (shininess + 8.F) / (8.F * 3.14159265F);
                    const glm::vec3 spec = f0 * (specNorm * std::pow(ndh, shininess));
                    return (diffuseCol / 3.14159265F + spec) * radiance * ndl;
                };

                const float hemi = N.y * 0.5F + 0.5F;
                const glm::vec3 envDiff =
                    glm::mix(glm::vec3(0.10F, 0.11F, 0.13F), glm::vec3(0.32F, 0.36F, 0.44F), hemi);
                const glm::vec3 envSpec =
                    glm::mix(glm::vec3(0.18F), glm::vec3(0.55F, 0.62F, 0.72F), hemi) *
                    (1.F - roughness * 0.75F);
                glm::vec3 color = diffuseCol * envDiff + f0 * envSpec * (0.35F + 0.65F * metallic);
                color += evalLight(keyLightDir, glm::vec3(2.8F, 2.7F, 2.5F));
                color += evalLight(fillLightDir, glm::vec3(0.85F, 0.95F, 1.15F));
                color += emissive;

                const glm::vec3 mapped = acesFilmic(color);
                const std::size_t dst = pidx * 4u;
                out.rgba[dst + 0u] = linearToSrgbByte(mapped.r);
                out.rgba[dst + 1u] = linearToSrgbByte(mapped.g);
                out.rgba[dst + 2u] = linearToSrgbByte(mapped.b);
                out.rgba[dst + 3u] = 255u;
            }
        }
    }
    return out;
}

} // namespace

std::uint64_t computeAssetContentFingerprint(
    const std::filesystem::path& assetRoot,
    const std::filesystem::path& relativePath,
    AssetEntryKind kind,
    std::int64_t mtimeTicks,
    std::uint64_t fileSize) {
    auto mix = [](std::uint64_t h, std::uint64_t v) noexcept -> std::uint64_t {
        h ^= v;
        h *= 1099511628211ull;
        return h;
    };
    std::uint64_t hash = 14695981039346656037ull;
    hash = mix(hash, static_cast<std::uint64_t>(kind));
    hash = mix(hash, static_cast<std::uint64_t>(mtimeTicks));
    hash = mix(hash, fileSize);

    if (kind == AssetEntryKind::Mesh && !assetRoot.empty() && !relativePath.empty()) {
        std::string ext = keyOf(relativePath.extension());
        std::ranges::transform(
            ext, ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (ext == ".gltf") {
            const std::filesystem::path fullPath = assetRoot / relativePath;
            std::ifstream in(fullPath, std::ios::binary);
            if (in) {
                const auto doc = nlohmann::json::parse(in, nullptr, false);
                if (!doc.is_discarded() && doc.is_object()) {
                    std::set<std::string> uris;
                    const auto collect = [&](const char* field) {
                        const auto it = doc.find(field);
                        if (it == doc.end() || !it->is_array()) {
                            return;
                        }
                        for (const auto& elem : *it) {
                            if (!elem.is_object()) {
                                continue;
                            }
                            const auto u = elem.find("uri");
                            if (u != elem.end() && u->is_string()) {
                                const std::string s = u->get<std::string>();
                                if (!s.empty() && s.rfind("data:", 0u) != 0u) {
                                    uris.insert(s);
                                }
                            }
                        }
                    };
                    collect("buffers");
                    collect("images");

                    const std::filesystem::path baseDir = fullPath.parent_path();
                    for (const auto& uri : uris) {
                        const std::filesystem::path relUri(std::u8string(uri.begin(), uri.end()));
                        if (relUri.is_absolute()) {
                            continue;
                        }
                        const auto depPath = (baseDir / relUri).lexically_normal();
                        std::error_code ec;
                        const auto depTime = std::filesystem::last_write_time(depPath, ec);
                        const std::int64_t depTicks = ec ? -1 : depTime.time_since_epoch().count();
                        ec.clear();
                        const std::uint64_t depSize = std::filesystem::file_size(depPath, ec);
                        hash = mix(hash, static_cast<std::uint64_t>(depTicks));
                        hash = mix(hash, ec ? 0ull : depSize);
                    }
                }
            }
        }
    }
    return hash == 0ull ? 1ull : hash;
}

std::expected<runtime::OverlayTextureDesc, std::string> generateAssetThumbnailPixels(
    const std::filesystem::path& assetRoot,
    const std::filesystem::path& relativePath,
    AssetEntryKind kind,
    std::uint32_t sizePx) {
    if (assetRoot.empty() || relativePath.empty() || sizePx < 16u || sizePx > 512u) {
        return std::unexpected("invalid thumbnail generation parameters");
    }
    const std::filesystem::path fullPath = assetRoot / relativePath;
    switch (kind) {
    case AssetEntryKind::Texture:
        return generateTextureThumb(fullPath, sizePx);
    case AssetEntryKind::Hdr:
        return generateHdrThumb(fullPath, sizePx);
    case AssetEntryKind::Mesh:
        return generateMeshThumb(assetRoot, relativePath, sizePx);
    case AssetEntryKind::Folder:
        return std::unexpected("folders do not generate bitmap thumbnails");
    }
    return std::unexpected("unsupported asset kind");
}

ThumbnailManager::ThumbnailManager(
    std::size_t maxCached, std::size_t perFrameBudget, bool asyncWorker)
    : m_maxCached(std::max<std::size_t>(1u, maxCached)),
      m_perFrameBudget(std::max<std::size_t>(1u, perFrameBudget)), m_asyncWorker(asyncWorker) {}

ThumbnailManager::~ThumbnailManager() {
    stopWorker();
}

void ThumbnailManager::startWorkerIfNeeded() {
    if (!m_asyncWorker) {
        return;
    }
    std::lock_guard lock(m_workerMutex);
    if (m_workerRunning) {
        return;
    }
    m_workerStop = false;
    m_workerRunning = true;
    m_workerThread = std::thread([this]() { workerLoop(); });
}

void ThumbnailManager::stopWorker() {
    {
        std::lock_guard lock(m_workerMutex);
        if (!m_workerRunning) {
            m_workerQueue.clear();
            m_completedQueue.clear();
            return;
        }
        m_workerStop = true;
        m_workerQueue.clear();
    }
    m_workerCv.notify_all();
    if (m_workerThread.joinable()) {
        m_workerThread.join();
    }
    std::lock_guard lock(m_workerMutex);
    m_workerRunning = false;
    m_workerBusy = false;
    m_completedQueue.clear();
}

void ThumbnailManager::workerLoop() {
    for (;;) {
        JobRequest job{};
        {
            std::unique_lock lock(m_workerMutex);
            m_workerCv.wait(lock, [this]() { return m_workerStop || !m_workerQueue.empty(); });
            if (m_workerStop) {
                break;
            }
            job = std::move(m_workerQueue.front());
            m_workerQueue.erase(m_workerQueue.begin());
            m_workerBusy = true;
        }

        auto pixels = generateAssetThumbnailPixels(job.assetRoot, job.relativePath, job.kind, 128u);

        {
            std::lock_guard lock(m_workerMutex);
            m_workerBusy = false;
            if (!m_workerStop) {
                m_completedQueue.push_back(
                    JobResult{
                        job.generation,
                        std::move(job.key),
                        job.contentFingerprint,
                        std::move(pixels)});
            }
            if (m_workerQueue.empty()) {
                m_idleCv.notify_all();
            }
        }
    }
}

void ThumbnailManager::waitForBackgroundJobs() {
    std::unique_lock lock(m_workerMutex);
    if (!m_workerRunning) {
        return;
    }
    m_idleCv.wait(
        lock, [this]() { return m_workerStop || (m_workerQueue.empty() && !m_workerBusy); });
}

void ThumbnailManager::setAssetRoot(
    const std::filesystem::path& assetRoot, const UnregisterFn& unregisterFn) {
    if (m_assetRoot == assetRoot) {
        return;
    }
    invalidateAll(unregisterFn);
    m_assetRoot = assetRoot;
}

void ThumbnailManager::invalidateAll(const UnregisterFn& unregisterFn) {
    ++m_generation;
    {
        std::lock_guard lock(m_workerMutex);
        m_workerQueue.clear();
        m_completedQueue.clear();
    }
    if (unregisterFn) {
        for (auto& [k, entry] : m_entries) {
            (void)k;
            if (entry.texture.valid()) {
                static_cast<void>(unregisterFn(entry.texture));
                entry.texture = {};
            }
        }
    }
    m_entries.clear();
    m_pendingQueue.clear();
}

void ThumbnailManager::shutdown(const UnregisterFn& unregisterFn) {
    stopWorker();
    invalidateAll(unregisterFn);
    m_assetRoot.clear();
}

ThumbnailView ThumbnailManager::requestVisible(
    const std::filesystem::path& relativePath,
    AssetEntryKind kind,
    std::int64_t mtimeTicks,
    std::uint64_t fileSize,
    std::uint64_t contentFingerprint) {
    if (kind == AssetEntryKind::Folder || m_assetRoot.empty()) {
        return ThumbnailView{};
    }
    const std::uint64_t effectiveFp =
        (contentFingerprint != 0u)
            ? contentFingerprint
            : (static_cast<std::uint64_t>(mtimeTicks) ^ (fileSize * 1099511628211ull) ^ 1ull);
    const std::string key = keyOf(relativePath);
    auto it = m_entries.find(key);
    if (it == m_entries.end()) {
        Entry entry{};
        entry.relativePath = relativePath;
        entry.kind = kind;
        entry.mtimeTicks = mtimeTicks;
        entry.fileSize = fileSize;
        entry.contentFingerprint = effectiveFp;
        entry.state = ThumbnailState::Pending;
        entry.lastUsedFrame = m_frameCounter;
        m_entries.emplace(key, std::move(entry));
        m_pendingQueue.push_back(key);
        return ThumbnailView{ThumbnailState::Pending, {}, {}};
    }
    auto& entry = it->second;
    entry.lastUsedFrame = m_frameCounter;
    const bool contentChanged =
        (entry.mtimeTicks != mtimeTicks || entry.fileSize != fileSize ||
         entry.contentFingerprint != effectiveFp);
    if (contentChanged || entry.state == ThumbnailState::Unloaded) {
        entry.mtimeTicks = mtimeTicks;
        entry.fileSize = fileSize;
        entry.contentFingerprint = effectiveFp;
        entry.errorMessage.clear();
        if (entry.state != ThumbnailState::Pending) {
            entry.state = ThumbnailState::Pending;
            entry.inFlight = false;
            m_pendingQueue.push_back(key);
        }
    }
    return ThumbnailView{entry.state, entry.texture, entry.errorMessage};
}

bool ThumbnailManager::evictIfNeeded(
    const UnregisterFn& unregisterFn, const std::string& protectedKey) {
    std::size_t liveTextures = 0u;
    for (const auto& [k, e] : m_entries) {
        (void)k;
        if (e.texture.valid()) {
            ++liveTextures;
        }
    }
    while (liveTextures >= m_maxCached) {
        auto victim = m_entries.end();
        for (auto it = m_entries.begin(); it != m_entries.end(); ++it) {
            if (!it->second.texture.valid() || it->first == protectedKey) {
                continue;
            }
            // Protect items visible in the current frame from same-frame thrashing when visible
            // item count temporarily exceeds cache capacity.
            if (it->second.lastUsedFrame + 1u >= m_frameCounter) {
                continue;
            }
            if (victim == m_entries.end() ||
                it->second.lastUsedFrame < victim->second.lastUsedFrame) {
                victim = it;
            }
        }
        if (victim == m_entries.end()) {
            return false;
        }
        if (unregisterFn) {
            static_cast<void>(unregisterFn(victim->second.texture));
        }
        victim->second.texture = {};
        victim->second.state = ThumbnailState::Unloaded;
        --liveTextures;
        ++m_evictedCount;
    }
    return true;
}

std::size_t ThumbnailManager::pump(const RegisterFn& registerFn, const UnregisterFn& unregisterFn) {
    ++m_frameCounter;
    if (!registerFn) {
        return 0u;
    }

    auto commitPixels =
        [&](Entry& entry,
            const std::string& key,
            std::expected<runtime::OverlayTextureDesc, std::string>&& pixels) -> bool {
        if (!pixels) {
            entry.state = ThumbnailState::Failed;
            entry.errorMessage = pixels.error();
            return true;
        }
        if (entry.texture.valid() && unregisterFn) {
            static_cast<void>(unregisterFn(entry.texture));
            entry.texture = {};
        }
        if (!evictIfNeeded(unregisterFn, key)) {
            // All cached slots are actively visible in the current frame; defer without thrashing.
            entry.state = ThumbnailState::Unloaded;
            entry.inFlight = false;
            return false;
        }
        auto registered = registerFn(*pixels);
        if (!registered) {
            entry.state = ThumbnailState::Failed;
            entry.errorMessage = registered.error().message;
        } else {
            entry.texture = *registered;
            entry.state = ThumbnailState::Ready;
            entry.errorMessage.clear();
        }
        return true;
    };

    std::size_t uploaded = 0u;

    if (!m_asyncWorker) {
        if (m_pendingQueue.empty()) {
            return 0u;
        }
        std::ranges::stable_sort(m_pendingQueue, [&](const std::string& a, const std::string& b) {
            const auto ia = m_entries.find(a);
            const auto ib = m_entries.find(b);
            const std::uint64_t fa = (ia != m_entries.end()) ? ia->second.lastUsedFrame : 0u;
            const std::uint64_t fb = (ib != m_entries.end()) ? ib->second.lastUsedFrame : 0u;
            return fa > fb;
        });
        while (!m_pendingQueue.empty() && uploaded < m_perFrameBudget) {
            const std::string key = std::move(m_pendingQueue.front());
            m_pendingQueue.erase(m_pendingQueue.begin());
            auto it = m_entries.find(key);
            if (it == m_entries.end() || it->second.state != ThumbnailState::Pending) {
                continue;
            }
            auto pixels = generateAssetThumbnailPixels(
                m_assetRoot, it->second.relativePath, it->second.kind, 128u);
            if (commitPixels(it->second, key, std::move(pixels))) {
                ++uploaded;
            }
        }
        return uploaded;
    }

    // 1. Drain completed background results up to perFrameBudget.
    std::vector<JobResult> readyBatch;
    {
        std::lock_guard lock(m_workerMutex);
        while (!m_completedQueue.empty() && readyBatch.size() < m_perFrameBudget) {
            readyBatch.push_back(std::move(m_completedQueue.front()));
            m_completedQueue.erase(m_completedQueue.begin());
        }
    }
    for (auto& res : readyBatch) {
        if (res.generation != m_generation) {
            continue;
        }
        auto it = m_entries.find(res.key);
        if (it == m_entries.end()) {
            continue;
        }
        it->second.inFlight = false;
        if (it->second.contentFingerprint != res.contentFingerprint) {
            // Re-queue latest fingerprint so assets modified while a prior job was in flight never
            // stall permanently in Pending.
            if (it->second.state == ThumbnailState::Pending &&
                std::ranges::find(m_pendingQueue, res.key) == m_pendingQueue.end()) {
                m_pendingQueue.push_back(res.key);
            }
            continue;
        }
        if (commitPixels(it->second, res.key, std::move(res.pixels))) {
            ++uploaded;
        }
    }

    // 2. Dispatch highest-priority pending items to the background worker (bounded queue).
    if (!m_pendingQueue.empty()) {
        startWorkerIfNeeded();
        std::ranges::stable_sort(m_pendingQueue, [&](const std::string& a, const std::string& b) {
            const auto ia = m_entries.find(a);
            const auto ib = m_entries.find(b);
            const std::uint64_t fa = (ia != m_entries.end()) ? ia->second.lastUsedFrame : 0u;
            const std::uint64_t fb = (ib != m_entries.end()) ? ib->second.lastUsedFrame : 0u;
            return fa > fb;
        });

        constexpr std::size_t kMaxInFlight = 8u;
        std::size_t queuedInWorker = 0u;
        {
            std::lock_guard lock(m_workerMutex);
            queuedInWorker = m_workerQueue.size() + (m_workerBusy ? 1u : 0u);
        }

        bool dispatchedAny = false;
        while (!m_pendingQueue.empty() && queuedInWorker < kMaxInFlight) {
            const std::string key = std::move(m_pendingQueue.front());
            m_pendingQueue.erase(m_pendingQueue.begin());
            auto it = m_entries.find(key);
            if (it == m_entries.end() || it->second.state != ThumbnailState::Pending ||
                it->second.inFlight) {
                continue;
            }
            it->second.inFlight = true;
            {
                std::lock_guard lock(m_workerMutex);
                m_workerQueue.push_back(
                    JobRequest{
                        m_generation,
                        key,
                        m_assetRoot,
                        it->second.relativePath,
                        it->second.kind,
                        it->second.contentFingerprint});
            }
            ++queuedInWorker;
            dispatchedAny = true;
        }
        if (dispatchedAny) {
            m_workerCv.notify_one();
        }
    }
    return uploaded;
}

ThumbnailStats ThumbnailManager::stats() const noexcept {
    ThumbnailStats s{};
    s.cachedCount = m_entries.size();
    s.pendingCount = m_pendingQueue.size();
    s.evictedCount = m_evictedCount;
    for (const auto& [k, e] : m_entries) {
        (void)k;
        if (e.state == ThumbnailState::Ready) {
            ++s.readyCount;
        } else if (e.state == ThumbnailState::Failed) {
            ++s.failedCount;
        }
    }
    return s;
}

} // namespace ar::app
