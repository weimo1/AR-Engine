#include "assets/EnvironmentAsset.h"
#include "assets/StaticAssetCache.h"
#include "render/scene/StaticSceneDrawData.h"

#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

namespace {
namespace fs = std::filesystem;

fs::path testOutputRoot() {
#ifdef _WIN32
    wchar_t output[4096]{};
    std::size_t length = 0;
    REQUIRE(_wgetenv_s(&length, output, std::size(output), L"AR_TEST_OUTPUT_ROOT") == 0);
    REQUIRE(length > 1);
    return fs::path(output);
#else
    const auto* output = std::getenv("AR_TEST_OUTPUT_ROOT");
    REQUIRE(output != nullptr);
    return fs::path(output);
#endif
}

struct TempDir {
    fs::path path;
    explicit TempDir(const char* prefix)
        : path(
              testOutputRoot() /
              (std::string(prefix) + "-" +
               std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))) {
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

std::array<std::uint8_t, 4> encodeRgbe(float r, float g, float b) {
    const float peak = std::max({r, g, b});
    if (peak < 1e-32F) {
        return {0u, 0u, 0u, 0u};
    }
    int exponent = 0;
    const float mantissa = std::frexp(peak, &exponent) * 256.F / peak;
    const auto clampByte = [](float v) -> std::uint8_t {
        return static_cast<std::uint8_t>(std::clamp(static_cast<int>(v), 0, 255));
    };
    return {
        clampByte(r * mantissa),
        clampByte(g * mantissa),
        clampByte(b * mantissa),
        static_cast<std::uint8_t>(std::clamp(exponent + 128, 0, 255))};
}

std::vector<std::byte> makeRadianceHdr(
    std::uint32_t width, std::uint32_t height, const std::vector<std::array<float, 3>>& pixels) {
    REQUIRE(pixels.size() == static_cast<std::size_t>(width) * height);
    std::string header = "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y " + std::to_string(height) +
                         " +X " + std::to_string(width) + "\n";
    std::vector<std::byte> out;
    out.reserve(header.size() + pixels.size() * 4u);
    for (char ch : header) {
        out.push_back(static_cast<std::byte>(ch));
    }
    for (const auto& rgb : pixels) {
        const auto rgbe = encodeRgbe(rgb[0], rgb[1], rgb[2]);
        for (std::uint8_t b : rgbe) {
            out.push_back(static_cast<std::byte>(b));
        }
    }
    return out;
}

void writeFileBytes(const fs::path& path, const void* data, std::size_t size) {
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
    REQUIRE(out.good());
}

void writeTextFile(const fs::path& path, std::string_view text) {
    writeFileBytes(path, text.data(), text.size());
}

// Minimal valid 1x1 RGBA PNG: (128, 128, 255, 255) -> flat tangent-space normal or neutral data.
constexpr std::array<std::uint8_t, 70> kFlatNormalPng{
    137, 80,  78,  71,  13, 10,  26,  10, 0,   0,   0,   13,  73,  72,  68,  82, 0, 0,
    0,   1,   0,   0,   0,  1,   8,   6,  0,   0,   0,   31,  21,  196, 137, 0,  0, 0,
    13,  73,  68,  65,  84, 120, 156, 99, 104, 104, 248, 255, 31,  0,   4,   49, 2, 0,
    114, 117, 179, 251, 0,  0,   0,   0,  73,  69,  78,  68,  174, 66,  96,  130};

// Valid 1x1 RGBA PNG from test_static_asset: (128, 64, 192, 160).
constexpr std::array<std::uint8_t, 70> kSampleDataPng{
    137, 80, 78,  71, 13, 10,  26,  10, 0,   0,   0,  13,  73,  72,  68,  82,  0, 0,
    0,   1,  0,   0,  0,  1,   8,   6,  0,   0,   0,  31,  21,  196, 137, 0,   0, 0,
    13,  73, 68,  65, 84, 120, 156, 99, 104, 112, 56, 176, 0,   0,   4,   229, 2, 33,
    24,  57, 169, 78, 0,  0,   0,   0,  73,  69,  78, 68,  174, 66,  96,  130};

} // namespace

TEST_CASE(
    "HDR decoder enforces header budgets, validates finite pixels, and supports controlled "
    "downscaling",
    "[assets-hdr-and-pbr-material]") {
    const TempDir temp("hdr-decode");

    SECTION("Valid Radiance HDR decodes linear HDR > 1 values and deterministic SHA-256 identity") {
        std::vector<std::array<float, 3>> pixels{
            {0.25F, 0.50F, 1.00F},
            {12.0F, 4.0F, 0.5F},
            {0.0F, 0.0F, 0.0F},
            {2.5F, 1.25F, 0.75F},
            {0.5F, 0.5F, 0.5F},
            {0.1F, 0.2F, 0.3F},
            {8.0F, 6.0F, 2.0F},
            {1.0F, 2.0F, 3.0F},
        };
        const auto hdrBytes = makeRadianceHdr(4u, 2u, pixels);
        const fs::path hdrFile = temp.path / "probe.hdr";
        writeFileBytes(hdrFile, hdrBytes.data(), hdrBytes.size());

        const auto fromMem = ar::assets::decodeHdrMemory(hdrBytes, "mem.hdr");
        const auto fromDisk = ar::assets::decodeHdrFile(hdrFile);
        REQUIRE(fromMem.has_value());
        REQUIRE(fromDisk.has_value());
        CHECK(fromMem->width == 4u);
        CHECK(fromMem->height == 2u);
        CHECK(fromMem->sourceWidth == 4u);
        CHECK(fromMem->sourceHeight == 2u);
        CHECK_FALSE(fromMem->downscaled);
        CHECK(fromMem->rgb.size() == 4u * 2u * 3u);
        CHECK(fromMem->contentIdentity.size() == 64u);
        CHECK(fromMem->contentIdentity == fromDisk->contentIdentity);
        // High-dynamic-range pixel (12.0, 4.0, 0.5) survives RGBE encode/decode accurately.
        CHECK(fromDisk->rgb[3] == Catch::Approx(12.0F).margin(0.15F));
        CHECK(fromDisk->rgb[4] == Catch::Approx(4.0F).margin(0.08F));
        CHECK(fromDisk->rgb[5] == Catch::Approx(0.5F).margin(0.05F));
    }

    SECTION(
        "Pre-decode budget, dimension limit, non-HDR, and missing file are explicitly rejected") {
        // Non-HDR PNG bytes passed to HDR decoder must fail.
        const auto nonHdr =
            ar::assets::decodeHdrMemory(std::as_bytes(std::span{kSampleDataPng}), "not_hdr.hdr");
        REQUIRE_FALSE(nonHdr.has_value());
        CHECK(nonHdr.error().message.find("not_hdr.hdr") != std::string::npos);

        // Missing file reports path.
        const auto missing = ar::assets::decodeHdrFile(temp.path / "missing_env.hdr");
        REQUIRE_FALSE(missing.has_value());
        CHECK(missing.error().message.find("missing_env.hdr") != std::string::npos);

        // Crafted header claiming 16384x8192 is rejected BEFORE allocating pixel memory.
        const std::string bombHeader =
            "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 8192 +X 16384\n\0\0\0\0";
        const auto bombBytes = std::as_bytes(std::span{bombHeader.data(), bombHeader.size()});
        const auto rejectedDim = ar::assets::decodeHdrMemory(bombBytes, "bomb.hdr");
        REQUIRE_FALSE(rejectedDim.has_value());
        CHECK(rejectedDim.error().message.find("16384x8192") != std::string::npos);

        // Tight decoded memory budget rejects valid 8x4 HDR before decode.
        std::vector<std::array<float, 3>> px(32u, {1.F, 1.F, 1.F});
        const auto hdrBytes = makeRadianceHdr(8u, 4u, px);
        ar::assets::HdrDecodeLimits tight{};
        tight.maxDecodedBytes = 128u; // 8 * 4 * 12 = 384 B > 128 B
        const auto rejectedBudget = ar::assets::decodeHdrMemory(hdrBytes, "tight.hdr", tight);
        REQUIRE_FALSE(rejectedBudget.has_value());
        CHECK(rejectedBudget.error().message.find("budget") != std::string::npos);
    }

    SECTION(
        "Post-decode pixel validator rejects NaN, Inf, negative values and clamps extreme peaks") {
        std::vector<float> badNan{1.F, std::numeric_limits<float>::quiet_NaN(), 0.5F};
        CHECK_FALSE(ar::assets::validateHdrPixels(badNan, 1u, 1u, "nan.hdr").has_value());

        std::vector<float> badInf{1.F, std::numeric_limits<float>::infinity(), 0.5F};
        CHECK_FALSE(ar::assets::validateHdrPixels(badInf, 1u, 1u, "inf.hdr").has_value());

        std::vector<float> badNeg{1.F, -0.01F, 0.5F};
        CHECK_FALSE(ar::assets::validateHdrPixels(badNeg, 1u, 1u, "neg.hdr").has_value());

        std::vector<float> extreme{-0.0F, 120000.F, 2.5F};
        REQUIRE(ar::assets::validateHdrPixels(extreme, 1u, 1u, "clamp.hdr", 65504.F).has_value());
        CHECK_FALSE(std::signbit(extreme[0]));
        CHECK(extreme[1] == Catch::Approx(65504.F));
        CHECK(extreme[2] == Catch::Approx(2.5F));
    }

    SECTION(
        "Explicit downscale reduces dimensions deterministically and preserves source metadata") {
        std::vector<std::array<float, 3>> px(8u * 4u, {2.0F, 1.0F, 0.5F});
        const auto hdrBytes = makeRadianceHdr(8u, 4u, px);
        ar::assets::HdrDecodeLimits limits{};
        limits.downscaleMaxWidth = 4u;
        limits.downscaleMaxHeight = 2u;
        const auto decoded = ar::assets::decodeHdrMemory(hdrBytes, "downscale.hdr", limits);
        REQUIRE(decoded.has_value());
        CHECK(decoded->downscaled);
        CHECK(decoded->sourceWidth == 8u);
        CHECK(decoded->sourceHeight == 4u);
        CHECK(decoded->width == 4u);
        CHECK(decoded->height == 2u);
        REQUIRE(decoded->rgb.size() == 4u * 2u * 3u);
        CHECK(decoded->rgb[0] == Catch::Approx(2.0F).margin(0.05F));
        CHECK(decoded->rgb[1] == Catch::Approx(1.0F).margin(0.05F));
        CHECK(decoded->rgb[2] == Catch::Approx(0.5F).margin(0.05F));
    }
}

TEST_CASE(
    "glTF PBR asset loader extracts extended maps, generates seam-split tangents, rejects bad "
    "inputs, and packs 48B/128B GPU structs",
    "[assets-hdr-and-pbr-material]") {
    const TempDir temp("pbr-assets");
    const fs::path root = temp.path / "assets";
    const fs::path models = root / "models";
    fs::create_directories(models);
    writeFileBytes(models / "data.png", kSampleDataPng.data(), kSampleDataPng.size());
    writeFileBytes(models / "normal.png", kFlatNormalPng.data(), kFlatNormalPng.size());

    // Helper writing a mesh bin with positions, UVs, normals, optional tangents, and uint16
    // indices.
    const auto writeMeshBin = [&](const fs::path& binPath,
                                  const std::vector<std::array<float, 3>>& pos,
                                  const std::vector<std::array<float, 2>>& uv,
                                  const std::vector<std::array<float, 3>>& nrm,
                                  const std::vector<std::array<float, 4>>& tan,
                                  const std::vector<std::uint16_t>& idx) {
        std::vector<std::byte> bytes;
        const auto push = [&](const auto& vec) {
            const auto span = std::as_bytes(std::span{vec});
            bytes.insert(bytes.end(), span.begin(), span.end());
        };
        push(pos);
        push(uv);
        push(nrm);
        if (!tan.empty()) {
            push(tan);
        }
        push(idx);
        writeFileBytes(binPath, bytes.data(), bytes.size());
    };

    SECTION(
        "Full PBR material extracts normal/emissive/AO/doubleSided/shared UV transform and "
        "validates explicit TANGENT") {
        const std::vector<std::array<float, 3>> pos{{0, 0, 0}, {1, 0, 0}, {1, 1, 0}, {0, 1, 0}};
        const std::vector<std::array<float, 2>> uv{{0, 0}, {1, 0}, {1, 1}, {0, 1}};
        const std::vector<std::array<float, 3>> nrm(4u, {0, 0, 1});
        const std::vector<std::array<float, 4>> tan(4u, {1, 0, 0, 1});
        const std::vector<std::uint16_t> idx{0, 1, 2, 0, 2, 3};
        writeMeshBin(models / "full.bin", pos, uv, nrm, tan, idx);

        // Offsets: pos=0(48), uv=48(32), nrm=80(48), tan=128(64), idx=192(12) -> total 204B.
        const std::string gltf = R"({
            "asset": {"version": "2.0"},
            "extensionsUsed": ["KHR_texture_transform", "KHR_materials_emissive_strength"],
            "scene": 0,
            "scenes": [{"nodes": [0]}],
            "nodes": [{"mesh": 0}],
            "meshes": [{"primitives": [{
                "attributes": {"POSITION": 0, "TEXCOORD_0": 1, "NORMAL": 2, "TANGENT": 3},
                "indices": 4,
                "material": 0,
                "mode": 4
            }]}],
            "buffers": [{"uri": "full.bin", "byteLength": 204}],
            "bufferViews": [
                {"buffer": 0, "byteOffset": 0, "byteLength": 48},
                {"buffer": 0, "byteOffset": 48, "byteLength": 32},
                {"buffer": 0, "byteOffset": 80, "byteLength": 48},
                {"buffer": 0, "byteOffset": 128, "byteLength": 64},
                {"buffer": 0, "byteOffset": 192, "byteLength": 12}
            ],
            "accessors": [
                {"bufferView": 0, "componentType": 5126, "count": 4, "type": "VEC3"},
                {"bufferView": 1, "componentType": 5126, "count": 4, "type": "VEC2"},
                {"bufferView": 2, "componentType": 5126, "count": 4, "type": "VEC3"},
                {"bufferView": 3, "componentType": 5126, "count": 4, "type": "VEC4"},
                {"bufferView": 4, "componentType": 5123, "count": 6, "type": "SCALAR"}
            ],
            "materials": [{
                "doubleSided": true,
                "emissiveFactor": [0.5, 0.25, 0.1],
                "extensions": {"KHR_materials_emissive_strength": {"emissiveStrength": 4.0}},
                "pbrMetallicRoughness": {
                    "baseColorFactor": [0.8, 0.7, 0.6, 1.0],
                    "metallicFactor": 0.2,
                    "roughnessFactor": 0.5,
                    "baseColorTexture": {"index": 0, "extensions": {"KHR_texture_transform": {"scale": [2.0, 3.0], "offset": [0.25, 0.5]}}},
                    "metallicRoughnessTexture": {"index": 0, "extensions": {"KHR_texture_transform": {"scale": [2.0, 3.0], "offset": [0.25, 0.5]}}}
                },
                "normalTexture": {"index": 1, "scale": 1.5, "extensions": {"KHR_texture_transform": {"scale": [2.0, 3.0], "offset": [0.25, 0.5]}}},
                "emissiveTexture": {"index": 0, "extensions": {"KHR_texture_transform": {"scale": [2.0, 3.0], "offset": [0.25, 0.5]}}},
                "occlusionTexture": {"index": 0, "strength": 0.75, "extensions": {"KHR_texture_transform": {"scale": [2.0, 3.0], "offset": [0.25, 0.5]}}}
            }],
            "textures": [{"source": 0}, {"source": 1}],
            "images": [{"uri": "data.png"}, {"uri": "normal.png"}]
        })";
        writeTextFile(models / "full.gltf", gltf);

        ar::assets::StaticAssetCache cache(root, ar::assets::StaticMaterialMode::Opaque);
        const auto loaded = cache.load("models/full.gltf");
        REQUIRE(loaded.has_value());
        const auto& mat = (*loaded)->material;
        CHECK(mat.doubleSided);
        CHECK(mat.normalScale == Catch::Approx(1.5F));
        CHECK(mat.occlusionStrength == Catch::Approx(0.75F));
        CHECK(mat.emissiveFactor[0] == Catch::Approx(2.0F));
        CHECK(mat.emissiveFactor[1] == Catch::Approx(1.0F));
        CHECK(mat.emissiveFactor[2] == Catch::Approx(0.4F));
        CHECK(mat.uvScaleOffset == std::array{2.F, 3.F, 0.25F, 0.5F});
        REQUIRE(mat.normalTexture.has_value());
        REQUIRE(mat.emissiveTexture.has_value());
        REQUIRE(mat.occlusionTexture.has_value());
        REQUIRE((*loaded)->tangents.size() == 4u);
        CHECK((*loaded)->tangents[0] == std::array{1.F, 0.F, 0.F, 1.F});

        // Verify 48B PackedStaticVertex and 128B MaterialGpu packing + independent instance flags.
        constexpr std::array<float, 16> idMat{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        ar::render::StaticRenderInput renderIn{};
        renderIn.draws.push_back({10u, idMat, *loaded, true, 1u, std::nullopt});
        renderIn.draws.push_back({20u, idMat, *loaded, false, 1u, std::nullopt});
        const auto packed = ar::render::packStaticSceneDrawData(renderIn);
        REQUIRE(packed.has_value());
        CHECK(packed->meshes.size() == 1u);
        CHECK(packed->materials.size() == 1u);
        REQUIRE(packed->instances.size() == 2u);
        CHECK(packed->instances[0].castShadows);
        CHECK_FALSE(packed->instances[1].castShadows);
        CHECK(packed->instances[0].materialIndex == packed->instances[1].materialIndex);
        CHECK(packed->vertices[0].tangent == std::array{1.F, 0.F, 0.F, 1.F});

        const auto gpuMat = ar::render::packMaterialGpu(packed->materials[0], 1u, 2u, 3u, 4u, 5u);
        CHECK(sizeof(gpuMat) == 128u);
        CHECK(gpuMat.textureSlots0 == std::array{1u, 2u, 3u, 4u});
        CHECK(gpuMat.textureSlots1 == std::array{5u, 0u, 0u, 0u});
        CHECK(gpuMat.emissiveFactorAndNormalScale[3] == Catch::Approx(1.5F));
        CHECK(gpuMat.metallicRoughnessAoCutoff[2] == Catch::Approx(0.75F));
        CHECK(gpuMat.uvScaleOffset == std::array{2.F, 3.F, 0.25F, 0.5F});
        CHECK(
            gpuMat.flags ==
            (ar::render::kMaterialFlagHasNormalMap | ar::render::kMaterialFlagHasEmissiveMap |
             ar::render::kMaterialFlagHasOcclusionMap | ar::render::kMaterialFlagDoubleSided));
        CHECK(gpuMat.reserved == std::array{0u, 0u, 0u, 0u});
    }

    SECTION("Missing TANGENT on normal-mapped mirrored-UV mesh generates seam-split tangents") {
        // Two triangles share edge (v1, v2) but flip UV handedness across the seam -> vertices 1
        // and 2 MUST be split into distinct +1 and -1 handedness vertices and indices rebuilt.
        const std::vector<std::array<float, 3>> pos{{0, 0, 0}, {1, 0, 0}, {1, 1, 0}, {2, 0, 0}};
        const std::vector<std::array<float, 2>> uv{
            {0, 0},
            {1, 0},
            {1, 1},
            {0, 0}}; // tri0=(0,1,2) has +1 handedness; tri1=(1,3,2) mirrored!
        const std::vector<std::array<float, 3>> nrm(4u, {0, 0, 1});
        const std::vector<std::uint16_t> idx{0, 1, 2, 1, 3, 2};
        writeMeshBin(models / "seam.bin", pos, uv, nrm, {}, idx);

        const std::string gltf = R"({
            "asset": {"version": "2.0"},
            "scene": 0,
            "scenes": [{"nodes": [0]}],
            "nodes": [{"mesh": 0}],
            "meshes": [{"primitives": [{
                "attributes": {"POSITION": 0, "TEXCOORD_0": 1, "NORMAL": 2},
                "indices": 3,
                "material": 0,
                "mode": 4
            }]}],
            "buffers": [{"uri": "seam.bin", "byteLength": 140}],
            "bufferViews": [
                {"buffer": 0, "byteOffset": 0, "byteLength": 48},
                {"buffer": 0, "byteOffset": 48, "byteLength": 32},
                {"buffer": 0, "byteOffset": 80, "byteLength": 48},
                {"buffer": 0, "byteOffset": 128, "byteLength": 12}
            ],
            "accessors": [
                {"bufferView": 0, "componentType": 5126, "count": 4, "type": "VEC3"},
                {"bufferView": 1, "componentType": 5126, "count": 4, "type": "VEC2"},
                {"bufferView": 2, "componentType": 5126, "count": 4, "type": "VEC3"},
                {"bufferView": 3, "componentType": 5123, "count": 6, "type": "SCALAR"}
            ],
            "materials": [{"normalTexture": {"index": 0}}],
            "textures": [{"source": 0}],
            "images": [{"uri": "normal.png"}]
        })";
        writeTextFile(models / "seam.gltf", gltf);

        ar::assets::StaticAssetCache cache(root, ar::assets::StaticMaterialMode::Opaque);
        const auto loaded = cache.load("models/seam.gltf");
        REQUIRE(loaded.has_value());
        CHECK((*loaded)->vertices.size() == 6u); // 2 seam vertices split cleanly!
        CHECK((*loaded)->indices.size() == 6u);
        REQUIRE((*loaded)->tangents.size() == (*loaded)->vertices.size());

        bool sawPosHand = false;
        bool sawNegHand = false;
        for (std::size_t i = 0u; i < (*loaded)->tangents.size(); ++i) {
            const auto& t = (*loaded)->tangents[i];
            const auto& n = (*loaded)->normals[i];
            const float len = std::hypot(t[0], t[1], t[2]);
            const float dotNT = t[0] * n[0] + t[1] * n[1] + t[2] * n[2];
            CHECK(len == Catch::Approx(1.F).margin(1e-4F));
            CHECK(std::abs(dotNT) < 1e-4F);
            CHECK((t[3] == 1.F || t[3] == -1.F));
            if (t[3] > 0.F) {
                sawPosHand = true;
            } else {
                sawNegHand = true;
            }
        }
        CHECK(sawPosHand);
        CHECK(sawNegHand);
    }

    SECTION(
        "Degenerate UVs on normal-mapped mesh, unsupported UV transforms, bad TANGENT, and "
        "unknown required extensions are explicitly rejected") {
        ar::assets::StaticAssetCache cache(root, ar::assets::StaticMaterialMode::Opaque);

        // 1. Degenerate collinear UVs on normal-mapped mesh -> AssetStage::Geometry.
        const std::vector<std::array<float, 3>> pos{{0, 0, 0}, {1, 0, 0}, {0, 1, 0}};
        const std::vector<std::array<float, 2>> badUv{{0, 0}, {0.5F, 0}, {1.0F, 0}};
        const std::vector<std::array<float, 3>> nrm(3u, {0, 0, 1});
        const std::vector<std::uint16_t> idx{0, 1, 2};
        writeMeshBin(models / "degen.bin", pos, badUv, nrm, {}, idx);
        // pos=36, uv=24, nrm=36, idx=6 -> total 102B
        const std::string degenGltf = R"({
            "asset": {"version": "2.0"},
            "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
            "meshes": [{"primitives": [{
                "attributes": {"POSITION": 0, "TEXCOORD_0": 1, "NORMAL": 2},
                "indices": 3, "material": 0, "mode": 4
            }]}],
            "buffers": [{"uri": "degen.bin", "byteLength": 102}],
            "bufferViews": [
                {"buffer": 0, "byteOffset": 0, "byteLength": 36},
                {"buffer": 0, "byteOffset": 36, "byteLength": 24},
                {"buffer": 0, "byteOffset": 60, "byteLength": 36},
                {"buffer": 0, "byteOffset": 96, "byteLength": 6}
            ],
            "accessors": [
                {"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3"},
                {"bufferView": 1, "componentType": 5126, "count": 3, "type": "VEC2"},
                {"bufferView": 2, "componentType": 5126, "count": 3, "type": "VEC3"},
                {"bufferView": 3, "componentType": 5123, "count": 3, "type": "SCALAR"}
            ],
            "materials": [{"normalTexture": {"index": 0}}],
            "textures": [{"source": 0}],
            "images": [{"uri": "normal.png"}]
        })";
        writeTextFile(models / "degen.gltf", degenGltf);
        const auto degenRes = cache.load("models/degen.gltf");
        REQUIRE_FALSE(degenRes.has_value());
        CHECK(degenRes.error().stage == ar::assets::AssetStage::Geometry);

        // 2. Rotated KHR_texture_transform & mismatched per-texture transforms -> rejected.
        const std::vector<std::array<float, 2>> goodUv{{0, 0}, {1, 0}, {0, 1}};
        writeMeshBin(models / "tri.bin", pos, goodUv, nrm, {}, idx);
        const auto makeMatGltf = [](std::string_view exts, std::string_view matJson) {
            return std::string(R"({"asset":{"version":"2.0"},)") + std::string(exts) +
                   R"("scene":0,"scenes":[{"nodes":[0]}],"nodes":[{"mesh":0}],)"
                   R"("meshes":[{"primitives":[{"attributes":{"POSITION":0,"TEXCOORD_0":1,"NORMAL":2},"indices":3,"material":0,"mode":4}]}],)"
                   R"("buffers":[{"uri":"tri.bin","byteLength":102}],)"
                   R"("bufferViews":[{"buffer":0,"byteOffset":0,"byteLength":36},{"buffer":0,"byteOffset":36,"byteLength":24},{"buffer":0,"byteOffset":60,"byteLength":36},{"buffer":0,"byteOffset":96,"byteLength":6}],)"
                   R"("accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3"},{"bufferView":1,"componentType":5126,"count":3,"type":"VEC2"},{"bufferView":2,"componentType":5126,"count":3,"type":"VEC3"},{"bufferView":3,"componentType":5123,"count":3,"type":"SCALAR"}],)"
                   R"("materials":[)" +
                   std::string(matJson) +
                   R"(],"textures":[{"source":0},{"source":1}],"images":[{"uri":"data.png"},{"uri":"normal.png"}]})";
        };

        writeTextFile(
            models / "rot_uv.gltf",
            makeMatGltf(
                R"("extensionsUsed":["KHR_texture_transform"],)",
                R"({"pbrMetallicRoughness":{"baseColorTexture":{"index":0,"extensions":{"KHR_texture_transform":{"rotation":0.5}}}}})"));
        const auto rotRes = cache.load("models/rot_uv.gltf");
        REQUIRE_FALSE(rotRes.has_value());
        CHECK(rotRes.error().stage == ar::assets::AssetStage::Material);

        writeTextFile(
            models / "mismatch_uv.gltf",
            makeMatGltf(
                R"("extensionsUsed":["KHR_texture_transform"],)",
                R"({"pbrMetallicRoughness":{"baseColorTexture":{"index":0,"extensions":{"KHR_texture_transform":{"scale":[2,2]}}}},"normalTexture":{"index":1}})"));
        const auto mismatchRes = cache.load("models/mismatch_uv.gltf");
        REQUIRE_FALSE(mismatchRes.has_value());
        CHECK(mismatchRes.error().stage == ar::assets::AssetStage::Material);

        writeTextFile(
            models / "unknown_req_ext.gltf",
            makeMatGltf(R"("extensionsRequired":["VENDOR_fake_required"],)", R"({})"));
        const auto extRes = cache.load("models/unknown_req_ext.gltf");
        REQUIRE_FALSE(extRes.has_value());
        CHECK(extRes.error().stage == ar::assets::AssetStage::Parse);

        // 3. Malformed TANGENT handedness w = 0.5 -> rejected.
        const std::vector<std::array<float, 4>> badTan(3u, {1.F, 0.F, 0.F, 0.5F});
        writeMeshBin(models / "bad_tan.bin", pos, goodUv, nrm, badTan, idx);
        // pos=36, uv=24, nrm=36, tan=48, idx=6 -> total 150B
        const std::string badTanGltf = R"({
            "asset": {"version": "2.0"},
            "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
            "meshes": [{"primitives": [{
                "attributes": {"POSITION": 0, "TEXCOORD_0": 1, "NORMAL": 2, "TANGENT": 3},
                "indices": 4, "material": 0, "mode": 4
            }]}],
            "buffers": [{"uri": "bad_tan.bin", "byteLength": 150}],
            "bufferViews": [
                {"buffer": 0, "byteOffset": 0, "byteLength": 36},
                {"buffer": 0, "byteOffset": 36, "byteLength": 24},
                {"buffer": 0, "byteOffset": 60, "byteLength": 36},
                {"buffer": 0, "byteOffset": 96, "byteLength": 48},
                {"buffer": 0, "byteOffset": 144, "byteLength": 6}
            ],
            "accessors": [
                {"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3"},
                {"bufferView": 1, "componentType": 5126, "count": 3, "type": "VEC2"},
                {"bufferView": 2, "componentType": 5126, "count": 3, "type": "VEC3"},
                {"bufferView": 3, "componentType": 5126, "count": 3, "type": "VEC4"},
                {"bufferView": 4, "componentType": 5123, "count": 3, "type": "SCALAR"}
            ],
            "materials": [{}],
            "textures": [], "images": []
        })";
        writeTextFile(models / "bad_tan.gltf", badTanGltf);
        const auto badTanRes = cache.load("models/bad_tan.gltf");
        REQUIRE_FALSE(badTanRes.has_value());
        CHECK(badTanRes.error().stage == ar::assets::AssetStage::Geometry);
    }
}
