#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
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
#include <numbers>
#include <string>
#include <stdexcept>

#include "AssetCoordinator.h"
#include "FrameCoordinator.h"
#include "SceneCoordinator.h"
#include "core/JobSystem.h"
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "render/lighting/DirectionalShadow.h"
#include "render/lighting/EnvironmentLighting.h"
#include "render/presentation/PresentationSpec.h"
#include "rhi/Query.h"
#include "runtime/RuntimeConfig.h"
#include "runtime/RuntimeSession.h"

namespace core = ar::core;
namespace render = ar::render;
namespace rhi = ar::rhi;
namespace runtime = ar::runtime;

namespace {

using Json = nlohmann::json;
namespace fs = std::filesystem;

fs::path testOutputRoot() {
    char* buffer = nullptr;
    std::size_t size = 0;
    REQUIRE(_dupenv_s(&buffer, &size, "AR_TEST_OUTPUT_ROOT") == 0);
    REQUIRE(buffer != nullptr);
    std::unique_ptr<char, decltype(&std::free)> owned(buffer, &std::free);
    return fs::path(owned.get());
}

fs::path freshDir(const std::string& name) {
    const fs::path dir = testOutputRoot() / "runtime" / name;
    std::error_code ignored;
    fs::remove_all(dir, ignored);
    fs::create_directories(dir);
    return dir;
}

std::vector<std::uint32_t> readShaderWords(const char* filename) {
    const fs::path path = fs::path(AR_TEST_SHADER_DIR) / filename;
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    REQUIRE(input.good());
    const auto size = static_cast<std::streamoff>(input.tellg());
    REQUIRE(size > 0);
    REQUIRE(size % 4 == 0);
    std::vector<std::uint32_t> words(static_cast<std::size_t>(size / 4));
    REQUIRE(input.seekg(0).read(reinterpret_cast<char*>(words.data()), size));
    return words;
}

void writeBinary(const fs::path& path, const void* data, std::size_t size) {
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
    REQUIRE(out.good());
}

void writeText(const fs::path& path, const std::string& text) {
    writeBinary(path, text.data(), text.size());
}

// Minimal uncompressed RGBA PNG encoder (valid zlib stored block + CRC32 + Adler32).
std::vector<std::uint8_t>
encodePngRgba(std::uint32_t width, std::uint32_t height, const std::vector<std::uint8_t>& rgba) {
    REQUIRE(rgba.size() == static_cast<std::size_t>(width) * height * 4u);
    const auto putBe32 = [](std::vector<std::uint8_t>& dst, std::uint32_t v) {
        dst.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFFu));
        dst.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFFu));
        dst.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
        dst.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    };
    const auto crc32 = [](const std::uint8_t* data, std::size_t len) -> std::uint32_t {
        std::uint32_t crc = 0xFFFFFFFFu;
        for (std::size_t i = 0; i < len; ++i) {
            crc ^= data[i];
            for (int bit = 0; bit < 8; ++bit) {
                crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
            }
        }
        return ~crc;
    };
    const auto appendChunk = [&](std::vector<std::uint8_t>& out,
                                 const char type[4],
                                 const std::vector<std::uint8_t>& payload) {
        putBe32(out, static_cast<std::uint32_t>(payload.size()));
        const std::size_t typeOffset = out.size();
        out.insert(out.end(), type, type + 4);
        out.insert(out.end(), payload.begin(), payload.end());
        putBe32(out, crc32(out.data() + typeOffset, 4u + payload.size()));
    };

    std::vector<std::uint8_t> raw;
    raw.reserve(static_cast<std::size_t>(height) * (1u + width * 4u));
    for (std::uint32_t y = 0; y < height; ++y) {
        raw.push_back(0u); // Filter: None
        const auto* row = rgba.data() + static_cast<std::size_t>(y) * width * 4u;
        raw.insert(raw.end(), row, row + static_cast<std::size_t>(width) * 4u);
    }

    // Wrap raw scanlines in a single valid zlib stored (uncompressed) block.
    REQUIRE(raw.size() <= 65535u);
    std::vector<std::uint8_t> zlib;
    zlib.push_back(0x78u);
    zlib.push_back(0x01u);
    zlib.push_back(0x01u); // BFINAL=1, BTYPE=00 (stored)
    const auto len = static_cast<std::uint16_t>(raw.size());
    const auto nlen = static_cast<std::uint16_t>(~len);
    zlib.push_back(static_cast<std::uint8_t>(len & 0xFFu));
    zlib.push_back(static_cast<std::uint8_t>((len >> 8) & 0xFFu));
    zlib.push_back(static_cast<std::uint8_t>(nlen & 0xFFu));
    zlib.push_back(static_cast<std::uint8_t>((nlen >> 8) & 0xFFu));
    zlib.insert(zlib.end(), raw.begin(), raw.end());
    std::uint32_t s1 = 1u;
    std::uint32_t s2 = 0u;
    for (std::uint8_t b : raw) {
        s1 = (s1 + b) % 65521u;
        s2 = (s2 + s1) % 65521u;
    }
    putBe32(zlib, (s2 << 16) | s1);

    std::vector<std::uint8_t> png{0x89u, 'P', 'N', 'G', '\r', '\n', 0x1Au, '\n'};
    std::vector<std::uint8_t> ihdr;
    putBe32(ihdr, width);
    putBe32(ihdr, height);
    ihdr.insert(ihdr.end(), {8u, 6u, 0u, 0u, 0u});
    appendChunk(png, "IHDR", ihdr);
    appendChunk(png, "IDAT", zlib);
    appendChunk(png, "IEND", {});
    return png;
}

std::array<std::uint8_t, 4> encodeRgbe(float r, float g, float b) {
    const float peak = (std::max)({r, g, b});
    if (peak < 1e-32F) {
        return {0u, 0u, 0u, 0u};
    }
    int exponent = 0;
    const float scale = std::frexp(peak, &exponent) * 256.F / peak;
    const auto clamp8 = [](float v) -> std::uint8_t {
        return static_cast<std::uint8_t>(std::clamp(static_cast<int>(v), 0, 255));
    };
    return {
        clamp8(r * scale),
        clamp8(g * scale),
        clamp8(b * scale),
        static_cast<std::uint8_t>(std::clamp(exponent + 128, 0, 255))};
}

std::vector<std::uint8_t> makeDirectionalHdr(std::uint32_t width, std::uint32_t height) {
    const std::string header = "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y " +
                               std::to_string(height) + " +X " + std::to_string(width) + "\n";
    std::vector<std::uint8_t> out(header.begin(), header.end());
    out.reserve(out.size() + static_cast<std::size_t>(width) * height * 4u);
    constexpr float kPi = std::numbers::pi_v<float>;
    for (std::uint32_t y = 0; y < height; ++y) {
        const float v = (static_cast<float>(y) + 0.5F) / static_cast<float>(height);
        const float theta = v * kPi;
        const float sinT = std::sin(theta);
        const float cosT = std::cos(theta);
        for (std::uint32_t x = 0; x < width; ++x) {
            const float u = (static_cast<float>(x) + 0.5F) / static_cast<float>(width);
            const float phi = (u - 0.5F) * 2.F * kPi;
            const float dx = sinT * std::cos(phi);
            const float dy = cosT;
            const float dz = sinT * std::sin(phi);
            // Distinct directional colors: -Z = strong red, +X = strong green, -X = strong blue,
            // +Y = warm yellow.
            const float negZ = (std::max)(0.F, -dz);
            const float posX = (std::max)(0.F, dx);
            const float negX = (std::max)(0.F, -dx);
            const float posY = (std::max)(0.F, dy);
            const float r = 0.2F + 4.5F * negZ * negZ + 1.2F * posY;
            const float g = 0.2F + 4.5F * posX * posX + 1.2F * posY;
            const float b = 0.2F + 4.5F * negX * negX;
            const auto rgbe = encodeRgbe(r, g, b);
            out.insert(out.end(), rgbe.begin(), rgbe.end());
        }
    }
    return out;
}

std::vector<std::uint8_t>
makeConstantHdr(std::uint32_t width, std::uint32_t height, float r, float g, float b) {
    const std::string header = "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y " +
                               std::to_string(height) + " +X " + std::to_string(width) + "\n";
    std::vector<std::uint8_t> out(header.begin(), header.end());
    const auto rgbe = encodeRgbe(r, g, b);
    for (std::size_t i = 0; i < static_cast<std::size_t>(width) * height; ++i) {
        out.insert(out.end(), rgbe.begin(), rgbe.end());
    }
    return out;
}

void writeUnitQuadBin(const fs::path& path) {
    // 4 vertices in XY plane facing +Z (CCW): position(12B), uv(8B), normal(12B), 6 u16 indices.
    const std::array<float, 12> pos{
        -0.5F, -0.5F, 0.F, 0.5F, -0.5F, 0.F, 0.5F, 0.5F, 0.F, -0.5F, 0.5F, 0.F};
    const std::array<float, 8> uv{0.F, 0.F, 1.F, 0.F, 1.F, 1.F, 0.F, 1.F};
    const std::array<float, 12> nrm{0.F, 0.F, 1.F, 0.F, 0.F, 1.F, 0.F, 0.F, 1.F, 0.F, 0.F, 1.F};
    const std::array<std::uint16_t, 6> idx{0u, 1u, 2u, 0u, 2u, 3u};
    std::vector<std::byte> bytes;
    const auto append = [&](const auto& arr) {
        const auto s = std::as_bytes(std::span{arr});
        bytes.insert(bytes.end(), s.begin(), s.end());
    };
    append(pos);
    append(uv);
    append(nrm);
    append(idx);
    REQUIRE(bytes.size() == 140u);
    writeBinary(path, bytes.data(), bytes.size());
}

void writeQuadGltf(
    const fs::path& path,
    const Json& materialJson,
    const Json& imagesJson,
    const Json& texJson,
    const std::vector<std::string>& extensionsUsed = {}) {
    Json doc = {
        {"asset", {{"version", "2.0"}}},
        {"scene", 0},
        {"scenes", {{{"nodes", {0}}}}},
        {"nodes", {{{"mesh", 0}}}},
        {"meshes",
         {{{"primitives",
            {{{"attributes", {{"POSITION", 0}, {"TEXCOORD_0", 1}, {"NORMAL", 2}}},
              {"indices", 3},
              {"material", 0}}}}}}},
        {"materials", {materialJson}},
        {"images", imagesJson},
        {"textures", texJson},
        {"buffers", {{{"uri", "quad.bin"}, {"byteLength", 140}}}},
        {"bufferViews",
         {{{"buffer", 0}, {"byteOffset", 0}, {"byteLength", 48}},
          {{"buffer", 0}, {"byteOffset", 48}, {"byteLength", 32}},
          {{"buffer", 0}, {"byteOffset", 80}, {"byteLength", 48}},
          {{"buffer", 0}, {"byteOffset", 128}, {"byteLength", 12}}}},
        {"accessors",
         {{{"bufferView", 0},
           {"componentType", 5126},
           {"count", 4},
           {"type", "VEC3"},
           {"min", {-0.5, -0.5, 0.0}},
           {"max", {0.5, 0.5, 0.0}}},
          {{"bufferView", 1}, {"componentType", 5126}, {"count", 4}, {"type", "VEC2"}},
          {{"bufferView", 2}, {"componentType", 5126}, {"count", 4}, {"type", "VEC3"}},
          {{"bufferView", 3}, {"componentType", 5123}, {"count", 6}, {"type", "SCALAR"}}}}};
    if (!extensionsUsed.empty()) {
        doc["extensionsUsed"] = extensionsUsed;
    }
    writeText(path, doc.dump(2));
}

std::array<int, 3> samplePixelRgb(const render::FrameScreenshot& frame, float u, float v) {
    const auto x = static_cast<std::uint32_t>(std::clamp(
        static_cast<int>(u * static_cast<float>(frame.width)),
        0,
        static_cast<int>(frame.width) - 1));
    const auto y = static_cast<std::uint32_t>(std::clamp(
        static_cast<int>(v * static_cast<float>(frame.height)),
        0,
        static_cast<int>(frame.height) - 1));
    const std::size_t off = (static_cast<std::size_t>(y) * frame.width + x) * 4u;
    return {
        static_cast<int>(frame.rgba[off]),
        static_cast<int>(frame.rgba[off + 1u]),
        static_cast<int>(frame.rgba[off + 2u])};
}

} // namespace

TEST_CASE(
    "E1a HDR IBL, Reverse-Z Skybox, extended PBR, async environment, and material editing match "
    "across Set and Heap",
    "[sample-skybox-and-pbr-parity]") {
    const fs::path root = freshDir("sample-skybox-and-pbr-parity");
    const fs::path assetRoot = root / "assets";
    fs::create_directories(assetRoot);

    // 1. Generate deterministic PBR test assets (zero external binaries).
    writeUnitQuadBin(assetRoot / "quad.bin");
    const auto whitePng = encodePngRgba(1u, 1u, {255u, 255u, 255u, 255u});
    const auto tiltedNormalPng = encodePngRgba(1u, 1u, {230u, 128u, 200u, 255u});
    const auto aoQuarterPng = encodePngRgba(1u, 1u, {64u, 255u, 255u, 255u});
    const auto greenEmissivePng = encodePngRgba(1u, 1u, {0u, 255u, 0u, 255u});
    // 2x2 split texture: left column (x=0) red, right column (x=1) blue.
    const auto redBluePng = encodePngRgba(
        2u, 2u, {255u, 0u, 0u, 255u, 0u, 0u, 255u, 255u, 255u, 0u, 0u, 255u, 0u, 0u, 255u, 255u});
    writeBinary(assetRoot / "white.png", whitePng.data(), whitePng.size());
    writeBinary(assetRoot / "normal_tilted.png", tiltedNormalPng.data(), tiltedNormalPng.size());
    writeBinary(assetRoot / "ao_quarter.png", aoQuarterPng.data(), aoQuarterPng.size());
    writeBinary(assetRoot / "emissive_green.png", greenEmissivePng.data(), greenEmissivePng.size());
    writeBinary(assetRoot / "red_blue.png", redBluePng.data(), redBluePng.size());

    // Normal-mapped quad (missing TANGENT -> exercises auto MikkTSpace tangent generator).
    writeQuadGltf(
        assetRoot / "quad_normal.gltf",
        {{"pbrMetallicRoughness",
          {{"baseColorTexture", {{"index", 0}}},
           {"metallicFactor", 0.0},
           {"roughnessFactor", 0.5}}},
         {"normalTexture", {{"index", 1}, {"scale", 1.0}}}},
        {{{"uri", "white.png"}}, {{"uri", "normal_tilted.png"}}},
        {{{"source", 0}}, {{"source", 1}}});

    // Double-sided matte quad.
    writeQuadGltf(
        assetRoot / "quad_doublesided.gltf",
        {{"pbrMetallicRoughness",
          {{"baseColorTexture", {{"index", 0}}},
           {"metallicFactor", 0.0},
           {"roughnessFactor", 0.8}}},
         {"doubleSided", true}},
        {{{"uri", "white.png"}}},
        {{{"source", 0}}});

    // AO (0.25) + HDR Emissive (0, 2.0, 0) quad.
    writeQuadGltf(
        assetRoot / "quad_ao_emissive.gltf",
        {{"pbrMetallicRoughness",
          {{"baseColorTexture", {{"index", 0}}},
           {"metallicFactor", 0.0},
           {"roughnessFactor", 0.85}}},
         {"occlusionTexture", {{"index", 1}, {"strength", 1.0}}},
         {"emissiveTexture", {{"index", 2}}},
         {"emissiveFactor", {0.0, 1.0, 0.0}},
         {"extensions", {{"KHR_materials_emissive_strength", {{"emissiveStrength", 2.0}}}}}},
        {{{"uri", "white.png"}}, {{"uri", "ao_quarter.png"}}, {{"uri", "emissive_green.png"}}},
        {{{"source", 0}}, {{"source", 1}}, {{"source", 2}}},
        {"KHR_materials_emissive_strength"});

    // Shared matte white quad (reused by IDs 101, 102, and wall 103).
    writeQuadGltf(
        assetRoot / "quad_shared.gltf",
        {{"pbrMetallicRoughness",
          {{"baseColorTexture", {{"index", 0}}},
           {"metallicFactor", 0.0},
           {"roughnessFactor", 0.85}}}},
        {{{"uri", "white.png"}}},
        {{{"source", 0}}});

    // KHR_texture_transform offset=[0.5, 0.0] shifting left half of red_blue.png to blue!
    writeQuadGltf(
        assetRoot / "quad_uv.gltf",
        {{"pbrMetallicRoughness",
          {{"baseColorTexture",
            {{"index", 0},
             {"extensions",
              {{"KHR_texture_transform", {{"offset", {0.5, 0.0}}, {"scale", {1.0, 1.0}}}}}}}},
           {"metallicFactor", 0.0},
           {"roughnessFactor", 0.8}}}},
        {{{"uri", "red_blue.png"}}},
        {{{"source", 0}}},
        {"KHR_texture_transform"});

    // Deterministic HDR environment maps.
    const auto dirHdr = makeDirectionalHdr(64u, 32u);
    const auto warmHdr = makeConstantHdr(32u, 16u, 2.5F, 1.2F, 0.35F);
    writeBinary(assetRoot / "sky_dir.hdr", dirHdr.data(), dirHdr.size());
    writeBinary(assetRoot / "sky_warm.hdr", warmHdr.data(), warmHdr.size());
    writeText(assetRoot / "sky_corrupt.hdr", "NOT_A_VALID_RADIANCE_HEADER");

    // Main PBR test scene (camera at (0,0,4), fov_y=90 deg, 320x180).
    // Light direction (0, -0.7295, -0.6839) projects Quad 101 (0,-1.2,0) & Quad 102 (2.5,-1.2,0)
    // shadows directly onto wall 103 at y=-2.8, z=-1.5!
    const Json mainScene = {
        {"version", 2},
        {"camera",
         {{"position", {0.0, 0.0, 4.0}},
          {"orientation", {0.0, 0.0, 0.0, 1.0}},
          {"fov_y", std::numbers::pi_v<double> * 0.5},
          {"near", 0.1},
          {"far", 50.0}}},
        {"directional_light",
         {{"direction", {0.0, -0.729537, -0.683941}},
          {"color", {1.0, 1.0, 1.0}},
          {"intensity", 5.0},
          {"cast_shadows", true}}},
        {"objects",
         {{{"id", 10},
           {"name", "NormalUpright"},
           {"asset", "quad_normal.gltf"},
           {"position", {-2.5, 1.5, 0.0}},
           {"rotation", {0.0, 0.0, 0.0, 1.0}},
           {"scale", {1.5, 1.5, 1.0}},
           {"cast_shadows", false}},
          {{"id", 11},
           {"name", "NormalMirrored"},
           {"asset", "quad_normal.gltf"},
           {"position", {0.0, 1.5, 0.0}},
           {"rotation", {0.0, 0.0, 0.0, 1.0}},
           {"scale", {-1.5, 1.5, 1.0}},
           {"cast_shadows", false}},
          {{"id", 12},
           {"name", "DoubleSidedBack"},
           {"asset", "quad_doublesided.gltf"},
           {"position", {2.5, 1.5, 0.0}},
           {"rotation", {0.0, 1.0, 0.0, 0.0}},
           {"scale", {1.5, 1.5, 1.0}},
           {"cast_shadows", false}},
          {{"id", 13},
           {"name", "AoEmissive"},
           {"asset", "quad_ao_emissive.gltf"},
           {"position", {-2.5, -1.2, 0.0}},
           {"rotation", {0.0, 0.0, 0.0, 1.0}},
           {"scale", {1.5, 1.5, 1.0}},
           {"cast_shadows", false}},
          {{"id", 101},
           {"name", "SharedCasterA"},
           {"asset", "quad_shared.gltf"},
           {"position", {0.0, -1.2, 0.0}},
           {"rotation", {0.0, 0.0, 0.0, 1.0}},
           {"scale", {1.2, 1.2, 1.0}},
           {"cast_shadows", true}},
          {{"id", 102},
           {"name", "SharedCasterB"},
           {"asset", "quad_shared.gltf"},
           {"position", {2.5, -1.2, 0.0}},
           {"rotation", {0.0, 0.0, 0.0, 1.0}},
           {"scale", {1.2, 1.2, 1.0}},
           {"cast_shadows", false}},
          {{"id", 103},
           {"name", "ShadowWall"},
           {"asset", "quad_doublesided.gltf"},
           {"position", {1.25, -2.2, -1.5}},
           {"rotation", {0.0, 0.0, 0.0, 1.0}},
           {"scale", {8.0, 4.0, 1.0}},
           {"cast_shadows", false}},
          {{"id", 14},
           {"name", "UvTransform"},
           {"asset", "quad_uv.gltf"},
           {"position", {-4.6, 0.0, 0.0}},
           {"rotation", {0.0, 0.0, 0.0, 1.0}},
           {"scale", {1.4, 1.4, 1.0}},
           {"cast_shadows", false}}}}};
    const fs::path mainScenePath = root / "scene_pbr.json";
    auto hierarchyScene = mainScene;
    hierarchyScene["objects"].push_back(
        Json{
            {"id", 500},
            {"name", "EditGroup"},
            {"position", {0, 0, 0}},
            {"rotation", {0, 0, 0, 1}},
            {"scale", {1, 1, 1}}});
    hierarchyScene["objects"].push_back(
        Json{
            {"id", 600},
            {"name", "InitiallyHidden"},
            {"asset", "quad_uv.gltf"},
            {"visible", false},
            {"cast_shadows", false},
            {"position", {100, 0, 0}},
            {"rotation", {0, 0, 0, 1}},
            {"scale", {1, 1, 1}}});
    writeText(mainScenePath, hierarchyScene.dump(2));

    const Json altScene = {
        {"version", 2},
        {"camera", mainScene["camera"]},
        {"objects",
         {{{"id", 201},
           {"name", "AltQuad"},
           {"asset", "quad_shared.gltf"},
           {"position", {0.0, 0.0, 0.0}},
           {"rotation", {0.0, 0.0, 0.0, 1.0}},
           {"scale", {1.0, 1.0, 1.0}}}}}};
    const fs::path altScenePath = root / "scene_alt.json";
    writeText(altScenePath, altScene.dump(2));

    // Probe coordinates matching each target's exact screen-space center:
    // 0: NormalUpright (-2.5, +1.5, 0)
    // 1: NormalMirrored (0.0, +1.5, 0)
    // 2: DoubleSidedBack (+2.5, +1.5, 0)
    // 3: AoEmissive (-2.5, -1.2, 0)
    // 4: SharedCasterA (0.0, -1.2, 0)
    // 5: SharedCasterB (+2.5, -1.2, 0)
    // 6: UvTransform left half (-4.9, 0.0, 0) -> u = 0.5 - 4.9/(2*7.1111) = 0.1555
    // 7: Open sky dead-center along -Z (0.5000, 0.4700 -> y ≈ +0.24, clear gap between rows)
    // 8: Wall behind SharedCasterA (0.0, -2.8, -1.5) -> (0.500, 0.7545)
    // 9: Wall behind SharedCasterB (+2.5, -2.8, -1.5) -> (0.6278, 0.7545)
    const std::vector<std::array<float, 2>> probeCoords{
        {0.3242F, 0.3125F},
        {0.5000F, 0.3125F},
        {0.6758F, 0.3125F},
        {0.3242F, 0.6500F},
        {0.5000F, 0.6500F},
        {0.6758F, 0.6500F},
        {0.1555F, 0.5000F},
        {0.5000F, 0.4700F},
        {0.5000F, 0.7545F},
        {0.6278F, 0.7545F},
    };

    bool supportsHeap = false;
    {
        runtime::RuntimeConfig probe{};
        probe.mode = runtime::QueryMode::Inspect;
        probe.query.loader = rhi::SystemLoader{};
        probe.query.requestedApi = rhi::makeApiVersion(1, 3);
        probe.query.device = rhi::ExplicitDeviceIndex{0};
        probe.diagnostics.outputRoot = root / "probe";
        probe.diagnostics.runId = "heap-probe";
        auto probed = runtime::RuntimeSession::start(probe);
        REQUIRE(probed.has_value());
        const auto& rep = (*probed)->report();
        supportsHeap = rep.loaderApi >= rhi::kApiVersion1_4 &&
                       rep.deviceApi >= rhi::kApiVersion1_4 &&
                       rep.descriptorHeap == rhi::DescriptorHeapStatus::Supported;
        REQUIRE((*probed)->close().resourcesReleased);
    }

    const runtime::TriangleShaders directShaders{
        readShaderWords("gbuffer.vert.spv"), readShaderWords("gbuffer_bindless.frag.spv")};
    const runtime::StaticIndirectShaders indirectShaders{
        {readShaderWords("static_indirect.vert.spv"), readShaderWords("static_indirect.frag.spv")},
        readShaderWords("static_indirect.comp.spv"),
        UINT32_MAX};
    const runtime::ShadowMapConfig shadowCfg{
        readShaderWords("shadow_direct.vert.spv"),
        readShaderWords("shadow_indirect.vert.spv"),
        1024u};
    const runtime::DeferredLighting deferredLighting{
        readShaderWords("fullscreen.vert.spv"),
        readShaderWords("deferred_ibl_shadow.frag.spv"),
        readShaderWords("display_sdr.frag.spv"),
        0.F,
        true,
        shadowCfg,
        readShaderWords("skybox.frag.spv")};

    render::EnvironmentBakeSettings fastBake{};
    fastBake.skyboxExtent = 32u;
    fastBake.diffuseExtent = 16u;
    fastBake.specularExtent = 32u;
    fastBake.specularMipCount =
        6u; // Non-default (> 5) to exercise dynamic graph mip contract on GPU
    fastBake.diffuseSamples = 32u;
    fastBake.specularSamples = 32u;

    struct ParityFrames {
        render::FrameScreenshot pbrAndSky;
        render::FrameScreenshot translatedSky;
        render::FrameScreenshot rotatedSky;
        render::FrameScreenshot skySettingsUpdated;
        render::FrameScreenshot emissiveView;
        render::FrameScreenshot aoView;
        render::FrameScreenshot sharedEditFrame;
        render::FrameScreenshot overrideEditFrame;
        render::FrameScreenshot deltaMoved;
        render::FrameScreenshot syncWorkerFrame;
    };

    const auto runPath = [&](bool useHeap, const std::string& label) -> ParityFrames {
        ParityFrames out{};

        auto makeSessionConfig = [&](const std::string& runId, std::size_t workers) {
            runtime::RuntimeConfig cfg{};
            cfg.mode =
                useHeap ? runtime::QueryMode::RequireProduct : runtime::QueryMode::Development;
            cfg.query.loader = rhi::SystemLoader{};
            cfg.query.requestedApi = useHeap ? rhi::kApiVersion1_4 : rhi::makeApiVersion(1, 3);
            cfg.query.device = rhi::ExplicitDeviceIndex{0};
            cfg.query.createGraphicsDevice = true;
            cfg.query.enableDescriptorHeap = useHeap;
            cfg.query.enableSetBinding = !useHeap;
            cfg.query.enableGBuffer = true;
            cfg.query.enableScreenshot = true;
            cfg.query.triangleShaders = directShaders;
            cfg.query.staticIndirect = indirectShaders;
            cfg.query.deferredLighting = deferredLighting;
            cfg.query.presentationSpec = render::buildDeferredPresentationSpec(0.F);
            cfg.query.presentationSpec->probes.normalizedCoords = probeCoords;
            cfg.staticAssetRoot = assetRoot;
            cfg.environmentWorkerCount = workers;
            cfg.window.emplace();
            cfg.window->width = 320;
            cfg.window->height = 180;
            cfg.window->title = "AR E1a Parity " + label;
            cfg.window->visible = false;
            cfg.diagnostics.outputRoot = root / ("diag-" + runId);
            cfg.diagnostics.runId = runId;
            return cfg;
        };

        auto waitForEnv = [](runtime::RuntimeSession& s, runtime::EnvironmentRequestId targetId) {
            for (int iter = 0; iter < 400; ++iter) {
                static_cast<void>(s.pollEnvironmentUpdates());
                const auto st = s.environmentStatus();
                if (st.latestRequestId == targetId &&
                    st.state != runtime::EnvironmentLoadState::Loading) {
                    return st;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            return s.environmentStatus();
        };

        auto captureOne = [](runtime::RuntimeSession& s, render::FrameScreenshot& dst) {
            const auto st = s.presentFrame(&dst, nullptr, false);
            REQUIRE(st.has_value());
            REQUIRE(*st == runtime::FrameStatus::Presented);
            REQUIRE(dst.gbuffer.size() == 10u);
        };

        // --- Async worker session (workerCount = 2) ---
        {
            const std::string runId = "e1a-async-" + label;
            auto started = runtime::RuntimeSession::start(makeSessionConfig(runId, 2u));
            REQUIRE(started.has_value());
            auto& session = **started;

            auto initialRequest = session.requestStaticScene(mainScenePath);
            REQUIRE(initialRequest);
            CHECK(session.hasPendingStaticScene());
            const auto sceneDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (session.hasPendingStaticScene() &&
                   std::chrono::steady_clock::now() < sceneDeadline) {
                auto published = session.pollStaticSceneUpdates();
                REQUIRE(published);
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            REQUIRE_FALSE(session.hasPendingStaticScene());
            REQUIRE_FALSE(session.lastSceneLoadError());

            // 1. Load directional HDR sky + IBL asynchronously with skybox enabled.
            runtime::EnvironmentRequest dirReq{};
            dirReq.kind = runtime::EnvironmentSourceKind::HdrFile;
            dirReq.hdrPath = fs::path("sky_dir.hdr");
            dirReq.bakeSettings = fastBake;
            dirReq.applySkySettings = render::SkySettings{1.0F, 0.F, true};
            auto dirId = session.requestEnvironment(dirReq);
            REQUIRE(dirId.has_value());
            const auto dirStatus = waitForEnv(session, *dirId);
            REQUIRE(dirStatus.state == runtime::EnvironmentLoadState::Applied);
            CHECK(dirStatus.activeAssetVersion > 0u);
            CHECK(dirStatus.sourceWidth == 64u);
            CHECK(dirStatus.sourceHeight == 32u);
            CHECK_FALSE(dirStatus.downscaled);
            CHECK(dirStatus.lastDecodeMs >= 0.0);
            CHECK(dirStatus.lastBakeMs >= 0.0);
            CHECK(dirStatus.lastPublishMs >= 0.0);

            // Present one warm-up frame + capture frame so timestamps and probes are harvested.
            render::FrameScreenshot warmup{};
            captureOne(session, warmup);
            captureOne(session, out.pbrAndSky);

            // Frame-boundary async scene publication and real GPU rejection preserve the old image.
            const Json badScene = [&] {
                auto value = altScene;
                value["objects"][0]["asset"] = "missing-mesh.gltf";
                return value;
            }();
            const auto badScenePath = root / "scene_missing_mesh.json";
            writeText(badScenePath, badScene.dump(2));
            auto pumpSceneFrames = [&] {
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
                render::FrameScreenshot frame;
                while (session.hasPendingStaticScene() &&
                       std::chrono::steady_clock::now() < deadline) {
                    captureOne(session, frame);
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                REQUIRE_FALSE(session.hasPendingStaticScene());
                captureOne(session, frame);
                return frame;
            };
            const auto sceneBeforeFailure =
                session.captureObservationSettings("scene-coordinator", "scene_pbr.json");
            REQUIRE(sceneBeforeFailure);
            REQUIRE(session.requestStaticScene(badScenePath));
            const auto failedAssetFrame = pumpSceneFrames();
            CHECK(session.lastSceneLoadError().has_value());
            CHECK(failedAssetFrame.rgba == out.pbrAndSky.rgba);
            auto afterAssetFailure =
                session.captureObservationSettings("scene-coordinator", "scene_pbr.json");
            REQUIRE(afterAssetFailure);
            CHECK(*afterAssetFailure == *sceneBeforeFailure);
            REQUIRE(session.requestStaticScene(altScenePath, true));
            const auto rejectedGpuFrame = pumpSceneFrames();
            CHECK(session.lastSceneLoadError().has_value());
            CHECK(rejectedGpuFrame.rgba == out.pbrAndSky.rgba);
            CHECK(session.lastSceneLoadError()->category == core::ErrorCategory::OutputFailed);
            CHECK(session.lastSceneLoadError()->stage == core::ErrorStage::Output);
            auto afterGpuFailure =
                session.captureObservationSettings("scene-coordinator", "scene_pbr.json");
            REQUIRE(afterGpuFailure);
            CHECK(*afterGpuFailure == *sceneBeforeFailure);
            REQUIRE(session.requestStaticScene(altScenePath));
            const auto altFrame = pumpSceneFrames();
            CHECK_FALSE(session.lastSceneLoadError());
            CHECK(altFrame.rgba != out.pbrAndSky.rgba);
            REQUIRE(session.requestStaticScene(mainScenePath));
            const auto restoredFrame = pumpSceneFrames();
            CHECK_FALSE(session.lastSceneLoadError());
            CHECK(restoredFrame.rgba == out.pbrAndSky.rgba);

            const auto timings = session.drainCompletedGpuTimings();
            REQUIRE(timings.has_value());
            const bool sawSkyboxTiming = std::ranges::any_of(*timings, [](const auto& t) {
                return t.available && t.skyboxMs.has_value() && *t.skyboxMs >= 0.0;
            });
            if (!timings->empty() && timings->back().available) {
                CHECK(sawSkyboxTiming);
            }

            const auto& probes = out.pbrAndSky.gbuffer;
            // 2. Normal map tilt & negative-scale mirrored instance handedness.
            CHECK(probes[0].depth > 0.F);
            CHECK(probes[1].depth > 0.F);
            CHECK(probes[0].normal[0] > 0.30F);
            CHECK(probes[1].normal[0] < -0.30F);
            CHECK(probes[0].normal[0] == Catch::Approx(-probes[1].normal[0]).margin(0.05F));

            // 3. Double-sided back face flips normal toward camera (+Z in view space).
            CHECK(probes[2].depth > 0.F);
            CHECK(probes[2].normal[2] > 0.90F);

            // 4. EmissiveAo GBuffer probe (AO = 0.25, emissive = (0, 2.0, 0)).
            CHECK(probes[3].depth > 0.F);
            CHECK(probes[3].ambientOcclusion == Catch::Approx(64.F / 255.F).margin(0.02F));
            CHECK(probes[3].emissive[0] == Catch::Approx(0.F).margin(0.02F));
            CHECK(probes[3].emissive[1] == Catch::Approx(2.0F).margin(0.05F));
            CHECK(probes[3].emissive[2] == Catch::Approx(0.F).margin(0.02F));

            // 5. KHR_texture_transform offset=[0.5, 0.0] shifts left side of red_blue to blue!
            CHECK(probes[6].depth > 0.F);
            CHECK(probes[6].baseColor[2] > 0.90F);
            CHECK(probes[6].baseColor[0] < 0.05F);

            // 6. Reverse-Z skybox writes bright red on -Z background (depth == 0), never overwrites
            //    geometry.
            CHECK(probes[7].depth == 0.F);
            REQUIRE(probes[7].hdrColor.has_value());
            CHECK((*probes[7].hdrColor)[0] > 3.0F);
            CHECK((*probes[7].hdrColor)[0] > (*probes[7].hdrColor)[1] + 2.0F);

            // 7. Shared-material independent castShadows: wall behind 101 is shadowed; behind 102
            //    is lit!
            REQUIRE(probes[8].hdrColor.has_value());
            REQUIRE(probes[9].hdrColor.has_value());
            const float wallShadowed = (*probes[8].hdrColor)[0];
            const float wallLit = (*probes[9].hdrColor)[0];
            CHECK(wallLit > wallShadowed + 0.35F);

            // 8. AO modulates indirect diffuse ONLY: direct light delta (directOn - directOff) is
            //    identical for AO=0.25 vs AO=1.0, while indirect-only HDR increases when AO -> 1.0!
            {
                const auto origLight = session.activeDirectionalLight();
                REQUIRE(origLight.has_value());
                const auto origMat = session.findNodeMaterial(13u);
                REQUIRE(origMat.has_value());

                render::DirectionalLight offLight = *origLight;
                offLight.intensity = 0.F;
                REQUIRE(session.setDirectionalLight(offLight).has_value());
                render::FrameScreenshot aoLowDirectOff{};
                captureOne(session, aoLowDirectOff);
                const float hdrLowOff = (*aoLowDirectOff.gbuffer[3].hdrColor)[0];
                const float hdrLowOn = (*probes[3].hdrColor)[0];
                const float directDeltaLowAo = hdrLowOn - hdrLowOff;

                runtime::MaterialEditRequest aoFullReq{
                    origMat->sceneGeneration,
                    13u,
                    origMat->materialId,
                    runtime::MaterialEditScope::SharedMaterial,
                    origMat->parameters};
                aoFullReq.parameters.occlusionStrength = 0.F; // AO becomes 1.0
                REQUIRE(session.updateNodeMaterial(aoFullReq).has_value());

                render::FrameScreenshot aoHighDirectOff{};
                captureOne(session, aoHighDirectOff);
                const float hdrHighOff = (*aoHighDirectOff.gbuffer[3].hdrColor)[0];

                REQUIRE(session.setDirectionalLight(*origLight).has_value());
                render::FrameScreenshot aoHighDirectOn{};
                captureOne(session, aoHighDirectOn);
                const float hdrHighOn = (*aoHighDirectOn.gbuffer[3].hdrColor)[0];
                const float directDeltaHighAo = hdrHighOn - hdrHighOff;

                // Indirect diffuse increased noticeably when AO changed from 0.25 -> 1.0.
                CHECK(hdrHighOff > hdrLowOff + 0.05F);
                // Direct lighting delta stayed unchanged (AO never attenuates direct lighting).
                CHECK(directDeltaHighAo == Catch::Approx(directDeltaLowAo).margin(0.03F));
                // Emissive green channel stayed >= 2.0 unaffected by AO.
                CHECK(aoHighDirectOff.gbuffer[3].emissive[1] == Catch::Approx(2.0F).margin(0.05F));

                // Restore AO=0.25 material for Debug View checks below.
                runtime::MaterialEditRequest restoreReq = aoFullReq;
                restoreReq.parameters = origMat->parameters;
                REQUIRE(session.updateNodeMaterial(restoreReq).has_value());
            }

            // 9. Skybox translation invariance vs camera rotation sensitivity + SkySettings update.
            {
                const auto baseCam = session.activeCamera();
                REQUIRE(baseCam.has_value());

                // Pure camera translation: center sky pixel at (0.50, 0.47) stays unchanged!
                render::StaticCamera translated = *baseCam;
                translated.position = {0.0F, 0.0F, 4.8F};
                REQUIRE(session.setCamera(translated).has_value());
                captureOne(session, out.translatedSky);
                const auto baseSkyPx = samplePixelRgb(out.pbrAndSky, 0.50F, 0.47F);
                const auto transSkyPx = samplePixelRgb(out.translatedSky, 0.50F, 0.47F);
                CHECK(std::abs(baseSkyPx[0] - transSkyPx[0]) <= 1);
                CHECK(std::abs(baseSkyPx[1] - transSkyPx[1]) <= 1);
                CHECK(std::abs(baseSkyPx[2] - transSkyPx[2]) <= 1);

                // Rotate camera yaw +90 deg (quat around +Y: sin(pi/4)=0.7071): looking -X (blue!).
                render::StaticCamera rotated = *baseCam;
                const float s = std::sin(std::numbers::pi_v<float> * 0.25F);
                const float c = std::cos(std::numbers::pi_v<float> * 0.25F);
                rotated.orientation = {0.F, s, 0.F, c};
                REQUIRE(session.setCamera(rotated).has_value());
                captureOne(session, out.rotatedSky);
                const auto rotSkyPx = samplePixelRgb(out.rotatedSky, 0.50F, 0.47F);
                CHECK(rotSkyPx[2] > rotSkyPx[0] + 40);

                // Restore camera, update SkySettings (intensity=2.0, rotation=+90 deg -> +X
                // green!).
                REQUIRE(session.setCamera(*baseCam).has_value());
                REQUIRE(session
                            .setSkySettings(
                                render::SkySettings{2.0F, std::numbers::pi_v<float> * 0.5F, true})
                            .has_value());
                captureOne(session, out.skySettingsUpdated);
                REQUIRE(out.skySettingsUpdated.gbuffer[7].hdrColor.has_value());
                CHECK(
                    (*out.skySettingsUpdated.gbuffer[7].hdrColor)[1] >
                    (*out.skySettingsUpdated.gbuffer[7].hdrColor)[0] + 2.0F);
                REQUIRE(session.setSkySettings(render::SkySettings{1.0F, 0.F, true}).has_value());
            }

            // 10. 8-channel Debug Views: Emissive & AmbientOcclusion.
            REQUIRE(session.setDebugView(render::DebugViewMode::Emissive).has_value());
            captureOne(session, out.emissiveView);
            const auto emOnQuad = samplePixelRgb(out.emissiveView, 0.3242F, 0.6500F);
            const auto emOnNonEm = samplePixelRgb(out.emissiveView, 0.5000F, 0.6500F);
            CHECK(emOnQuad[1] > 180);
            CHECK(emOnNonEm[0] == 0);
            CHECK(emOnNonEm[1] == 0);
            CHECK(emOnNonEm[2] == 0);

            REQUIRE(session.setDebugView(render::DebugViewMode::AmbientOcclusion).has_value());
            captureOne(session, out.aoView);
            const auto aoLowPx = samplePixelRgb(out.aoView, 0.3242F, 0.6500F);
            const auto aoFullPx = samplePixelRgb(out.aoView, 0.5000F, 0.6500F);
            const auto aoBgPx = samplePixelRgb(out.aoView, 0.0500F, 0.0500F);
            CHECK(aoFullPx[0] > aoLowPx[0] + 60);
            CHECK(aoBgPx[0] == 0);
            REQUIRE(session.setDebugView(render::DebugViewMode::Final).has_value());

            // 11. Runtime material editing: SharedMaterial vs InstanceOverride + multi-field atomic
            //     rejection.
            {
                const auto matA = session.findNodeMaterial(101u);
                const auto matB = session.findNodeMaterial(102u);
                REQUIRE(matA.has_value());
                REQUIRE(matB.has_value());
                CHECK(matA->materialId == matB->materialId);
                CHECK(matA->affectedInstanceCount == 2u);
                CHECK_FALSE(matA->isInstanceOverride);

                // Multi-field edit with one invalid field (NaN roughness) fails atomically.
                const std::uint64_t revBefore = session.sceneOutline().revision;
                const std::uint64_t outlineBuildsBefore = session.sceneOutlineBuildCount();
                runtime::MaterialEditRequest badEdit{
                    matA->sceneGeneration,
                    101u,
                    matA->materialId,
                    runtime::MaterialEditScope::SharedMaterial,
                    matA->parameters};
                badEdit.parameters.baseColorFactor = {0.1F, 0.9F, 0.2F, 1.F};
                badEdit.parameters.roughnessFactor = std::numeric_limits<float>::quiet_NaN();
                CHECK_FALSE(session.updateNodeMaterial(badEdit).has_value());
                CHECK(session.sceneOutline().revision == revBefore);
                CHECK(session.sceneOutlineBuildCount() == outlineBuildsBefore);
                CHECK(session.findNodeMaterial(101u)->parameters == matA->parameters);

                // SharedMaterial edit turns BOTH 101 and 102 red without rebuilding SceneOutline.
                runtime::MaterialEditRequest sharedEdit{
                    matA->sceneGeneration,
                    101u,
                    matA->materialId,
                    runtime::MaterialEditScope::SharedMaterial,
                    matA->parameters};
                sharedEdit.parameters.baseColorFactor = {0.9F, 0.1F, 0.1F, 1.F};
                REQUIRE(session.updateNodeMaterial(sharedEdit).has_value());
                CHECK(session.sceneOutline().revision == revBefore);
                CHECK(session.sceneOutlineBuildCount() == outlineBuildsBefore);
                CHECK(session.lastWorldUpdateStats().geometryBytes == 0);
                CHECK(session.lastWorldUpdateStats().textureBytes == 0);
                captureOne(session, out.sharedEditFrame);
                CHECK(session.lastWorldUpdateStats().mainInstanceBytes == 0);
                CHECK(session.lastWorldUpdateStats().shadowInstanceBytes == 0);
                CHECK(session.lastWorldUpdateStats().materialBytes == 128);
                CHECK(out.sharedEditFrame.gbuffer[4].baseColor[0] > 0.85F);
                CHECK(out.sharedEditFrame.gbuffer[5].baseColor[0] > 0.85F);

                // InstanceOverride on 102 turns ONLY 102 blue while 101 remains red!
                runtime::MaterialEditRequest ovEdit{
                    matA->sceneGeneration,
                    102u,
                    matA->materialId,
                    runtime::MaterialEditScope::InstanceOverride,
                    sharedEdit.parameters};
                ovEdit.parameters.baseColorFactor = {0.1F, 0.1F, 0.9F, 1.F};
                auto ovSnap = session.updateNodeMaterial(ovEdit);
                REQUIRE(ovSnap.has_value());
                CHECK(ovSnap->isInstanceOverride);
                CHECK(ovSnap->materialId != matA->materialId);
                CHECK(ovSnap->affectedInstanceCount == 1u);
                CHECK(session.sceneOutline().revision == revBefore);
                CHECK(session.sceneOutlineBuildCount() == outlineBuildsBefore);
                captureOne(session, out.overrideEditFrame);
                CHECK(out.overrideEditFrame.gbuffer[4].baseColor[0] > 0.85F);
                CHECK(out.overrideEditFrame.gbuffer[4].baseColor[2] < 0.20F);
                CHECK(out.overrideEditFrame.gbuffer[5].baseColor[2] > 0.85F);
                CHECK(out.overrideEditFrame.gbuffer[5].baseColor[0] < 0.20F);
            }

            // Delta hierarchy edits exercise both frame slots through the product entry.
            {
                REQUIRE(session.setNodeParent(101u, 500u, ar::scene::ReparentMode::KeepWorld));
                REQUIRE(session.setNodeParent(102u, 500u, ar::scene::ReparentMode::KeepWorld));
                auto parent = session.findSceneNode(500u);
                REQUIRE(parent);
                ar::scene::Transform original{parent->position, parent->rotation, parent->scale};
                render::FrameScreenshot before{}, warm{}, movedSlow{}, restored{};
                captureOne(session, before);
                captureOne(session, warm);
                auto changed = original;
                changed.position[0] += .25F;
                REQUIRE(session.setNodeTransform(500u, changed));
                CHECK(session.lastWorldUpdateStats().geometryBytes == 0);
                CHECK(session.lastWorldUpdateStats().textureBytes == 0);
                captureOne(session, out.deltaMoved);
                CHECK(session.lastWorldUpdateStats().mainInstanceBytes == 2u * 160u);
                CHECK(session.lastWorldUpdateStats().shadowInstanceBytes == 160u);
                CHECK(session.lastWorldUpdateStats().materialBytes == 0);
                captureOne(session, movedSlow);
                CHECK(session.lastWorldUpdateStats().mainInstanceBytes == 2u * 160u);
                CHECK(out.deltaMoved.rgba != before.rgba);
                CHECK(out.deltaMoved.rgba == movedSlow.rgba);
                CHECK_FALSE(session.setNodeParent(500u, 101u));
                REQUIRE(session.setNodeTransform(500u, original));
                captureOne(session, restored);
                CHECK(restored.rgba == before.rgba);
                REQUIRE(session.setNodeVisibility(101u, false, true));
                captureOne(session, warm);
                REQUIRE(session.setNodeVisibility(101u, true, true));
                CHECK(session.lastWorldUpdateStats().geometryBytes == 0);
                CHECK(session.lastWorldUpdateStats().textureBytes == 0);
                captureOne(session, warm);
                // A node absent from the prepared world must use the full resource path first.
                REQUIRE(session.setNodeVisibility(600u, true, false));
                captureOne(session, warm);
                REQUIRE(session.setNodeVisibility(600u, false, false));
                captureOne(session, warm);
            }

            // 12. Async environment resilience: double request (newest wins), corrupt/non-hdr
            //     failure, GPU upload rollback, scene-switch cancel, and in-flight close join.
            {
                runtime::EnvironmentRequest req1{};
                req1.kind = runtime::EnvironmentSourceKind::HdrFile;
                req1.hdrPath = fs::path("sky_dir.hdr");
                req1.bakeSettings = fastBake;
                req1.applySkySettings = render::SkySettings{1.0F, 0.F, true};

                runtime::EnvironmentRequest req2{};
                req2.kind = runtime::EnvironmentSourceKind::HdrFile;
                req2.hdrPath = fs::path("sky_warm.hdr");
                req2.bakeSettings = fastBake;
                req2.bakeSettings.specularExtent = 16u;
                req2.bakeSettings.specularMipCount = 3u; // Non-default (< 5) exercised live on GPU
                req2.applySkySettings = render::SkySettings{1.0F, 0.F, true};

                auto id1 = session.requestEnvironment(req1);
                auto id2 = session.requestEnvironment(req2);
                REQUIRE(id1.has_value());
                REQUIRE(id2.has_value());
                CHECK(*id2 > *id1);
                const auto st2 = waitForEnv(session, *id2);
                REQUIRE(st2.state == runtime::EnvironmentLoadState::Applied);
                CHECK(st2.activeRequestId == *id2);
                CHECK(st2.sourceLabel == "sky_warm.hdr");
                render::FrameScreenshot warm3MipFrame{};
                captureOne(session, warm3MipFrame);
                const std::string warmIdentity = st2.activeIdentity;

                // Same-path HDR Reload gets a new immutable CPU version; uppercase extension
                // and explicitly selected absolute files outside the configured root stay valid.
                auto live = req2;
                live.hdrPath = "sky_live.HDR";
                writeBinary(assetRoot / live.hdrPath, dirHdr.data(), dirHdr.size());
                auto liveId = session.requestEnvironment(live);
                REQUIRE(liveId);
                const auto liveFirst = waitForEnv(session, *liveId);
                REQUIRE(liveFirst.state == runtime::EnvironmentLoadState::Applied);
                CHECK(liveFirst.activeAssetVersion > 0);
                writeBinary(assetRoot / live.hdrPath, warmHdr.data(), warmHdr.size());
                liveId = session.requestEnvironment(live);
                REQUIRE(liveId);
                const auto liveSecond = waitForEnv(session, *liveId);
                REQUIRE(liveSecond.state == runtime::EnvironmentLoadState::Applied);
                CHECK(liveSecond.activeAssetVersion > liveFirst.activeAssetVersion);
                CHECK(liveSecond.activeIdentity != liveFirst.activeIdentity);
                CHECK(liveSecond.activeIdentity == warmIdentity);
                render::FrameScreenshot reloaded;
                captureOne(session, reloaded);
                CHECK(reloaded.rgba == warm3MipFrame.rgba);
                live.hdrPath = fs::absolute(root / "external.HDR");
                writeBinary(live.hdrPath, warmHdr.data(), warmHdr.size());
                liveId = session.requestEnvironment(live);
                REQUIRE(liveId);
                const auto external = waitForEnv(session, *liveId);
                REQUIRE(external.state == runtime::EnvironmentLoadState::Applied);
                CHECK(external.activeAssetVersion > 0);
                CHECK(external.activeIdentity == warmIdentity);
                const auto activeVersion = external.activeAssetVersion;

                // Asset delivery can succeed while baking fails; GPU/active version stay old.
                auto badBake = req2;
                badBake.bakeSettings.diffuseExtent = 0;
                auto badBakeId = session.requestEnvironment(badBake);
                REQUIRE(badBakeId);
                const auto bakeFailed = waitForEnv(session, *badBakeId);
                CHECK(bakeFailed.state == runtime::EnvironmentLoadState::Failed);
                CHECK(bakeFailed.errorStage == "bake");
                CHECK(bakeFailed.activeAssetVersion == activeVersion);
                CHECK(bakeFailed.activeIdentity == warmIdentity);

                // Non-.hdr rejected synchronously; active environment preserved.
                runtime::EnvironmentRequest badExt{};
                badExt.kind = runtime::EnvironmentSourceKind::HdrFile;
                badExt.hdrPath = fs::path("white.png");
                const auto beforeRejected = session.environmentStatus();
                auto rejected = session.requestEnvironment(badExt);
                REQUIRE_FALSE(rejected);
                CHECK(rejected.error().message.find(".hdr") != std::string::npos);
                CHECK(session.environmentStatus() == beforeRejected);

                // Corrupt .hdr fails in worker decode; active environment preserved.
                runtime::EnvironmentRequest corruptReq{};
                corruptReq.kind = runtime::EnvironmentSourceKind::HdrFile;
                corruptReq.hdrPath = fs::path("sky_corrupt.hdr");
                corruptReq.bakeSettings = fastBake;
                auto corruptId = session.requestEnvironment(corruptReq);
                REQUIRE(corruptId.has_value());
                const auto corruptSt = waitForEnv(session, *corruptId);
                CHECK(corruptSt.state == runtime::EnvironmentLoadState::Failed);
                CHECK(corruptSt.errorStage == "decode");
                CHECK(corruptSt.activeIdentity == warmIdentity);
                CHECK(corruptSt.activeAssetVersion == activeVersion);

                // Injected GPU upload rollback fails cleanly and keeps warmIdentity active.
                runtime::EnvironmentRequest rbReq = req1;
                rbReq.verifyUploadRollback = true;
                auto rbId = session.requestEnvironment(rbReq);
                REQUIRE(rbId.has_value());
                const auto rbSt = waitForEnv(session, *rbId);
                CHECK(rbSt.state == runtime::EnvironmentLoadState::Failed);
                CHECK(rbSt.errorStage == "upload");
                CHECK(rbSt.activeIdentity == warmIdentity);
                CHECK(rbSt.activeAssetVersion == activeVersion);
                render::FrameScreenshot afterRollback;
                captureOne(session, afterRollback);
                CHECK(afterRollback.rgba == warm3MipFrame.rgba);

                // Scene-switch cancels in-flight bake and never publishes stale result.
                runtime::EnvironmentRequest heavyReq = req1;
                heavyReq.bakeSettings.diffuseSamples = 256u;
                heavyReq.bakeSettings.specularSamples = 256u;
                heavyReq.bakeSettings.skyboxExtent = 64u;
                auto staleId = session.requestEnvironment(heavyReq);
                REQUIRE(staleId.has_value());
                REQUIRE(session.openStaticScene(altScenePath).has_value());
                std::this_thread::sleep_for(std::chrono::milliseconds(40));
                static_cast<void>(session.pollEnvironmentUpdates());
                CHECK(session.environmentStatus().activeRequestId != *staleId);

                // Submit another in-flight request and immediately close() -> must join cleanly.
                auto closingId = session.requestEnvironment(heavyReq);
                REQUIRE(closingId.has_value());
            }

            const auto closed = session.close();
            REQUIRE(closed.result == core::ResultKind::Success);
            REQUIRE(closed.resourcesReleased);

            std::ifstream events(root / ("diag-" + runId) / runId / "events.jsonl");
            REQUIRE(events.good());
            for (std::string line; std::getline(events, line);) {
                const auto entry = Json::parse(line);
                INFO(entry.value("message", std::string{}));
                CHECK(entry.at("event_id").get<std::string>() != "rhi.validation.error");
            }
        }

        // --- Deterministic synchronous workerCount == 0 parity session ---
        {
            const std::string runId = "e1a-sync0-" + label;
            auto started = runtime::RuntimeSession::start(makeSessionConfig(runId, 0u));
            REQUIRE(started.has_value());
            auto& session = **started;

            REQUIRE(session.openStaticScene(mainScenePath).has_value());
            runtime::EnvironmentRequest invalid{};
            invalid.kind = runtime::EnvironmentSourceKind::HdrFile;
            invalid.hdrPath = "white.png";
            const auto idle = session.environmentStatus();
            CHECK_FALSE(session.requestEnvironment(invalid));
            CHECK(session.environmentStatus() == idle);
            runtime::EnvironmentRequest dirReq{};
            dirReq.kind = runtime::EnvironmentSourceKind::HdrFile;
            dirReq.hdrPath = fs::path("sky_dir.hdr");
            dirReq.bakeSettings = fastBake;
            dirReq.applySkySettings = render::SkySettings{1.0F, 0.F, true};
            auto dirId = session.requestEnvironment(dirReq);
            REQUIRE(dirId.has_value());
            const auto acceptedState = session.environmentStatus();
            REQUIRE(acceptedState.state == runtime::EnvironmentLoadState::Loading);
            CHECK(acceptedState.latestRequestId == *dirId);
            CHECK_FALSE(session.requestEnvironment(invalid)); // B validation rejected, A untouched.
            CHECK(session.environmentStatus() == acceptedState);
            auto refusedCandidate = dirReq;
            refusedCandidate.hdrPath = fs::absolute(root / "missing-hdr-root" / "sky.hdr");
            REQUIRE_FALSE(fs::exists(refusedCandidate.hdrPath.parent_path()));
            CHECK_FALSE(session.requestEnvironment(refusedCandidate)); // begin() rejects its root.
            CHECK(session.environmentStatus() == acceptedState);
            // With workerCount == 0, one owner poll delivers the asset, bakes and publishes.
            REQUIRE(session.pollEnvironmentUpdates());
            REQUIRE(session.environmentStatus().state == runtime::EnvironmentLoadState::Applied);

            captureOne(session, out.syncWorkerFrame);
            CHECK(out.syncWorkerFrame.rgba == out.pbrAndSky.rgba);

            // Procedural environments use the same bake/publication coordinator, without
            // pretending to be a file-backed CPU asset version.
            runtime::EnvironmentRequest preset{};
            preset.preset = render::EnvironmentPreset::Constant;
            preset.bakeSettings = fastBake;
            auto presetId = session.requestEnvironment(preset);
            REQUIRE(presetId);
            REQUIRE(session.pollEnvironmentUpdates());
            CHECK(session.environmentStatus().state == runtime::EnvironmentLoadState::Applied);
            CHECK(session.environmentStatus().activeRequestId == *presetId);
            CHECK(session.environmentStatus().activeAssetVersion == 0u);
            CHECK(session.environmentStatus().sourceLabel == "preset:constant");

            // A rejected B must not hide Loading from the scene-switch cancellation path.
            auto cancelled = session.requestEnvironment(dirReq);
            REQUIRE(cancelled);
            REQUIRE(session.environmentStatus().state == runtime::EnvironmentLoadState::Loading);
            CHECK_FALSE(session.requestEnvironment(invalid));
            REQUIRE(session.openStaticScene(altScenePath));
            CHECK(session.environmentStatus().state == runtime::EnvironmentLoadState::Cancelled);
            CHECK_FALSE(session.pollEnvironmentUpdates());
            CHECK(session.environmentStatus().activeRequestId == *presetId);

            const auto closed = session.close();
            REQUIRE(closed.result == core::ResultKind::Success);
            REQUIRE(closed.resourcesReleased);
        }

        return out;
    };

    const ParityFrames setRun = runPath(false, "set");
    if (supportsHeap) {
        const ParityFrames heapRun = runPath(true, "heap");
        CHECK(heapRun.pbrAndSky.rgba == setRun.pbrAndSky.rgba);
        CHECK(heapRun.deltaMoved.rgba == setRun.deltaMoved.rgba);
        CHECK(heapRun.translatedSky.rgba == setRun.translatedSky.rgba);
        CHECK(heapRun.rotatedSky.rgba == setRun.rotatedSky.rgba);
        CHECK(heapRun.skySettingsUpdated.rgba == setRun.skySettingsUpdated.rgba);
        CHECK(heapRun.emissiveView.rgba == setRun.emissiveView.rgba);
        CHECK(heapRun.aoView.rgba == setRun.aoView.rgba);
        CHECK(heapRun.sharedEditFrame.rgba == setRun.sharedEditFrame.rgba);
        CHECK(heapRun.overrideEditFrame.rgba == setRun.overrideEditFrame.rgba);
        CHECK(heapRun.syncWorkerFrame.rgba == setRun.syncWorkerFrame.rgba);
    }
}

TEST_CASE("Empty frame backend is rejected before publication", "[sample-skybox-and-pbr-parity]") {
    runtime::detail::FrameCoordinator frames;
    runtime::detail::SceneCoordinator scenes;
    runtime::detail::AssetCoordinator assets;
    runtime::RuntimeConfig config;
    config.window = ar::platform::WindowConfig{64, 64, "backend guard", false};
    REQUIRE(frames.openWindow(config, config.query));
    // On the old implementation this throws before the eventual null dereference.
    // A missing backend must not publish scene/environment candidates at all.
    const auto result = frames.presentFrame(
        {},
        scenes,
        assets,
        [] { throw std::runtime_error("publication reached without a backend"); },
        runtime::PresentFrameRequest{
            .screenshot = nullptr,
            .overlay = nullptr,
            .pollPolicy = runtime::EventPollPolicy::AlreadyPolled,
        });
    REQUIRE_FALSE(result);
    CHECK(result.error().category == core::ErrorCategory::InvalidState);
    CHECK(result.error().message.find("backend") != std::string::npos);
    CHECK_FALSE(frames.error());
    frames.closeWindow({});
}

TEST_CASE("Environment path rejection preserves accepted state", "[sample-skybox-and-pbr-parity]") {
    auto jobs = core::JobSystem::create({});
    REQUIRE(jobs);
    runtime::RuntimeConfig config;
    config.staticAssetRoot = fs::path{};
    config.query.deferredLighting.emplace();
    config.query.deferredLighting->environmentLighting = true;
    runtime::detail::AssetCoordinator assets;
    runtime::detail::SceneCoordinator scenes;
    assets.initialize(config, jobs->get(), nullptr);
    runtime::EnvironmentRequest request;
    request.kind = runtime::EnvironmentSourceKind::HdrFile;
    request.hdrPath = "sky.HDR";
    const auto initial = assets.status();
    const auto emptyRoot = assets.requestEnvironment(request);
    REQUIRE_FALSE(emptyRoot);
    CHECK(emptyRoot.error().message.find("configured asset root") != std::string::npos);
    CHECK(assets.status() == initial);
    request.hdrPath = fs::path(u8"sky.\U0001F680");
    const auto unicodeExtension = assets.requestEnvironment(request);
    REQUIRE_FALSE(unicodeExtension);
    CHECK(unicodeExtension.error().message.find(".hdr extension") != std::string::npos);
    CHECK(assets.status() == initial);
    assets.close(scenes);
}
