#include "runtime/PresentationTypes.h"
#include "BenchmarkRun.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iomanip>
#include <limits>
#include <numbers>
#include <numeric>
#include <set>
#include <sstream>
#include <system_error>
#include <unordered_map>
#include <utility>

#include <nlohmann/json.hpp>

#include "core/BuildInfo.h"
#include "render/lighting/EnvironmentLighting.h"
#include "runtime/RuntimeSession.h"

namespace ar::app {
namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;

std::string pathToUtf8(const fs::path& path) {
    const auto text = path.u8string();
    return std::string(text.begin(), text.end());
}

std::string_view presentModeName(runtime::PresentMode mode) noexcept {
    switch (mode) {
    case runtime::PresentMode::Fifo:
        return "fifo";
    case runtime::PresentMode::Mailbox:
        return "mailbox";
    case runtime::PresentMode::Immediate:
        return "immediate";
    }
    return "fifo";
}

std::string_view cullModeName(runtime::StaticCullMode mode) noexcept {
    return mode == runtime::StaticCullMode::CpuFrustum ? "cpu" : "gpu";
}

std::string_view cameraPathName(BenchmarkCameraPath path) noexcept {
    switch (path) {
    case BenchmarkCameraPath::Sweep:
        return "sweep";
    case BenchmarkCameraPath::Static:
        return "static";
    case BenchmarkCameraPath::Strafe:
        return "strafe";
    case BenchmarkCameraPath::Advance:
        return "advance";
    case BenchmarkCameraPath::CornerReveal:
        return "corner_reveal";
    }
    return "sweep";
}

std::string_view captureModeName(BenchmarkCaptureMode mode) noexcept {
    switch (mode) {
    case BenchmarkCaptureMode::Final:
        return "final";
    case BenchmarkCaptureMode::AoFiltered:
        return "ao_filtered";
    case BenchmarkCaptureMode::AoRaw:
        return "ao_raw";
    case BenchmarkCaptureMode::AoTemporal:
        return "ao_temporal";
    case BenchmarkCaptureMode::AoHistoryWeight:
        return "ao_history_weight";
    case BenchmarkCaptureMode::AoRejectReason:
        return "ao_reject_reason";
    case BenchmarkCaptureMode::SharpenDelta:
        return "sharpen_delta";
    case BenchmarkCaptureMode::SharpenContrast:
        return "sharpen_contrast";
    }
    return "final";
}

std::string_view sharpenModeName(render::SharpenMode mode) noexcept {
    switch (mode) {
    case render::SharpenMode::Off:
        return "off";
    case render::SharpenMode::UnsharpMask:
        return "unsharp";
    case render::SharpenMode::Cas:
        return "cas";
    case render::SharpenMode::Rcas:
        return "rcas";
    }
    return "off";
}

std::string_view environmentPresetName(render::EnvironmentPreset preset) noexcept {
    return preset == render::EnvironmentPreset::Constant ? "constant" : "directional";
}

std::string_view gtaoSamplingName(render::GtaoSampling sampling) noexcept {
    switch (sampling) {
    case render::GtaoSampling::Baseline32:
        return "baseline32";
    case render::GtaoSampling::Balanced18:
        return "balanced18";
    case render::GtaoSampling::Radial16:
        return "radial16";
    }
    return "baseline32";
}

std::string_view gtaoDepthBackendName(render::GtaoDepthBackend backend) noexcept {
    return backend == render::GtaoDepthBackend::Compute ? "compute" : "raster";
}

std::string_view gtaoEvalBackendName(render::GtaoEvalBackend backend) noexcept {
    return backend == render::GtaoEvalBackend::Compute ? "compute" : "fragment";
}

std::string_view gtaoBlurBackendName(render::GtaoBlurBackend backend) noexcept {
    switch (backend) {
    case render::GtaoBlurBackend::Fragment:
        return "fragment";
    case render::GtaoBlurBackend::ComputeDirect:
        return "compute_direct";
    case render::GtaoBlurBackend::ComputeShared8:
        return "compute_shared8";
    case render::GtaoBlurBackend::ComputeShared16:
        return "compute_shared16";
    }
    return "fragment";
}

std::string_view gtaoThicknessModeName(render::GtaoThicknessMode mode) noexcept {
    switch (mode) {
    case render::GtaoThicknessMode::None:
        return "none";
    case render::GtaoThicknessMode::FlowerDecay:
        return "flower_decay";
    case render::GtaoThicknessMode::XeGtaoCompensation:
        return "xegtao_comp";
    }
    return "none";
}

std::string_view toneMapModeName(render::ToneMapMode mode) noexcept {
    switch (mode) {
    case render::ToneMapMode::ACES:
        return "aces";
    case render::ToneMapMode::AgX:
        return "agx";
    case render::ToneMapMode::Reinhard:
        return "reinhard";
    case render::ToneMapMode::Neutral:
        return "neutral";
    }
    return "aces";
}

std::string_view shadowModeName(render::DirectionalShadowMode mode) noexcept {
    switch (mode) {
    case render::DirectionalShadowMode::Off:
        return "off";
    case render::DirectionalShadowMode::Single:
        return "single";
    case render::DirectionalShadowMode::Csm:
        return "csm";
    }
    return "single";
}

std::string_view shadowSplitModeName(render::ShadowSplitMode mode) noexcept {
    switch (mode) {
    case render::ShadowSplitMode::Fixed:
        return "fixed";
    case render::ShadowSplitMode::AdaptiveRange:
        return "adaptive";
    }
    return "fixed";
}

std::string_view occlusionModeName(render::OcclusionCullingMode mode) noexcept {
    switch (mode) {
    case render::OcclusionCullingMode::FrustumOnly:
        return "frustum";
    case render::OcclusionCullingMode::DepthPrepass:
        return "prepass";
    case render::OcclusionCullingMode::HzbCurrentFrame:
        return "hzb";
    case render::OcclusionCullingMode::HzbTwoPass:
        return "hzb_twopass";
    }
    return "frustum";
}

std::array<float, 3>
rotateByQuat(const std::array<float, 4>& q, const std::array<float, 3>& v) noexcept {
    // q = [x, y, z, w]
    const float tx = 2.F * (q[1] * v[2] - q[2] * v[1]);
    const float ty = 2.F * (q[2] * v[0] - q[0] * v[2]);
    const float tz = 2.F * (q[0] * v[1] - q[1] * v[0]);
    return {
        v[0] + q[3] * tx + (q[1] * tz - q[2] * ty),
        v[1] + q[3] * ty + (q[2] * tx - q[0] * tz),
        v[2] + q[3] * tz + (q[0] * ty - q[1] * tx),
    };
}

void appendBe32(std::string& dst, std::uint32_t value) {
    dst.push_back(static_cast<char>((value >> 24u) & 0xFFu));
    dst.push_back(static_cast<char>((value >> 16u) & 0xFFu));
    dst.push_back(static_cast<char>((value >> 8u) & 0xFFu));
    dst.push_back(static_cast<char>(value & 0xFFu));
}

std::uint32_t crc32Bytes(std::string_view bytes) noexcept {
    std::uint32_t crc = 0xFFFFFFFFu;
    for (unsigned char b : bytes) {
        crc ^= static_cast<std::uint32_t>(b);
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc & 1u) != 0u ? ((crc >> 1u) ^ 0xEDB88320u) : (crc >> 1u);
        }
    }
    return ~crc;
}

void appendPngChunk(std::string& out, std::string_view type, std::string_view payload) {
    appendBe32(out, static_cast<std::uint32_t>(payload.size()));
    const std::size_t typeOffset = out.size();
    out.append(type);
    out.append(payload);
    const std::uint32_t crc =
        crc32Bytes(std::string_view(out.data() + typeOffset, type.size() + payload.size()));
    appendBe32(out, crc);
}

std::expected<void, std::string>
writeFileAtomic(const fs::path& destination, std::string_view data);

std::expected<void, std::string>
writePngAtomic(const fs::path& destination, const runtime::FrameScreenshot& image) {
    if (image.width == 0u || image.height == 0u ||
        image.rgba.size() < static_cast<std::size_t>(image.width) * image.height * 4u) {
        return std::unexpected("invalid screenshot buffer for PNG export");
    }

    const std::size_t rowBytes = static_cast<std::size_t>(image.width) * 4u;
    std::string rawScanlines;
    rawScanlines.reserve(static_cast<std::size_t>(image.height) * (rowBytes + 1u));
    for (std::uint32_t y = 0u; y < image.height; ++y) {
        rawScanlines.push_back('\0'); // PNG filter type 0 (None)
        const auto* row = reinterpret_cast<const char*>(image.rgba.data() + y * rowBytes);
        rawScanlines.append(row, rowBytes);
    }

    // Minimal standards-compliant uncompressed zlib stream (RFC 1950 + RFC 1951 stored blocks).
    std::string zlibStream;
    zlibStream.reserve(rawScanlines.size() + (rawScanlines.size() / 65535u + 2u) * 5u + 6u);
    zlibStream.push_back(static_cast<char>(0x78u));
    zlibStream.push_back(static_cast<char>(0x01u));

    std::uint32_t adlerA = 1u;
    std::uint32_t adlerB = 0u;
    std::size_t offset = 0u;
    while (offset < rawScanlines.size()) {
        const std::size_t blockLen =
            (std::min)(static_cast<std::size_t>(65535u), rawScanlines.size() - offset);
        const bool isFinal = (offset + blockLen) == rawScanlines.size();
        const auto len16 = static_cast<std::uint16_t>(blockLen);
        const auto nlen16 = static_cast<std::uint16_t>(~len16);
        zlibStream.push_back(static_cast<char>(isFinal ? 0x01u : 0x00u));
        zlibStream.push_back(static_cast<char>(len16 & 0xFFu));
        zlibStream.push_back(static_cast<char>((len16 >> 8u) & 0xFFu));
        zlibStream.push_back(static_cast<char>(nlen16 & 0xFFu));
        zlibStream.push_back(static_cast<char>((nlen16 >> 8u) & 0xFFu));
        zlibStream.append(rawScanlines.data() + offset, blockLen);
        for (std::size_t i = 0u; i < blockLen; ++i) {
            adlerA = (adlerA + static_cast<unsigned char>(rawScanlines[offset + i])) % 65521u;
            adlerB = (adlerB + adlerA) % 65521u;
        }
        offset += blockLen;
    }
    appendBe32(zlibStream, (adlerB << 16u) | adlerA);

    std::string png;
    png.reserve(zlibStream.size() + 64u);
    static constexpr std::array<unsigned char, 8> kPngSig{
        0x89u, 0x50u, 0x4Eu, 0x47u, 0x0Du, 0x0Au, 0x1Au, 0x0Au};
    png.append(reinterpret_cast<const char*>(kPngSig.data()), kPngSig.size());

    std::string ihdr;
    ihdr.reserve(13u);
    appendBe32(ihdr, image.width);
    appendBe32(ihdr, image.height);
    ihdr.push_back(8); // bit depth
    ihdr.push_back(6); // color type RGBA
    ihdr.push_back(0); // compression
    ihdr.push_back(0); // filter
    ihdr.push_back(0); // interlace
    appendPngChunk(png, "IHDR", ihdr);
    appendPngChunk(png, "IDAT", zlibStream);
    appendPngChunk(png, "IEND", {});
    return writeFileAtomic(destination, png);
}

std::string formatVulkanApi(std::uint32_t version) {
    const std::uint32_t major = (version >> 22) & 0x7Fu;
    const std::uint32_t minor = (version >> 12) & 0x3FFu;
    const std::uint32_t patch = version & 0xFFFu;
    return std::to_string(major) + "." + std::to_string(minor) + "." + std::to_string(patch);
}

std::expected<void, std::string>
writeFileAtomic(const fs::path& destination, std::string_view data) {
    std::error_code err;
    if (destination.has_parent_path()) {
        fs::create_directories(destination.parent_path(), err);
        if (err) {
            return std::unexpected(
                "failed to create output directory: " + pathToUtf8(destination.parent_path()));
        }
    }
    const fs::path tempPath =
        destination.parent_path() /
        (destination.filename().string() + ".tmp." +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    {
        std::ofstream out(tempPath, std::ios::binary | std::ios::trunc);
        if (!out) {
            return std::unexpected("failed to open temp file for writing: " + pathToUtf8(tempPath));
        }
        out.write(data.data(), static_cast<std::streamsize>(data.size()));
        out.flush();
        out.close();
        if (!out.good()) {
            fs::remove(tempPath, err);
            return std::unexpected("failed to write file bytes: " + pathToUtf8(destination));
        }
    }
#ifdef _WIN32
    if (!MoveFileExW(
            tempPath.c_str(),
            destination.c_str(),
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        err = std::error_code(static_cast<int>(GetLastError()), std::system_category());
    }
#else
    fs::rename(tempPath, destination, err);
#endif
    if (err) {
        std::error_code rmErr;
        fs::remove(tempPath, rmErr);
        return std::unexpected(
            "failed to replace benchmark output file " + pathToUtf8(destination) + ": " +
            err.message());
    }
    return {};
}

double linearQuantile(const std::vector<double>& sorted, double q) noexcept {
    if (sorted.empty()) {
        return 0.0;
    }
    if (sorted.size() == 1u) {
        return sorted.front();
    }
    const double pos = std::clamp(q, 0.0, 1.0) * static_cast<double>(sorted.size() - 1u);
    const auto lo = static_cast<std::size_t>(std::floor(pos));
    const auto hi = static_cast<std::size_t>(std::ceil(pos));
    const double frac = pos - static_cast<double>(lo);
    return sorted[lo] * (1.0 - frac) + sorted[hi] * frac;
}

Json metricToJson(const BenchmarkMetricStats& stats, const std::set<std::string>& reasons = {}) {
    Json j{
        {"unit", "ms"},
        {"sample_count", stats.sampleCount},
        {"missing_count", stats.missingCount},
    };
    if (stats.minMs) {
        j["min_ms"] = *stats.minMs;
    } else {
        j["min_ms"] = nullptr;
    }
    if (stats.medianMs) {
        j["median_ms"] = *stats.medianMs;
    } else {
        j["median_ms"] = nullptr;
    }
    if (stats.p95Ms) {
        j["p95_ms"] = *stats.p95Ms;
    } else {
        j["p95_ms"] = nullptr;
    }
    if (stats.maxMs) {
        j["max_ms"] = *stats.maxMs;
    } else {
        j["max_ms"] = nullptr;
    }
    if (stats.meanMs) {
        j["mean_ms"] = *stats.meanMs;
    } else {
        j["mean_ms"] = nullptr;
    }
    if (!reasons.empty()) {
        j["unavailable_reasons"] = Json::array();
        for (const auto& r : reasons) {
            j["unavailable_reasons"].push_back(r);
        }
    }
    return j;
}

std::array<float, 4>
mulQuat(const std::array<float, 4>& a, const std::array<float, 4>& b) noexcept {
    // [x, y, z, w]
    return {
        a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1],
        a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0],
        a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3],
        a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2],
    };
}

std::array<float, 4> normalizeQuat(std::array<float, 4> q) noexcept {
    const float len = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    if (len <= 1e-6F) {
        return {0.F, 0.F, 0.F, 1.F};
    }
    const float inv = 1.F / len;
    return {q[0] * inv, q[1] * inv, q[2] * inv, q[3] * inv};
}

fs::path resolveSpecPath(const std::string& raw, const fs::path& baseDir) {
    fs::path p(std::u8string(raw.begin(), raw.end()));
    if (p.is_relative() && !baseDir.empty()) {
        return baseDir / p;
    }
    return p;
}

} // namespace

std::expected<BenchmarkConfig, std::string>
loadBenchmarkConfig(const fs::path& specPath, const AppPaths& paths) {
    std::ifstream input(specPath, std::ios::binary);
    if (!input) {
        return std::unexpected("could not open benchmark spec: " + pathToUtf8(specPath));
    }
    Json doc;
    try {
        input >> doc;
    } catch (const Json::exception& e) {
        return std::unexpected(std::string("invalid benchmark spec JSON: ") + e.what());
    }
    if (!doc.is_object()) {
        return std::unexpected("benchmark spec root must be a JSON object");
    }

    BenchmarkConfig cfg{};
    const fs::path specDir = specPath.parent_path();
    try {
        if (!doc.contains("version") || !doc.at("version").is_number_unsigned() ||
            doc.at("version").get<std::uint32_t>() != kBenchmarkSpecVersion) {
            return std::unexpected("benchmark spec version must be 1");
        }
        if (!doc.contains("name") || !doc.at("name").is_string() ||
            doc.at("name").get<std::string>().empty()) {
            return std::unexpected("benchmark spec requires a non-empty 'name'");
        }
        cfg.name = doc.at("name").get<std::string>();
        if (doc.contains("preset_version")) {
            cfg.presetVersion = doc.at("preset_version").get<std::string>();
        }
        if (doc.contains("seed")) {
            cfg.seed = doc.at("seed").get<std::uint64_t>();
        }
        if (doc.contains("scene") && doc.contains("asset_root")) {
            cfg.scene = resolveSpecPath(doc.at("scene").get<std::string>(), specDir);
            cfg.assetRoot = resolveSpecPath(doc.at("asset_root").get<std::string>(), specDir);
        } else if (doc.contains("scene") || doc.contains("asset_root")) {
            return std::unexpected(
                "benchmark spec must set both 'scene' and 'asset_root' or neither");
        } else {
            cfg.scene = paths.content / "showroom" / "scene.json";
            cfg.assetRoot = paths.content / "showroom" / "assets";
        }

        const std::string binding = doc.value("binding", std::string("set"));
        if (binding == "set") {
            cfg.descriptorHeap = false;
        } else if (binding == "descriptor_heap" || binding == "heap") {
            cfg.descriptorHeap = true;
        } else {
            return std::unexpected("benchmark spec 'binding' must be 'set' or 'descriptor_heap'");
        }

        const std::string cull = doc.value("cull", std::string("gpu"));
        if (cull == "cpu") {
            cfg.cullMode = runtime::StaticCullMode::CpuFrustum;
        } else if (cull == "gpu") {
            cfg.cullMode = runtime::StaticCullMode::GpuCompute;
        } else {
            return std::unexpected("benchmark spec 'cull' must be 'cpu' or 'gpu'");
        }

        const std::string present = doc.value("present_mode", std::string("immediate"));
        if (present == "fifo") {
            cfg.presentMode = runtime::PresentMode::Fifo;
        } else if (present == "mailbox") {
            cfg.presentMode = runtime::PresentMode::Mailbox;
        } else if (present == "immediate") {
            cfg.presentMode = runtime::PresentMode::Immediate;
        } else {
            return std::unexpected(
                "benchmark spec 'present_mode' must be 'fifo', 'mailbox', or 'immediate'");
        }

        cfg.width = doc.value("width", 1280u);
        cfg.height = doc.value("height", 720u);
        if (cfg.width < 160u || cfg.width > 3840u || cfg.height < 120u || cfg.height > 2160u) {
            return std::unexpected("benchmark spec resolution is out of range");
        }
        cfg.shadows = doc.value("shadows", true);
        cfg.shadowResolution = doc.value("shadow_resolution", 2048u);
        cfg.shadowSettings.mode = cfg.shadows ? render::DirectionalShadowMode::Single
                                              : render::DirectionalShadowMode::Off;
        if (doc.contains("shadow_mode")) {
            const std::string modeStr = doc.at("shadow_mode").get<std::string>();
            if (modeStr == "off") {
                cfg.shadowSettings.mode = render::DirectionalShadowMode::Off;
                cfg.shadows = false;
            } else if (modeStr == "single") {
                cfg.shadowSettings.mode = render::DirectionalShadowMode::Single;
                cfg.shadows = true;
            } else if (modeStr == "csm") {
                cfg.shadowSettings.mode = render::DirectionalShadowMode::Csm;
                cfg.shadows = true;
            } else {
                return std::unexpected(
                    "benchmark spec 'shadow_mode' must be 'off', 'single', or 'csm'");
            }
        }
        if (cfg.shadows && (cfg.shadowResolution < 64u || cfg.shadowResolution > 4096u)) {
            return std::unexpected("benchmark spec 'shadow_resolution' must be in [64, 4096]");
        }
        cfg.shadowSettings.resolution = cfg.shadowResolution;
        if (doc.contains("shadow_max_distance")) {
            cfg.shadowSettings.maxDistance = doc.at("shadow_max_distance").get<float>();
        }
        if (doc.contains("shadow_split_lambda")) {
            cfg.shadowSettings.splitLambda = doc.at("shadow_split_lambda").get<float>();
        }
        if (doc.contains("shadow_cascade_blend")) {
            cfg.shadowSettings.cascadeBlendFraction = doc.at("shadow_cascade_blend").get<float>();
        }
        if (doc.contains("shadow_far_fade")) {
            cfg.shadowSettings.farFadeFraction = doc.at("shadow_far_fade").get<float>();
        }
        if (doc.contains("shadow_normal_bias")) {
            cfg.shadowSettings.csmNormalBiasTexels = doc.at("shadow_normal_bias").get<float>();
        }
        if (doc.contains("shadow_depth_bias")) {
            cfg.shadowSettings.depthBias = doc.at("shadow_depth_bias").get<float>();
        }
        if (doc.contains("shadow_pcf_radius")) {
            cfg.shadowSettings.pcfRadiusTexels = doc.at("shadow_pcf_radius").get<float>();
        }
        if (doc.contains("shadow_visualize_cascades")) {
            cfg.shadowSettings.visualizeCascades = doc.at("shadow_visualize_cascades").get<bool>();
        }
        if (doc.contains("shadow_split_mode")) {
            const std::string spStr = doc.at("shadow_split_mode").get<std::string>();
            if (spStr == "fixed") {
                cfg.shadowSettings.splitMode = render::ShadowSplitMode::Fixed;
            } else if (spStr == "adaptive" || spStr == "adaptive_range") {
                cfg.shadowSettings.splitMode = render::ShadowSplitMode::AdaptiveRange;
            } else {
                return std::unexpected(
                    "benchmark spec 'shadow_split_mode' must be 'fixed' or 'adaptive'");
            }
        }
        if (doc.contains("shadow_adaptive_padding")) {
            cfg.shadowSettings.adaptiveRangePadding =
                doc.at("shadow_adaptive_padding").get<float>();
        }
        if (doc.contains("shadow_adaptive_shrink_rate")) {
            cfg.shadowSettings.adaptiveShrinkRate =
                doc.at("shadow_adaptive_shrink_rate").get<float>();
        }
        if (doc.contains("shadow_adaptive_hysteresis")) {
            cfg.shadowSettings.adaptiveHysteresisFrames =
                doc.at("shadow_adaptive_hysteresis").get<std::uint32_t>();
        }
        if (doc.contains("shadow_debug_view")) {
            const std::string dbgStr = doc.at("shadow_debug_view").get<std::string>();
            if (dbgStr == "none") {
                cfg.shadowSettings.debugView = render::ShadowDebugView::None;
            } else if (dbgStr == "valid_depth_range") {
                cfg.shadowSettings.debugView = render::ShadowDebugView::ValidDepthRange;
            } else if (dbgStr == "cascade_coverage") {
                cfg.shadowSettings.debugView = render::ShadowDebugView::CascadeCoverage;
            } else if (dbgStr == "split_distribution") {
                cfg.shadowSettings.debugView = render::ShadowDebugView::SplitDistribution;
            } else if (dbgStr == "texel_density") {
                cfg.shadowSettings.debugView = render::ShadowDebugView::TexelDensity;
            } else if (dbgStr == "fixed_vs_adaptive") {
                cfg.shadowSettings.debugView = render::ShadowDebugView::FixedVsAdaptive;
            } else {
                return std::unexpected("benchmark spec 'shadow_debug_view' is invalid");
            }
        }
        if (!cfg.shadowSettings.valid()) {
            return std::unexpected("benchmark spec shadow settings are out of valid range");
        }
        cfg.exposureEV = doc.value("exposure_ev", 0.F);
        if (!std::isfinite(cfg.exposureEV) || std::abs(cfg.exposureEV) > 16.F) {
            return std::unexpected("benchmark spec 'exposure_ev' must be in [-16, 16]");
        }
        const std::string envName = doc.value("environment", std::string("directional"));
        if (envName == "directional") {
            cfg.environment = render::EnvironmentPreset::Directional;
        } else if (envName == "constant") {
            cfg.environment = render::EnvironmentPreset::Constant;
        } else {
            return std::unexpected(
                "benchmark spec 'environment' must be 'directional' or 'constant'");
        }

        const std::string pathName = doc.value("camera_path", std::string("sweep"));
        if (pathName == "sweep") {
            cfg.cameraPath = BenchmarkCameraPath::Sweep;
        } else if (pathName == "static") {
            cfg.cameraPath = BenchmarkCameraPath::Static;
        } else if (pathName == "strafe") {
            cfg.cameraPath = BenchmarkCameraPath::Strafe;
        } else if (pathName == "advance") {
            cfg.cameraPath = BenchmarkCameraPath::Advance;
        } else if (pathName == "corner_reveal") {
            cfg.cameraPath = BenchmarkCameraPath::CornerReveal;
        } else {
            return std::unexpected(
                "benchmark spec 'camera_path' must be 'sweep', 'static', 'strafe', 'advance', or "
                "'corner_reveal'");
        }
        if (doc.contains("camera_path_amplitude")) {
            const float amp = doc.at("camera_path_amplitude").get<float>();
            if (!std::isfinite(amp) || amp < 0.F || amp > 100.F) {
                return std::unexpected(
                    "benchmark spec 'camera_path_amplitude' must be finite in [0, 100]");
            }
            cfg.cameraPathAmplitude = amp;
        }
        if (doc.contains("camera")) {
            const auto& camDoc = doc.at("camera");
            if (!camDoc.is_object()) {
                return std::unexpected("benchmark spec 'camera' must be an object");
            }
            render::StaticCamera cam{};
            const auto pos = camDoc.at("position").get<std::array<float, 3>>();
            const auto ori = camDoc.at("orientation").get<std::array<float, 4>>();
            cam.position = pos;
            cam.orientation = normalizeQuat(ori);
            cam.verticalFovRadians = camDoc.value("fov_y", cam.verticalFovRadians);
            cam.nearPlane = camDoc.value("near", cam.nearPlane);
            cam.farPlane = camDoc.value("far", cam.farPlane);
            for (float v : cam.position) {
                if (!std::isfinite(v)) {
                    return std::unexpected("benchmark spec 'camera.position' must be finite");
                }
            }
            for (float v : ori) {
                if (!std::isfinite(v)) {
                    return std::unexpected("benchmark spec 'camera.orientation' must be finite");
                }
            }
            if (!std::isfinite(cam.verticalFovRadians) || cam.verticalFovRadians <= 0.05F ||
                cam.verticalFovRadians >= 3.0F || !std::isfinite(cam.nearPlane) ||
                cam.nearPlane <= 0.F || !std::isfinite(cam.farPlane) ||
                cam.farPlane <= cam.nearPlane) {
                return std::unexpected("benchmark spec 'camera' lens bounds are invalid");
            }
            cfg.cameraOverride = cam;
        }
        if (doc.contains("post_process")) {
            const auto& ppDoc = doc.at("post_process");
            if (!ppDoc.is_object()) {
                return std::unexpected("benchmark spec 'post_process' must be an object");
            }
            if (ppDoc.contains("gtao")) {
                const auto& gtaoDoc = ppDoc.at("gtao");
                if (!gtaoDoc.is_object()) {
                    return std::unexpected("benchmark spec 'post_process.gtao' must be an object");
                }
                auto& g = cfg.postProcess.gtao;
                g.enabled = gtaoDoc.value("enabled", g.enabled);
                g.radiusMeters = gtaoDoc.value("radius_meters", g.radiusMeters);
                g.strength = gtaoDoc.value("strength", g.strength);
                g.falloff = gtaoDoc.value("falloff", g.falloff);
                g.depthMips = gtaoDoc.value("depth_mips", g.depthMips);
                g.smoothDepthLod = gtaoDoc.value("smooth_depth_lod", g.smoothDepthLod);
                g.debugVisualize = gtaoDoc.value("debug_visualize", g.debugVisualize);
                g.debugRaw = gtaoDoc.value("debug_raw", g.debugRaw);
                if (gtaoDoc.contains("sampling")) {
                    const std::string samplingStr = gtaoDoc.at("sampling").get<std::string>();
                    if (samplingStr == "baseline32" || samplingStr == "32") {
                        g.sampling = render::GtaoSampling::Baseline32;
                    } else if (samplingStr == "balanced18" || samplingStr == "18") {
                        g.sampling = render::GtaoSampling::Balanced18;
                    } else if (samplingStr == "radial16" || samplingStr == "16") {
                        g.sampling = render::GtaoSampling::Radial16;
                    } else {
                        return std::unexpected(
                            "benchmark spec 'post_process.gtao.sampling' must be "
                            "'baseline32'/'balanced18'/'radial16'");
                    }
                }
                if (gtaoDoc.contains("depth_backend")) {
                    const std::string backendStr = gtaoDoc.at("depth_backend").get<std::string>();
                    if (backendStr == "raster") {
                        g.depthBackend = render::GtaoDepthBackend::Raster;
                    } else if (backendStr == "compute") {
                        g.depthBackend = render::GtaoDepthBackend::Compute;
                    } else {
                        return std::unexpected(
                            "benchmark spec 'post_process.gtao.depth_backend' must be 'raster' or "
                            "'compute'");
                    }
                }
                if (gtaoDoc.contains("eval_backend")) {
                    const std::string evalStr = gtaoDoc.at("eval_backend").get<std::string>();
                    if (evalStr == "fragment") {
                        g.evalBackend = render::GtaoEvalBackend::Fragment;
                    } else if (evalStr == "compute") {
                        g.evalBackend = render::GtaoEvalBackend::Compute;
                    } else {
                        return std::unexpected(
                            "benchmark spec 'post_process.gtao.eval_backend' must be 'fragment' or "
                            "'compute'");
                    }
                }
                if (gtaoDoc.contains("blur_backend")) {
                    const std::string blurStr = gtaoDoc.at("blur_backend").get<std::string>();
                    if (blurStr == "fragment") {
                        g.blurBackend = render::GtaoBlurBackend::Fragment;
                    } else if (blurStr == "compute_direct") {
                        g.blurBackend = render::GtaoBlurBackend::ComputeDirect;
                    } else if (blurStr == "compute_shared8") {
                        g.blurBackend = render::GtaoBlurBackend::ComputeShared8;
                    } else if (blurStr == "compute_shared16") {
                        g.blurBackend = render::GtaoBlurBackend::ComputeShared16;
                    } else {
                        return std::unexpected(
                            "benchmark spec 'post_process.gtao.blur_backend' must be "
                            "'fragment'/'compute_direct'/'compute_shared8'/'compute_shared16'");
                    }
                }
                if (gtaoDoc.contains("thickness_mode")) {
                    const std::string modeStr = gtaoDoc.at("thickness_mode").get<std::string>();
                    if (modeStr == "none") {
                        g.thicknessMode = render::GtaoThicknessMode::None;
                    } else if (modeStr == "flower_decay") {
                        g.thicknessMode = render::GtaoThicknessMode::FlowerDecay;
                    } else if (modeStr == "xegtao_comp") {
                        g.thicknessMode = render::GtaoThicknessMode::XeGtaoCompensation;
                    } else {
                        return std::unexpected(
                            "benchmark spec 'post_process.gtao.thickness_mode' must be "
                            "'none'/'flower_decay'/'xegtao_comp'");
                    }
                }
                g.thicknessHeuristic = gtaoDoc.value("thickness_heuristic", g.thicknessHeuristic);
                g.maxScreenRadiusPx = gtaoDoc.value("max_screen_radius_px", g.maxScreenRadiusPx);
                g.temporalSampling = gtaoDoc.value("temporal_sampling", g.temporalSampling);
                g.temporalPhasePaused =
                    gtaoDoc.value("temporal_phase_paused", g.temporalPhasePaused);
                if (gtaoDoc.contains("fixed_temporal_phase") &&
                    !gtaoDoc.at("fixed_temporal_phase").is_null()) {
                    g.fixedTemporalPhase = gtaoDoc.at("fixed_temporal_phase").get<std::uint32_t>();
                }
                g.temporalEnabled = gtaoDoc.value("temporal_enabled", g.temporalEnabled);
                g.temporalAdaptiveWeight =
                    gtaoDoc.value("temporal_adaptive_weight", g.temporalAdaptiveWeight);
                g.temporalHistoryWeight =
                    gtaoDoc.value("temporal_history_weight", g.temporalHistoryWeight);
                g.temporalMinHistoryWeight =
                    gtaoDoc.value("temporal_min_history_weight", g.temporalMinHistoryWeight);
                g.temporalVarianceGamma =
                    gtaoDoc.value("temporal_variance_gamma", g.temporalVarianceGamma);
                g.temporalDepthAbsTol =
                    gtaoDoc.value("temporal_depth_abs_tol", g.temporalDepthAbsTol);
                g.temporalDepthRelTol =
                    gtaoDoc.value("temporal_depth_rel_tol", g.temporalDepthRelTol);
                g.temporalVelocityRejectScale =
                    gtaoDoc.value("temporal_velocity_reject_scale", g.temporalVelocityRejectScale);
            }
            if (ppDoc.contains("bloom")) {
                const auto& bloomDoc = ppDoc.at("bloom");
                if (!bloomDoc.is_object()) {
                    return std::unexpected("benchmark spec 'post_process.bloom' must be an object");
                }
                auto& b = cfg.postProcess.bloom;
                b.enabled = bloomDoc.value("enabled", b.enabled);
                b.threshold = bloomDoc.value("threshold", b.threshold);
                b.intensity = bloomDoc.value("intensity", b.intensity);
                b.knee = bloomDoc.value("knee", b.knee);
                b.mipCount = bloomDoc.value("mip_count", b.mipCount);
            }
            if (ppDoc.contains("fxaa")) {
                const auto& fxaaDoc = ppDoc.at("fxaa");
                if (!fxaaDoc.is_object()) {
                    return std::unexpected("benchmark spec 'post_process.fxaa' must be an object");
                }
                auto& f = cfg.postProcess.fxaa;
                f.enabled = fxaaDoc.value("enabled", f.enabled);
                f.contrastThreshold = fxaaDoc.value("contrast_threshold", f.contrastThreshold);
                f.relativeThreshold = fxaaDoc.value("relative_threshold", f.relativeThreshold);
                f.subpixelQuality = fxaaDoc.value("subpixel_quality", f.subpixelQuality);
            }
            if (ppDoc.contains("tone_mapping")) {
                const auto& tmDoc = ppDoc.at("tone_mapping");
                if (!tmDoc.is_object()) {
                    return std::unexpected(
                        "benchmark spec 'post_process.tone_mapping' must be an object");
                }
                if (tmDoc.contains("mode")) {
                    const std::string modeStr = tmDoc.at("mode").get<std::string>();
                    if (modeStr == "aces") {
                        cfg.postProcess.toneMapping.mode = render::ToneMapMode::ACES;
                    } else if (modeStr == "agx") {
                        cfg.postProcess.toneMapping.mode = render::ToneMapMode::AgX;
                    } else if (modeStr == "reinhard") {
                        cfg.postProcess.toneMapping.mode = render::ToneMapMode::Reinhard;
                    } else if (modeStr == "neutral") {
                        cfg.postProcess.toneMapping.mode = render::ToneMapMode::Neutral;
                    } else {
                        return std::unexpected(
                            "benchmark spec 'post_process.tone_mapping.mode' must be "
                            "'aces'/'agx'/'reinhard'/'neutral'");
                    }
                }
            }
            if (ppDoc.contains("aa_mode")) {
                const std::string aaStr = ppDoc.at("aa_mode").get<std::string>();
                if (aaStr == "off") {
                    cfg.postProcess.aaMode = render::AntiAliasingMode::Off;
                    cfg.postProcess.fxaa.enabled = false;
                } else if (aaStr == "fxaa") {
                    cfg.postProcess.aaMode = render::AntiAliasingMode::Fxaa;
                    cfg.postProcess.fxaa.enabled = true;
                } else if (aaStr == "taa") {
                    cfg.postProcess.aaMode = render::AntiAliasingMode::Taa;
                    cfg.postProcess.fxaa.enabled = false;
                } else {
                    return std::unexpected(
                        "benchmark spec 'post_process.aa_mode' must be 'off'/'fxaa'/'taa'");
                }
            }
            if (ppDoc.contains("taa")) {
                const auto& taaDoc = ppDoc.at("taa");
                if (!taaDoc.is_object()) {
                    return std::unexpected("benchmark spec 'post_process.taa' must be an object");
                }
                auto& t = cfg.postProcess.taa;
                if (taaDoc.contains("clip_mode")) {
                    const std::string s = taaDoc.at("clip_mode").get<std::string>();
                    if (s == "none") {
                        t.clipMode = render::TaaClipMode::None;
                    } else if (s == "rgb_clamp") {
                        t.clipMode = render::TaaClipMode::RgbClamp;
                    } else if (s == "ycocg_clamp") {
                        t.clipMode = render::TaaClipMode::YcocgClamp;
                    } else if (s == "ycocg_aabb") {
                        t.clipMode = render::TaaClipMode::YcocgAabbClip;
                    } else if (s == "variance") {
                        t.clipMode = render::TaaClipMode::VarianceClip;
                    } else {
                        return std::unexpected("invalid 'post_process.taa.clip_mode'");
                    }
                }
                if (taaDoc.contains("velocity_dilation")) {
                    const std::string s = taaDoc.at("velocity_dilation").get<std::string>();
                    if (s == "center") {
                        t.velocityDilation = render::TaaVelocityDilation::Center;
                    } else if (s == "cross5") {
                        t.velocityDilation = render::TaaVelocityDilation::Cross5;
                    } else if (s == "box3x3") {
                        t.velocityDilation = render::TaaVelocityDilation::Box3x3;
                    } else {
                        return std::unexpected("invalid 'post_process.taa.velocity_dilation'");
                    }
                }
                if (taaDoc.contains("history_filter")) {
                    const std::string s = taaDoc.at("history_filter").get<std::string>();
                    if (s == "bilinear") {
                        t.historyFilter = render::TaaHistoryFilter::Bilinear;
                    } else if (s == "catmull_rom") {
                        t.historyFilter = render::TaaHistoryFilter::CatmullRom5Tap;
                    } else {
                        return std::unexpected("invalid 'post_process.taa.history_filter'");
                    }
                }
                if (taaDoc.contains("current_filter")) {
                    const std::string s = taaDoc.at("current_filter").get<std::string>();
                    if (s == "bilinear") {
                        t.currentFilter = render::TaaCurrentFilter::Bilinear;
                    } else if (s == "gaussian" || s == "blackman_harris") {
                        t.currentFilter = render::TaaCurrentFilter::Gaussian3x3;
                    } else {
                        return std::unexpected("invalid 'post_process.taa.current_filter'");
                    }
                }
                t.adaptiveWeight = taaDoc.value("adaptive_weight", t.adaptiveWeight);
                t.karisWeighting = taaDoc.value("karis_weighting", t.karisWeighting);
                t.skyRotationReprojection =
                    taaDoc.value("sky_rotation_reprojection", t.skyRotationReprojection);
                t.depthDisocclusion = taaDoc.value("depth_disocclusion", t.depthDisocclusion);
                t.baseHistoryWeight = taaDoc.value("base_history_weight", t.baseHistoryWeight);
                t.minHistoryWeight = taaDoc.value("min_history_weight", t.minHistoryWeight);
                t.varianceGamma = taaDoc.value("variance_gamma", t.varianceGamma);
                t.depthAbsTolerance = taaDoc.value("depth_abs_tolerance", t.depthAbsTolerance);
                t.depthRelTolerance = taaDoc.value("depth_rel_tolerance", t.depthRelTolerance);
                t.velocityRejectionScale =
                    taaDoc.value("velocity_rejection_scale", t.velocityRejectionScale);
                t.reactiveStrength = taaDoc.value("reactive_strength", t.reactiveStrength);
            }
            if (ppDoc.contains("sharpen")) {
                const auto& sharpDoc = ppDoc.at("sharpen");
                if (!sharpDoc.is_object()) {
                    return std::unexpected(
                        "benchmark spec 'post_process.sharpen' must be an object");
                }
                auto& s = cfg.postProcess.sharpen;
                if (sharpDoc.contains("mode")) {
                    const std::string m = sharpDoc.at("mode").get<std::string>();
                    if (m == "off") {
                        s.mode = render::SharpenMode::Off;
                    } else if (m == "unsharp" || m == "unsharp_mask") {
                        s.mode = render::SharpenMode::UnsharpMask;
                    } else if (m == "cas") {
                        s.mode = render::SharpenMode::Cas;
                    } else if (m == "rcas") {
                        s.mode = render::SharpenMode::Rcas;
                    } else {
                        return std::unexpected(
                            "benchmark spec 'post_process.sharpen.mode' must be "
                            "'off'/'unsharp'/'cas'/'rcas'");
                    }
                }
                s.strength = sharpDoc.value("strength", s.strength);
            }
            if (!render::isValidPostProcessSettings(cfg.postProcess)) {
                return std::unexpected(
                    "benchmark spec 'post_process' failed parameter range validation");
            }
        }
        if (doc.contains("occlusion_culling")) {
            const auto& occDoc = doc.at("occlusion_culling");
            if (!occDoc.is_object()) {
                return std::unexpected("benchmark spec 'occlusion_culling' must be an object");
            }
            if (occDoc.contains("mode")) {
                const std::string m = occDoc.at("mode").get<std::string>();
                if (m == "frustum" || m == "frustum_only" || m == "off") {
                    cfg.hzbSettings.cullingMode = render::OcclusionCullingMode::FrustumOnly;
                } else if (m == "prepass" || m == "depth_prepass") {
                    cfg.hzbSettings.cullingMode = render::OcclusionCullingMode::DepthPrepass;
                } else if (m == "hzb" || m == "hzb_current" || m == "hzb_current_frame") {
                    cfg.hzbSettings.cullingMode = render::OcclusionCullingMode::HzbCurrentFrame;
                } else if (m == "hzb_twopass" || m == "twopass" || m == "two_pass") {
                    cfg.hzbSettings.cullingMode = render::OcclusionCullingMode::HzbTwoPass;
                } else {
                    return std::unexpected(
                        "benchmark spec 'occlusion_culling.mode' must be "
                        "'frustum'/'prepass'/'hzb'/'hzb_twopass'");
                }
            }
            cfg.hzbSettings.buildClosest =
                occDoc.value("build_closest", cfg.hzbSettings.buildClosest);
            cfg.hzbSettings.rectGuardPixels =
                occDoc.value("rect_guard_pixels", cfg.hzbSettings.rectGuardPixels);
            cfg.hzbSettings.depthBias = occDoc.value("depth_bias", cfg.hzbSettings.depthBias);
            cfg.hzbSettings.freezeCullingCamera =
                occDoc.value("freeze_culling_camera", cfg.hzbSettings.freezeCullingCamera);
            cfg.hzbSettings.freezeHistory =
                occDoc.value("freeze_history", cfg.hzbSettings.freezeHistory);
            if (!cfg.hzbSettings.valid()) {
                return std::unexpected(
                    "benchmark spec 'occlusion_culling' failed parameter range validation");
            }
        }

        cfg.warmupFrames = doc.value("warmup_frames", 16u);
        cfg.sampleFrames = doc.value("sample_frames", 120u);
        cfg.repeats = doc.value("repeats", 1u);
        if (cfg.warmupFrames > 10000u || cfg.sampleFrames == 0u || cfg.sampleFrames > 100000u ||
            cfg.repeats == 0u || cfg.repeats > 20u) {
            return std::unexpected("benchmark spec frame counts or repeats are out of range");
        }
        if (doc.contains("capture_frames")) {
            const auto& framesDoc = doc.at("capture_frames");
            if (!framesDoc.is_array()) {
                return std::unexpected("benchmark spec 'capture_frames' must be an array");
            }
            for (const auto& entry : framesDoc) {
                const auto idx = entry.get<std::uint32_t>();
                if (idx >= cfg.sampleFrames) {
                    return std::unexpected(
                        "benchmark spec 'capture_frames' index must be < sample_frames");
                }
                cfg.captureFrames.push_back(idx);
            }
        }
        if (doc.contains("capture_modes")) {
            const auto& modesDoc = doc.at("capture_modes");
            if (!modesDoc.is_array()) {
                return std::unexpected("benchmark spec 'capture_modes' must be an array");
            }
            for (const auto& entry : modesDoc) {
                const std::string m = entry.get<std::string>();
                if (m == "final") {
                    cfg.captureModes.push_back(BenchmarkCaptureMode::Final);
                } else if (m == "ao_filtered") {
                    cfg.captureModes.push_back(BenchmarkCaptureMode::AoFiltered);
                } else if (m == "ao_raw") {
                    cfg.captureModes.push_back(BenchmarkCaptureMode::AoRaw);
                } else if (m == "ao_temporal") {
                    cfg.captureModes.push_back(BenchmarkCaptureMode::AoTemporal);
                } else if (m == "ao_history_weight") {
                    cfg.captureModes.push_back(BenchmarkCaptureMode::AoHistoryWeight);
                } else if (m == "ao_reject_reason") {
                    cfg.captureModes.push_back(BenchmarkCaptureMode::AoRejectReason);
                } else if (m == "sharpen_delta") {
                    cfg.captureModes.push_back(BenchmarkCaptureMode::SharpenDelta);
                } else if (m == "sharpen_contrast") {
                    cfg.captureModes.push_back(BenchmarkCaptureMode::SharpenContrast);
                } else {
                    return std::unexpected(
                        "benchmark spec 'capture_modes' items must be 'final', 'ao_filtered', "
                        "'ao_raw', 'ao_temporal', 'ao_history_weight', 'ao_reject_reason', "
                        "'sharpen_delta', or 'sharpen_contrast'");
                }
            }
        }
        if (!cfg.captureFrames.empty() && cfg.captureModes.empty()) {
            cfg.captureModes = {BenchmarkCaptureMode::Final};
        }
        const std::uint32_t cap = doc.value("capacity", 0u);
        cfg.capacity = cap == 0u ? UINT32_MAX : cap;
        cfg.hidden = doc.value("hidden", true);
        if (!doc.contains("output_dir") || !doc.at("output_dir").is_string() ||
            doc.at("output_dir").get<std::string>().empty()) {
            return std::unexpected("benchmark spec requires a non-empty 'output_dir'");
        }
        const std::string rawOutput = doc.at("output_dir").get<std::string>();
        constexpr std::string_view kUserOutputToken = "$USER_OUTPUT";
        if (rawOutput == kUserOutputToken) {
            if (paths.output.empty()) {
                return std::unexpected("benchmark spec '$USER_OUTPUT' requires a valid output dir");
            }
            cfg.outputDir = paths.output;
        } else if (
            rawOutput.starts_with("$USER_OUTPUT/") || rawOutput.starts_with("$USER_OUTPUT\\")) {
            if (paths.output.empty()) {
                return std::unexpected("benchmark spec '$USER_OUTPUT' requires a valid output dir");
            }
            const std::string suffix = rawOutput.substr(kUserOutputToken.size() + 1u);
            const fs::path rel(std::u8string(suffix.begin(), suffix.end()));
            if (rel.empty() || rel.is_absolute()) {
                return std::unexpected("benchmark spec '$USER_OUTPUT' suffix must be relative");
            }
            for (const auto& part : rel) {
                if (part == "..") {
                    return std::unexpected("benchmark spec '$USER_OUTPUT' must not contain '..'");
                }
            }
            cfg.outputDir = paths.output / rel;
        } else if (rawOutput.starts_with("$USER_OUTPUT")) {
            return std::unexpected("invalid '$USER_OUTPUT' token in benchmark spec 'output_dir'");
        } else {
            cfg.outputDir = resolveSpecPath(rawOutput, specDir);
        }
    } catch (const Json::exception& e) {
        return std::unexpected(std::string("benchmark spec field error: ") + e.what());
    }
    return cfg;
}

render::StaticCamera evaluateBenchmarkCamera(
    const render::StaticCamera& baseCamera,
    std::uint32_t frameIndex,
    std::uint32_t totalFrames) noexcept {
    return evaluateBenchmarkCamera(
        baseCamera, frameIndex, totalFrames, BenchmarkCameraPath::Sweep, std::nullopt);
}

render::StaticCamera evaluateBenchmarkCamera(
    const render::StaticCamera& baseCamera,
    std::uint32_t frameIndex,
    std::uint32_t totalFrames,
    BenchmarkCameraPath path,
    std::optional<float> amplitudeOverride) noexcept {
    render::StaticCamera cam = baseCamera;
    const float t = totalFrames > 1u
                        ? static_cast<float>(frameIndex) / static_cast<float>(totalFrames - 1u)
                        : 0.F;
    switch (path) {
    case BenchmarkCameraPath::Static:
        cam.orientation = normalizeQuat(baseCamera.orientation);
        return cam;
    case BenchmarkCameraPath::Sweep: {
        const float phase = 2.F * std::numbers::pi_v<float> * t;
        // Sweep yaw +/-40 deg and slight pitch +/-4 deg so instances dynamically cross frustum
        // planes.
        const float yawRad = 0.70F * std::sin(phase);
        const float pitchRad = 0.07F * std::cos(phase);
        const std::array<float, 4> qYaw{0.F, std::sin(yawRad * 0.5F), 0.F, std::cos(yawRad * 0.5F)};
        const std::array<float, 4> qPitch{
            std::sin(pitchRad * 0.5F), 0.F, 0.F, std::cos(pitchRad * 0.5F)};
        cam.orientation = normalizeQuat(mulQuat(qYaw, mulQuat(baseCamera.orientation, qPitch)));
        const float amp = amplitudeOverride.value_or(1.25F);
        cam.position[0] = baseCamera.position[0] + amp * std::sin(phase);
        return cam;
    }
    case BenchmarkCameraPath::Strafe: {
        const float amp = amplitudeOverride.value_or(1.40F);
        const auto right = rotateByQuat(normalizeQuat(baseCamera.orientation), {1.F, 0.F, 0.F});
        const float offset = amp * (2.F * t - 1.F);
        cam.orientation = normalizeQuat(baseCamera.orientation);
        cam.position[0] = baseCamera.position[0] + right[0] * offset;
        cam.position[1] = baseCamera.position[1] + right[1] * offset;
        cam.position[2] = baseCamera.position[2] + right[2] * offset;
        return cam;
    }
    case BenchmarkCameraPath::Advance: {
        const float dist = amplitudeOverride.value_or(4.0F);
        auto fwd = rotateByQuat(normalizeQuat(baseCamera.orientation), {0.F, 0.F, -1.F});
        // Project onto horizontal XZ plane so advancing keeps steady eye height.
        const float horizLen = std::hypot(fwd[0], fwd[2]);
        if (horizLen > 1e-4F) {
            fwd = {fwd[0] / horizLen, 0.F, fwd[2] / horizLen};
        }
        const float offset = dist * t;
        cam.orientation = normalizeQuat(baseCamera.orientation);
        cam.position[0] = baseCamera.position[0] + fwd[0] * offset;
        cam.position[1] = baseCamera.position[1] + fwd[1] * offset;
        cam.position[2] = baseCamera.position[2] + fwd[2] * offset;
        return cam;
    }
    case BenchmarkCameraPath::CornerReveal: {
        const float amp = amplitudeOverride.value_or(1.60F);
        const auto baseQ = normalizeQuat(baseCamera.orientation);
        const auto right = rotateByQuat(baseQ, {1.F, 0.F, 0.F});
        auto fwd = rotateByQuat(baseQ, {0.F, 0.F, -1.F});
        const float horizLen = std::hypot(fwd[0], fwd[2]);
        if (horizLen > 1e-4F) {
            fwd = {fwd[0] / horizLen, 0.F, fwd[2] / horizLen};
        }
        // Lateral strafe + slight forward progress + gradual +22 deg yaw to reveal occluded pillar
        // recesses and background colonnade behind foreground columns.
        const float lat = amp * (2.F * t - 1.F);
        const float adv = 0.5F * amp * t;
        const float yawRad = 0.38F * (t - 0.5F);
        const std::array<float, 4> qYaw{0.F, std::sin(yawRad * 0.5F), 0.F, std::cos(yawRad * 0.5F)};
        cam.orientation = normalizeQuat(mulQuat(qYaw, baseQ));
        cam.position[0] = baseCamera.position[0] + right[0] * lat + fwd[0] * adv;
        cam.position[1] = baseCamera.position[1] + right[1] * lat + fwd[1] * adv;
        cam.position[2] = baseCamera.position[2] + right[2] * lat + fwd[2] * adv;
        return cam;
    }
    }
    return cam;
}

BenchmarkMetricStats
computeMetricStats(std::span<const double> validSamples, std::size_t missingCount) {
    BenchmarkMetricStats stats{};
    stats.missingCount = missingCount;
    std::vector<double> sorted;
    sorted.reserve(validSamples.size());
    for (double v : validSamples) {
        if (std::isfinite(v)) {
            sorted.push_back(v);
        } else {
            ++stats.missingCount;
        }
    }
    stats.sampleCount = sorted.size();
    if (sorted.empty()) {
        return stats;
    }
    std::ranges::sort(sorted);
    stats.minMs = sorted.front();
    stats.maxMs = sorted.back();
    stats.medianMs = linearQuantile(sorted, 0.50);
    stats.p95Ms = linearQuantile(sorted, 0.95);
    const double sum = std::accumulate(sorted.begin(), sorted.end(), 0.0);
    stats.meanMs = sum / static_cast<double>(sorted.size());
    return stats;
}

std::vector<BenchmarkFrameRecord> joinBenchmarkSamples(
    std::span<const BenchmarkCpuSample> cpuSamples,
    std::span<const runtime::GpuFrameTimings> gpuSamples,
    runtime::StaticCullMode cullMode) {
    std::unordered_map<std::uint64_t, const runtime::GpuFrameTimings*> gpuByFrame;
    gpuByFrame.reserve(gpuSamples.size());
    for (const auto& gpu : gpuSamples) {
        if (gpu.frameNumber != 0u) {
            gpuByFrame[gpu.frameNumber] = &gpu;
        }
    }

    std::vector<BenchmarkFrameRecord> joined;
    joined.reserve(cpuSamples.size());
    for (const auto& cpu : cpuSamples) {
        BenchmarkFrameRecord rec{};
        rec.repeatIndex = cpu.repeatIndex;
        rec.sampleIndex = cpu.sampleIndex;
        rec.frameNumber = cpu.timings.frameNumber;
        rec.cpuCullMs = cpu.timings.cullMs;
        rec.cpuRecordSubmitMs = cpu.timings.recordSubmitMs;
        rec.cpuTotalMs = cpu.timings.totalCpuMs;

        if (cullMode == runtime::StaticCullMode::CpuFrustum) {
            rec.visibleCount = cpu.timings.visibleCount;
            rec.drawCount = cpu.timings.drawCount;
            rec.overflowed = cpu.timings.overflowed;
        }

        const auto it = gpuByFrame.find(rec.frameNumber);
        if (it == gpuByFrame.end()) {
            rec.gpuAvailable = false;
            rec.gpuUnavailableReason = "missing completed GPU sample for frame";
        } else {
            const auto& gpu = *it->second;
            rec.gpuAvailable = gpu.available;
            rec.gpuUnavailableReason = gpu.unavailableReason;
            rec.gpuCullMs = gpu.cullMs;
            rec.gpuDepthPrepassMs = gpu.depthPrepassMs;
            rec.gpuHzbBuildMs = gpu.hzbBuildMs;
            rec.gpuOcclusionCullMs = gpu.occlusionCullMs;
            rec.gpuOcclusionRetestMs = gpu.occlusionRetestMs;
            rec.gpuSdsmDepthRangeMs = gpu.sdsmDepthRangeMs;
            rec.gpuSdsmCascadePrepareMs = gpu.sdsmCascadePrepareMs;
            rec.gpuShadowMs = gpu.shadowMs;
            rec.additionalSdsmMemoryBytes = gpu.additionalSdsmMemoryBytes;
            rec.sdsmStats = gpu.sdsmStats;
            rec.gpuShadowCascadeCullMs = gpu.shadowCascadeCullMs;
            rec.gpuShadowCascadeDrawMs = gpu.shadowCascadeDrawMs;
            rec.gpuGeometryMs = gpu.geometryMs;
            rec.gpuLightingMs = gpu.lightingMs;
            rec.gpuGtaoDepthMs = gpu.gtaoDepthMs;
            rec.gpuGtaoMainMs = gpu.gtaoMainMs;
            rec.gpuGtaoBlurMs = gpu.gtaoBlurMs;
            rec.gpuGtaoTemporalMs = gpu.gtaoTemporalMs;
            rec.gpuGtaoTotalMs = gpu.gtaoTotalMs;
            rec.gpuBloomMs = gpu.bloomMs;
            rec.gpuTaaMs = gpu.taaMs;
            rec.gpuSharpenMs = gpu.sharpenMs;
            rec.gpuFxaaMs = gpu.fxaaMs;
            rec.gpuDisplayMs = gpu.displayMs;
            rec.gpuTotalMs = gpu.totalGpuMs;
            rec.frustumVisible = gpu.frustumVisible;
            rec.occlusionCulled = gpu.occlusionCulled;
            rec.mainVisible = gpu.mainVisible;
            rec.retested = gpu.retested;
            rec.recovered = gpu.recovered;
            rec.finalVisible = gpu.finalVisible;
            rec.triangleCount = gpu.triangleCount;
            if (cullMode == runtime::StaticCullMode::GpuCompute) {
                rec.visibleCount = gpu.visibleCount;
                rec.drawCount = gpu.drawCount;
                rec.overflowed = gpu.overflowed;
            }
        }
        joined.push_back(std::move(rec));
    }
    return joined;
}

std::expected<void, std::string> writeBenchmarkOutputs(
    const BenchmarkConfig& config,
    const BenchmarkSummaryMetadata& metadata,
    std::span<const BenchmarkFrameRecord> records) {
    // 1. Write frames.csv with full precision so summary stats are independently recomputable.
    std::ostringstream csv;
    csv << std::fixed << std::setprecision(6);
    csv << "repeat,sample_index,frame_number,visible_count,draw_count,overflowed,"
           "cpu_cull_ms,cpu_record_submit_ms,cpu_total_ms,"
           "gpu_available,gpu_cull_ms,gpu_depth_prepass_ms,gpu_hzb_build_ms,"
           "gpu_occlusion_cull_ms,gpu_occlusion_retest_ms,gpu_shadow_ms,gpu_geometry_ms,"
           "gpu_lighting_ms,gpu_gtao_depth_ms,gpu_gtao_main_ms,gpu_gtao_blur_ms,"
           "gpu_gtao_temporal_ms,gpu_gtao_total_ms,gpu_bloom_ms,gpu_taa_ms,gpu_sharpen_ms,"
           "gpu_fxaa_ms,gpu_display_ms,gpu_total_ms,frustum_visible,occlusion_culled,"
           "main_visible,retested,recovered,final_visible,gpu_unavailable_reason\n";
    const auto optDouble = [&](const std::optional<double>& v) {
        if (v) {
            csv << *v;
        }
    };
    const auto optUint = [&](const std::optional<std::uint32_t>& v) {
        if (v) {
            csv << *v;
        }
    };
    for (const auto& r : records) {
        csv << r.repeatIndex << ',' << r.sampleIndex << ',' << r.frameNumber << ',';
        optUint(r.visibleCount);
        csv << ',';
        optUint(r.drawCount);
        csv << ',' << (r.overflowed ? 1 : 0) << ',';
        optDouble(r.cpuCullMs);
        csv << ',' << r.cpuRecordSubmitMs << ',' << r.cpuTotalMs << ',' << (r.gpuAvailable ? 1 : 0)
            << ',';
        optDouble(r.gpuCullMs);
        csv << ',';
        optDouble(r.gpuDepthPrepassMs);
        csv << ',';
        optDouble(r.gpuHzbBuildMs);
        csv << ',';
        optDouble(r.gpuOcclusionCullMs);
        csv << ',';
        optDouble(r.gpuOcclusionRetestMs);
        csv << ',';
        optDouble(r.gpuShadowMs);
        csv << ',';
        optDouble(r.gpuGeometryMs);
        csv << ',';
        optDouble(r.gpuLightingMs);
        csv << ',';
        optDouble(r.gpuGtaoDepthMs);
        csv << ',';
        optDouble(r.gpuGtaoMainMs);
        csv << ',';
        optDouble(r.gpuGtaoBlurMs);
        csv << ',';
        optDouble(r.gpuGtaoTemporalMs);
        csv << ',';
        optDouble(r.gpuGtaoTotalMs);
        csv << ',';
        optDouble(r.gpuBloomMs);
        csv << ',';
        optDouble(r.gpuTaaMs);
        csv << ',';
        optDouble(r.gpuSharpenMs);
        csv << ',';
        optDouble(r.gpuFxaaMs);
        csv << ',';
        optDouble(r.gpuDisplayMs);
        csv << ',';
        optDouble(r.gpuTotalMs);
        csv << ',';
        optUint(r.frustumVisible);
        csv << ',';
        optUint(r.occlusionCulled);
        csv << ',';
        optUint(r.mainVisible);
        csv << ',';
        optUint(r.retested);
        csv << ',';
        optUint(r.recovered);
        csv << ',';
        optUint(r.finalVisible);
        csv << ',';
        // Escape commas/quotes in reason if present.
        if (!r.gpuUnavailableReason.empty()) {
            csv << '"';
            for (char c : r.gpuUnavailableReason) {
                if (c == '"') {
                    csv << "\"\"";
                } else {
                    csv << c;
                }
            }
            csv << '"';
        }
        csv << '\n';
    }
    if (auto wrote = writeFileAtomic(config.outputDir / "frames.csv", csv.str()); !wrote) {
        return wrote;
    }

    // 2. Compute summary statistics strictly over non-overflow formal frames, separating truncated
    // samples explicitly.
    std::vector<double> cpuCull, cpuRecordSubmit, cpuTotal;
    std::vector<double> gpuCull, gpuDepthPrepass, gpuHzbBuild, gpuOccCull, gpuOccRetest;
    std::vector<double> gpuSdsmDepthRange, gpuSdsmCascadePrepare;
    std::vector<double> gpuShadow, gpuGeometry, gpuLighting, gpuDisplay, gpuTotal;
    std::vector<double> sdsmEffNearSamples, sdsmEffFarSamples, sdsmRawNearSamples,
        sdsmRawFarSamples;
    std::array<std::vector<double>, render::kMaxShadowCascades> sdsmSplitFarSamples{};
    std::array<std::vector<double>, render::kMaxShadowCascades> sdsmTexelSizeSamples{};
    std::array<std::vector<double>, render::kMaxShadowCascades> fixedSplitFarSamples{};
    std::array<std::vector<double>, render::kMaxShadowCascades> fixedTexelSizeSamples{};
    std::uint64_t sdsmAdditionalVramBytes = 0u;
    std::size_t sdsmFallbackCount = 0u;
    std::array<std::vector<double>, render::kMaxShadowCascades> gpuShadowCascadeCull{};
    std::array<std::vector<double>, render::kMaxShadowCascades> gpuShadowCascadeDraw{};
    std::array<std::size_t, render::kMaxShadowCascades> gpuShadowCascadeCullMissing{};
    std::array<std::size_t, render::kMaxShadowCascades> gpuShadowCascadeDrawMissing{};
    std::vector<double> gpuGtaoDepth, gpuGtaoMain, gpuGtaoBlur, gpuGtaoTemporal, gpuGtaoTotal;
    std::vector<double> gpuBloom, gpuTaa, gpuSharpen, gpuFxaa;
    std::vector<double> visSamples;
    std::vector<double> frustumVisSamples, occCulledSamples, mainVisSamples, retestedSamples,
        recoveredSamples, finalVisSamples;
    std::size_t cpuCullMissing = 0u, gpuCullMissing = 0u, gpuShadowMissing = 0u;
    std::size_t gpuDepthPrepassMissing = 0u, gpuHzbBuildMissing = 0u, gpuOccCullMissing = 0u,
                gpuOccRetestMissing = 0u;
    std::size_t gpuSdsmDepthRangeMissing = 0u, gpuSdsmCascadePrepareMissing = 0u;
    std::size_t gpuGeomMissing = 0u, gpuLightMissing = 0u, gpuDispMissing = 0u, gpuTotMissing = 0u;
    std::size_t gpuGtaoDepthMissing = 0u, gpuGtaoMainMissing = 0u;
    std::size_t gpuGtaoBlurMissing = 0u, gpuGtaoTemporalMissing = 0u, gpuGtaoTotalMissing = 0u;
    std::size_t gpuBloomMissing = 0u, gpuTaaMissing = 0u, gpuSharpenMissing = 0u,
                gpuFxaaMissing = 0u;
    std::size_t overflowCount = 0u;
    std::size_t formalNonOverflowCount = 0u;
    std::set<std::string> gpuReasons;

    for (const auto& r : records) {
        if (r.overflowed) {
            ++overflowCount;
            continue;
        }
        ++formalNonOverflowCount;
        if (r.visibleCount) {
            visSamples.push_back(static_cast<double>(*r.visibleCount));
        }
        if (r.frustumVisible) {
            frustumVisSamples.push_back(static_cast<double>(*r.frustumVisible));
        }
        if (r.occlusionCulled) {
            occCulledSamples.push_back(static_cast<double>(*r.occlusionCulled));
        }
        if (r.mainVisible) {
            mainVisSamples.push_back(static_cast<double>(*r.mainVisible));
        }
        if (r.retested) {
            retestedSamples.push_back(static_cast<double>(*r.retested));
        }
        if (r.recovered) {
            recoveredSamples.push_back(static_cast<double>(*r.recovered));
        }
        if (r.finalVisible) {
            finalVisSamples.push_back(static_cast<double>(*r.finalVisible));
        }
        if (r.cpuCullMs) {
            cpuCull.push_back(*r.cpuCullMs);
        } else {
            ++cpuCullMissing;
        }
        cpuRecordSubmit.push_back(r.cpuRecordSubmitMs);
        cpuTotal.push_back(r.cpuTotalMs);

        if (!r.gpuUnavailableReason.empty()) {
            gpuReasons.insert(r.gpuUnavailableReason);
        }
        const auto collectGpu =
            [&](const std::optional<double>& val, std::vector<double>& dst, std::size_t& missing) {
                if (r.gpuAvailable && val) {
                    dst.push_back(*val);
                } else {
                    ++missing;
                }
            };
        collectGpu(r.gpuCullMs, gpuCull, gpuCullMissing);
        collectGpu(r.gpuDepthPrepassMs, gpuDepthPrepass, gpuDepthPrepassMissing);
        collectGpu(r.gpuHzbBuildMs, gpuHzbBuild, gpuHzbBuildMissing);
        collectGpu(r.gpuOcclusionCullMs, gpuOccCull, gpuOccCullMissing);
        collectGpu(r.gpuOcclusionRetestMs, gpuOccRetest, gpuOccRetestMissing);
        collectGpu(r.gpuSdsmDepthRangeMs, gpuSdsmDepthRange, gpuSdsmDepthRangeMissing);
        collectGpu(r.gpuSdsmCascadePrepareMs, gpuSdsmCascadePrepare, gpuSdsmCascadePrepareMissing);
        collectGpu(r.gpuShadowMs, gpuShadow, gpuShadowMissing);
        sdsmAdditionalVramBytes = std::max(sdsmAdditionalVramBytes, r.additionalSdsmMemoryBytes);
        if (r.sdsmStats.has_value()) {
            const auto& st = *r.sdsmStats;
            sdsmRawNearSamples.push_back(st.rawNear);
            sdsmRawFarSamples.push_back(st.rawFar);
            sdsmEffNearSamples.push_back(st.effectiveNear);
            sdsmEffFarSamples.push_back(st.effectiveFar);
            if ((st.statusFlags & 1u) != 0u) {
                ++sdsmFallbackCount;
            }
            for (std::size_t ci = 0u; ci < render::kMaxShadowCascades; ++ci) {
                sdsmSplitFarSamples[ci].push_back(st.splitFar[ci]);
                sdsmTexelSizeSamples[ci].push_back(st.worldTexelSize[ci]);
                fixedSplitFarSamples[ci].push_back(st.fixedSplitFar[ci]);
                fixedTexelSizeSamples[ci].push_back(st.fixedWorldTexelSize[ci]);
            }
        }
        for (std::size_t ci = 0u; ci < render::kMaxShadowCascades; ++ci) {
            collectGpu(
                r.gpuShadowCascadeCullMs[ci],
                gpuShadowCascadeCull[ci],
                gpuShadowCascadeCullMissing[ci]);
            collectGpu(
                r.gpuShadowCascadeDrawMs[ci],
                gpuShadowCascadeDraw[ci],
                gpuShadowCascadeDrawMissing[ci]);
        }
        collectGpu(r.gpuGeometryMs, gpuGeometry, gpuGeomMissing);
        collectGpu(r.gpuLightingMs, gpuLighting, gpuLightMissing);
        collectGpu(r.gpuGtaoDepthMs, gpuGtaoDepth, gpuGtaoDepthMissing);
        collectGpu(r.gpuGtaoMainMs, gpuGtaoMain, gpuGtaoMainMissing);
        collectGpu(r.gpuGtaoBlurMs, gpuGtaoBlur, gpuGtaoBlurMissing);
        collectGpu(r.gpuGtaoTemporalMs, gpuGtaoTemporal, gpuGtaoTemporalMissing);
        collectGpu(r.gpuGtaoTotalMs, gpuGtaoTotal, gpuGtaoTotalMissing);
        collectGpu(r.gpuBloomMs, gpuBloom, gpuBloomMissing);
        collectGpu(r.gpuTaaMs, gpuTaa, gpuTaaMissing);
        collectGpu(r.gpuSharpenMs, gpuSharpen, gpuSharpenMissing);
        collectGpu(r.gpuFxaaMs, gpuFxaa, gpuFxaaMissing);
        collectGpu(r.gpuDisplayMs, gpuDisplay, gpuDispMissing);
        collectGpu(r.gpuTotalMs, gpuTotal, gpuTotMissing);
    }

    const auto visStats = computeMetricStats(visSamples, 0u);
    const auto frustumVisStats = computeMetricStats(frustumVisSamples, 0u);
    const auto occCulledStats = computeMetricStats(occCulledSamples, 0u);
    const auto mainVisStats = computeMetricStats(mainVisSamples, 0u);
    const auto retestedStats = computeMetricStats(retestedSamples, 0u);
    const auto recoveredStats = computeMetricStats(recoveredSamples, 0u);
    const auto finalVisStats = computeMetricStats(finalVisSamples, 0u);
    Json summary{
        {"version", kBenchmarkSpecVersion},
        {"name", config.name},
        {"preset_version", config.presetVersion},
        {"seed", config.seed},
        {"status", metadata.status},
        {"mode", metadata.mode},
        {"skip_reason", metadata.skipReason},
        {"scene", pathToUtf8(config.scene)},
        {"environment", std::string(environmentPresetName(config.environment))},
        {"camera_path", std::string(cameraPathName(config.cameraPath))},
        {"binding", config.descriptorHeap ? "descriptor_heap" : "set"},
        {"cull", std::string(cullModeName(config.cullMode))},
        {"draw_submission", "vkCmdDrawIndexedIndirectCount"},
        {"requested_present_mode", std::string(presentModeName(config.presentMode))},
        {"active_present_mode", std::string(presentModeName(metadata.activePresentMode))},
        {"resolution", Json::array({config.width, config.height})},
        {"shadows", config.shadows},
        {"shadow_mode", std::string(shadowModeName(config.shadowSettings.mode))},
        {"shadow_resolution", config.shadows ? config.shadowResolution : 0u},
        {"shadow_vram_bytes", metadata.shadowVramBytes},
        {"shadow",
         {
             {"mode", std::string(shadowModeName(config.shadowSettings.mode))},
             {"split_mode", std::string(shadowSplitModeName(config.shadowSettings.splitMode))},
             {"adaptive_padding", config.shadowSettings.adaptiveRangePadding},
             {"adaptive_shrink_rate", config.shadowSettings.adaptiveShrinkRate},
             {"adaptive_hysteresis", config.shadowSettings.adaptiveHysteresisFrames},
             {"sdsm_additional_vram_bytes", sdsmAdditionalVramBytes},
             {"sdsm_fallback_frames", sdsmFallbackCount},
             {"sdsm_effective_near", metricToJson(computeMetricStats(sdsmEffNearSamples, 0u))},
             {"sdsm_effective_far", metricToJson(computeMetricStats(sdsmEffFarSamples, 0u))},
             {"sdsm_raw_near", metricToJson(computeMetricStats(sdsmRawNearSamples, 0u))},
             {"sdsm_raw_far", metricToJson(computeMetricStats(sdsmRawFarSamples, 0u))},
             {"sdsm_split_far_median",
              Json::array(
                  {computeMetricStats(sdsmSplitFarSamples[0], 0u).medianMs.value_or(0.0),
                   computeMetricStats(sdsmSplitFarSamples[1], 0u).medianMs.value_or(0.0),
                   computeMetricStats(sdsmSplitFarSamples[2], 0u).medianMs.value_or(0.0),
                   computeMetricStats(sdsmSplitFarSamples[3], 0u).medianMs.value_or(0.0)})},
             {"sdsm_world_texel_size_median",
              Json::array(
                  {computeMetricStats(sdsmTexelSizeSamples[0], 0u).medianMs.value_or(0.0),
                   computeMetricStats(sdsmTexelSizeSamples[1], 0u).medianMs.value_or(0.0),
                   computeMetricStats(sdsmTexelSizeSamples[2], 0u).medianMs.value_or(0.0),
                   computeMetricStats(sdsmTexelSizeSamples[3], 0u).medianMs.value_or(0.0)})},
             {"fixed_split_far_median",
              Json::array(
                  {computeMetricStats(fixedSplitFarSamples[0], 0u).medianMs.value_or(0.0),
                   computeMetricStats(fixedSplitFarSamples[1], 0u).medianMs.value_or(0.0),
                   computeMetricStats(fixedSplitFarSamples[2], 0u).medianMs.value_or(0.0),
                   computeMetricStats(fixedSplitFarSamples[3], 0u).medianMs.value_or(0.0)})},
             {"fixed_world_texel_size_median",
              Json::array(
                  {computeMetricStats(fixedTexelSizeSamples[0], 0u).medianMs.value_or(0.0),
                   computeMetricStats(fixedTexelSizeSamples[1], 0u).medianMs.value_or(0.0),
                   computeMetricStats(fixedTexelSizeSamples[2], 0u).medianMs.value_or(0.0),
                   computeMetricStats(fixedTexelSizeSamples[3], 0u).medianMs.value_or(0.0)})},
             {"resolution", config.shadowSettings.resolution},
             {"cascade_count",
              config.shadowSettings.mode == render::DirectionalShadowMode::Csm
                  ? config.shadowSettings.cascadeCount
                  : (config.shadowSettings.mode == render::DirectionalShadowMode::Single ? 1u
                                                                                         : 0u)},
             {"max_distance", config.shadowSettings.maxDistance},
             {"split_lambda", config.shadowSettings.splitLambda},
             {"cascade_blend", config.shadowSettings.cascadeBlendFraction},
             {"far_fade", config.shadowSettings.farFadeFraction},
             {"normal_bias_texels", config.shadowSettings.csmNormalBiasTexels},
             {"depth_bias", config.shadowSettings.depthBias},
             {"pcf_radius_texels", config.shadowSettings.pcfRadiusTexels},
             {"visualize_cascades", config.shadowSettings.visualizeCascades},
         }},
        {"exposure_ev", config.exposureEV},
        {"gtao",
         {
             {"enabled", config.postProcess.gtao.enabled},
             {"sampling", std::string(gtaoSamplingName(config.postProcess.gtao.sampling))},
             {"depth_mips", config.postProcess.gtao.depthMips},
             {"depth_backend",
              std::string(gtaoDepthBackendName(config.postProcess.gtao.depthBackend))},
             {"eval_backend",
              std::string(gtaoEvalBackendName(config.postProcess.gtao.evalBackend))},
             {"blur_backend",
              std::string(gtaoBlurBackendName(config.postProcess.gtao.blurBackend))},
             {"smooth_depth_lod", config.postProcess.gtao.smoothDepthLod},
             {"radius_meters", config.postProcess.gtao.radiusMeters},
             {"strength", config.postProcess.gtao.strength},
             {"falloff", config.postProcess.gtao.falloff},
             {"debug_visualize", config.postProcess.gtao.debugVisualize},
             {"debug_raw", config.postProcess.gtao.debugRaw},
             {"thickness_mode",
              std::string(gtaoThicknessModeName(config.postProcess.gtao.thicknessMode))},
             {"thickness_heuristic", config.postProcess.gtao.thicknessHeuristic},
             {"max_screen_radius_px", config.postProcess.gtao.maxScreenRadiusPx},
             {"temporal_sampling", config.postProcess.gtao.temporalSampling},
             {"temporal_enabled", config.postProcess.gtao.temporalEnabled},
             {"temporal_adaptive_weight", config.postProcess.gtao.temporalAdaptiveWeight},
             {"temporal_history_weight", config.postProcess.gtao.temporalHistoryWeight},
             {"temporal_min_history_weight", config.postProcess.gtao.temporalMinHistoryWeight},
             {"temporal_variance_gamma", config.postProcess.gtao.temporalVarianceGamma},
         }},
        {"post_process",
         {
             {"aa_mode",
              config.postProcess.resolvedAntiAliasingMode() == render::AntiAliasingMode::Taa
                  ? "taa"
                  : (config.postProcess.resolvedAntiAliasingMode() == render::AntiAliasingMode::Fxaa
                         ? "fxaa"
                         : "off")},
             {"tone_mapping",
              {{"mode", std::string(toneMapModeName(config.postProcess.toneMapping.mode))}}},
             {"bloom",
              {{"enabled", config.postProcess.bloom.enabled},
               {"threshold", config.postProcess.bloom.threshold},
               {"intensity", config.postProcess.bloom.intensity},
               {"knee", config.postProcess.bloom.knee},
               {"mip_count", config.postProcess.bloom.mipCount}}},
             {"fxaa",
              {{"enabled", config.postProcess.fxaa.enabled},
               {"contrast_threshold", config.postProcess.fxaa.contrastThreshold},
               {"relative_threshold", config.postProcess.fxaa.relativeThreshold},
               {"subpixel_quality", config.postProcess.fxaa.subpixelQuality}}},
             {"taa",
              {{"clip_mode", static_cast<std::uint32_t>(config.postProcess.taa.clipMode)},
               {"velocity_dilation",
                static_cast<std::uint32_t>(config.postProcess.taa.velocityDilation)},
               {"adaptive_weight", config.postProcess.taa.adaptiveWeight},
               {"variance_gamma", config.postProcess.taa.varianceGamma},
               {"base_history_weight", config.postProcess.taa.baseHistoryWeight}}},
             {"sharpen",
              {{"mode", std::string(sharpenModeName(config.postProcess.sharpen.mode))},
               {"strength", config.postProcess.sharpen.strength}}},
         }},
        {"history_vram_bytes",
         {
             {"color", metadata.colorHistoryVramBytes},
             {"depth", metadata.depthHistoryVramBytes},
             {"ao", metadata.aoHistoryVramBytes},
             {"total", metadata.totalHistoryVramBytes},
         }},
        {"instance_count", metadata.instanceCount},
        {"triangle_count", metadata.triangleCount},
        {"hzb_extra_vram_bytes", metadata.hzbExtraVramBytes},
        {"occlusion_culling",
         {
             {"mode", std::string(occlusionModeName(config.hzbSettings.cullingMode))},
             {"build_closest", config.hzbSettings.buildClosest},
             {"rect_guard_pixels", config.hzbSettings.rectGuardPixels},
             {"depth_bias", config.hzbSettings.depthBias},
             {"freeze_culling_camera", config.hzbSettings.freezeCullingCamera},
             {"freeze_history", config.hzbSettings.freezeHistory},
             {"median_frustum_visible",
              frustumVisStats.medianMs ? Json(*frustumVisStats.medianMs) : Json(nullptr)},
             {"median_occlusion_culled",
              occCulledStats.medianMs ? Json(*occCulledStats.medianMs) : Json(nullptr)},
             {"median_main_visible",
              mainVisStats.medianMs ? Json(*mainVisStats.medianMs) : Json(nullptr)},
             {"median_retested",
              retestedStats.medianMs ? Json(*retestedStats.medianMs) : Json(nullptr)},
             {"median_recovered",
              recoveredStats.medianMs ? Json(*recoveredStats.medianMs) : Json(nullptr)},
             {"median_final_visible",
              finalVisStats.medianMs ? Json(*finalVisStats.medianMs) : Json(nullptr)},
         }},
        {"capacity", config.capacity == UINT32_MAX ? 0u : config.capacity},
        {"warmup_frames", config.warmupFrames},
        {"sample_frames", config.sampleFrames},
        {"repeats", config.repeats},
        {"total_recorded_samples", records.size()},
        {"formal_non_overflow_samples", formalNonOverflowCount},
        {"overflow_sample_count", overflowCount},
        {"device_name", metadata.deviceName},
        {"device_api", metadata.deviceApi},
        {"driver_version",
         metadata.driverVersion.has_value() ? Json(*metadata.driverVersion) : Json(nullptr)},
        {"validation_enabled", metadata.validationEnabled},
        {"build_configuration", metadata.buildConfiguration},
        {"build_identity", metadata.buildIdentity},
        {"captured_files", metadata.capturedFiles},
        {"visibility",
         {
             {"sample_count", visStats.sampleCount},
             {"min_visible", visStats.minMs ? Json(*visStats.minMs) : Json(nullptr)},
             {"median_visible", visStats.medianMs ? Json(*visStats.medianMs) : Json(nullptr)},
             {"max_visible", visStats.maxMs ? Json(*visStats.maxMs) : Json(nullptr)},
         }},
        {"metrics",
         {
             {"cpu_cull_ms", metricToJson(computeMetricStats(cpuCull, cpuCullMissing))},
             {"cpu_record_submit_ms", metricToJson(computeMetricStats(cpuRecordSubmit, 0u))},
             {"cpu_total_ms", metricToJson(computeMetricStats(cpuTotal, 0u))},
             {"gpu_cull_ms", metricToJson(computeMetricStats(gpuCull, gpuCullMissing), gpuReasons)},
             {"gpu_depth_prepass_ms",
              metricToJson(
                  computeMetricStats(gpuDepthPrepass, gpuDepthPrepassMissing), gpuReasons)},
             {"gpu_hzb_build_ms",
              metricToJson(computeMetricStats(gpuHzbBuild, gpuHzbBuildMissing), gpuReasons)},
             {"gpu_occlusion_cull_ms",
              metricToJson(computeMetricStats(gpuOccCull, gpuOccCullMissing), gpuReasons)},
             {"gpu_occlusion_retest_ms",
              metricToJson(computeMetricStats(gpuOccRetest, gpuOccRetestMissing), gpuReasons)},
             {"gpu_sdsm_depth_range_ms",
              metricToJson(
                  computeMetricStats(gpuSdsmDepthRange, gpuSdsmDepthRangeMissing), gpuReasons)},
             {"gpu_sdsm_cascade_prepare_ms",
              metricToJson(
                  computeMetricStats(gpuSdsmCascadePrepare, gpuSdsmCascadePrepareMissing),
                  gpuReasons)},
             {"gpu_shadow_ms",
              metricToJson(computeMetricStats(gpuShadow, gpuShadowMissing), gpuReasons)},
             {"gpu_shadow_cascade_0_cull_ms",
              metricToJson(
                  computeMetricStats(gpuShadowCascadeCull[0], gpuShadowCascadeCullMissing[0]),
                  gpuReasons)},
             {"gpu_shadow_cascade_1_cull_ms",
              metricToJson(
                  computeMetricStats(gpuShadowCascadeCull[1], gpuShadowCascadeCullMissing[1]),
                  gpuReasons)},
             {"gpu_shadow_cascade_2_cull_ms",
              metricToJson(
                  computeMetricStats(gpuShadowCascadeCull[2], gpuShadowCascadeCullMissing[2]),
                  gpuReasons)},
             {"gpu_shadow_cascade_3_cull_ms",
              metricToJson(
                  computeMetricStats(gpuShadowCascadeCull[3], gpuShadowCascadeCullMissing[3]),
                  gpuReasons)},
             {"gpu_shadow_cascade_0_draw_ms",
              metricToJson(
                  computeMetricStats(gpuShadowCascadeDraw[0], gpuShadowCascadeDrawMissing[0]),
                  gpuReasons)},
             {"gpu_shadow_cascade_1_draw_ms",
              metricToJson(
                  computeMetricStats(gpuShadowCascadeDraw[1], gpuShadowCascadeDrawMissing[1]),
                  gpuReasons)},
             {"gpu_shadow_cascade_2_draw_ms",
              metricToJson(
                  computeMetricStats(gpuShadowCascadeDraw[2], gpuShadowCascadeDrawMissing[2]),
                  gpuReasons)},
             {"gpu_shadow_cascade_3_draw_ms",
              metricToJson(
                  computeMetricStats(gpuShadowCascadeDraw[3], gpuShadowCascadeDrawMissing[3]),
                  gpuReasons)},
             {"gpu_geometry_ms",
              metricToJson(computeMetricStats(gpuGeometry, gpuGeomMissing), gpuReasons)},
             {"gpu_lighting_ms",
              metricToJson(computeMetricStats(gpuLighting, gpuLightMissing), gpuReasons)},
             {"gpu_gtao_depth_ms",
              metricToJson(computeMetricStats(gpuGtaoDepth, gpuGtaoDepthMissing), gpuReasons)},
             {"gpu_gtao_main_ms",
              metricToJson(computeMetricStats(gpuGtaoMain, gpuGtaoMainMissing), gpuReasons)},
             {"gpu_gtao_blur_ms",
              metricToJson(computeMetricStats(gpuGtaoBlur, gpuGtaoBlurMissing), gpuReasons)},
             {"gpu_gtao_temporal_ms",
              metricToJson(
                  computeMetricStats(gpuGtaoTemporal, gpuGtaoTemporalMissing), gpuReasons)},
             {"gpu_gtao_total_ms",
              metricToJson(computeMetricStats(gpuGtaoTotal, gpuGtaoTotalMissing), gpuReasons)},
             {"gpu_bloom_ms",
              metricToJson(computeMetricStats(gpuBloom, gpuBloomMissing), gpuReasons)},
             {"gpu_taa_ms", metricToJson(computeMetricStats(gpuTaa, gpuTaaMissing), gpuReasons)},
             {"gpu_sharpen_ms",
              metricToJson(computeMetricStats(gpuSharpen, gpuSharpenMissing), gpuReasons)},
             {"gpu_fxaa_ms", metricToJson(computeMetricStats(gpuFxaa, gpuFxaaMissing), gpuReasons)},
             {"gpu_display_ms",
              metricToJson(computeMetricStats(gpuDisplay, gpuDispMissing), gpuReasons)},
             {"gpu_total_ms",
              metricToJson(computeMetricStats(gpuTotal, gpuTotMissing), gpuReasons)},
         }},
    };
    return writeFileAtomic(config.outputDir / "summary.json", summary.dump(2) + "\n");
}

int runBenchmark(const BenchmarkConfig& config, const AppPaths& paths) {
    const auto sceneFile = requireReadableFile(config.scene, "benchmark scene");
    if (!sceneFile) {
        std::fprintf(stderr, "%s\n", sceneFile.error().c_str());
        return 1;
    }
    const auto assetDir = requireReadableDirectory(config.assetRoot, "benchmark asset root");
    if (!assetDir) {
        std::fprintf(stderr, "%s\n", assetDir.error().c_str());
        return 1;
    }
    const auto shaderDir = requireReadableDirectory(paths.shaders, "shader directory");
    if (!shaderDir) {
        std::fprintf(stderr, "%s\n", shaderDir.error().c_str());
        return 1;
    }

    if (auto writable = verifyWritableDirectory(config.outputDir, "benchmark output directory");
        !writable) {
        std::fprintf(stderr, "%s\n", writable.error().c_str());
        return 1;
    }

    const core::BuildInfo& build = core::buildInfo();
    BenchmarkSummaryMetadata meta{};
    meta.mode = config.captureFrames.empty() ? "timing" : "capture_only";
    meta.buildConfiguration = build.configuration;
    meta.buildIdentity = build.buildId;
#ifdef NDEBUG
    meta.validationEnabled = false;
#else
    meta.validationEnabled = true;
#endif

    // Probe device capability first so an unsupported Descriptor Heap run records an explicit
    // skipped_unsupported summary cleanly rather than pretending to have measured it.
    const fs::path diagRoot = config.outputDir / "diagnostics";
    const auto runStamp = std::chrono::system_clock::now().time_since_epoch().count();
    {
        runtime::RuntimeConfig probe;
        probe.mode = runtime::QueryMode::Inspect;
        probe.query.requestedApi = runtime::makeApiVersion(1, 3);
        probe.diagnostics.outputRoot = diagRoot;
        probe.diagnostics.runId = "probe-" + std::to_string(runStamp);
        auto probed = runtime::RuntimeSession::start(probe);
        if (!probed) {
            std::fputs("benchmark capability probe failed\n", stderr);
            return 1;
        }
        const auto& rep = (*probed)->report();
        meta.deviceName = rep.deviceName;
        meta.deviceApi = rep.deviceApi ? formatVulkanApi(*rep.deviceApi) : std::string("unknown");
        meta.driverVersion = rep.driverVersion;
        const bool heapSupported = rep.loaderApi >= runtime::kApiVersion1_4 &&
                                   rep.deviceApi >= runtime::kApiVersion1_4 &&
                                   rep.descriptorHeap == runtime::DescriptorHeapStatus::Supported;
        static_cast<void>((*probed)->close());
        if (config.descriptorHeap && !heapSupported) {
            meta.status = "skipped_unsupported";
            meta.skipReason = "device or loader does not support Vulkan 1.4 Descriptor Heap";
            if (auto wrote = writeBenchmarkOutputs(config, meta, {}); !wrote) {
                std::fprintf(stderr, "%s\n", wrote.error().c_str());
                return 1;
            }
            std::printf("benchmark=%s\nstatus=skipped_unsupported\n", config.name.c_str());
            return 0;
        }
    }

    runtime::RuntimeConfig rt;
    rt.mode = config.descriptorHeap ? runtime::QueryMode::RequireProduct
                                    : runtime::QueryMode::Development;
    rt.query.requestedApi =
        config.descriptorHeap ? runtime::kApiVersion1_4 : runtime::makeApiVersion(1, 3);
    rt.query.createGraphicsDevice = true;
    rt.query.enableDescriptorHeap = config.descriptorHeap;
    rt.query.enableSetBinding = !config.descriptorHeap;
    rt.query.enableGBuffer = true;
    // Timing runs strictly disable screenshots/readbacks; capture_only runs separate capture from
    // formal timing so readback stalls never pollute performance metrics.
    rt.query.enableScreenshot = !config.captureFrames.empty();
    rt.query.staticIndirect.emplace();
    rt.query.staticIndirect->capacity = config.capacity;
    rt.query.staticIndirect->cullMode = config.cullMode;
    rt.query.staticIndirect->readIndirectCounts = true;
    rt.query.deferredLighting.emplace();
    rt.query.deferredLighting->exposureEV = config.exposureEV;
    rt.query.deferredLighting->environmentLighting = true;
    if (config.shadows) {
        rt.query.deferredLighting->shadow.emplace();
        rt.query.deferredLighting->shadow->resolution = config.shadowResolution;
    }
    rt.staticAssetRoot = *assetDir;
    rt.shaderDirectory = *shaderDir;
    rt.presentMode = config.presentMode;
    rt.window.emplace();
    rt.window->title = "AR Engine Benchmark";
    rt.window->width = static_cast<int>(config.width);
    rt.window->height = static_cast<int>(config.height);
    rt.window->visible = !config.hidden;
    rt.diagnostics.outputRoot = diagRoot;
    rt.diagnostics.runId = "bench-" + std::to_string(runStamp);

    auto session = runtime::RuntimeSession::start(rt);
    if (!session) {
        std::fputs("benchmark session start failed\n", stderr);
        return 1;
    }
    if (auto loaded = (*session)->openStaticScene(*sceneFile); !loaded) {
        std::fprintf(
            stderr, "benchmark openStaticScene failed: %s\n", loaded.error().message.c_str());
        static_cast<void>((*session)->close());
        return 1;
    }
    {
        const auto packed =
            render::packEnvironmentLighting(render::bakeEnvironmentLighting(config.environment));
        if (auto envOk = (*session)->replaceEnvironment(
                {packed.diffuse, packed.specular, packed.brdf}, false);
            !envOk) {
            std::fprintf(
                stderr, "benchmark replaceEnvironment failed: %s\n", envOk.error().message.c_str());
            static_cast<void>((*session)->close());
            return 1;
        }
    }
    if (auto ppOk = (*session)->setPostProcess(config.postProcess); !ppOk) {
        std::fprintf(stderr, "benchmark setPostProcess failed: %s\n", ppOk.error().message.c_str());
        static_cast<void>((*session)->close());
        return 1;
    }
    if (auto shOk = (*session)->setShadowSettings(config.shadowSettings); !shOk) {
        std::fprintf(
            stderr, "benchmark setShadowSettings failed: %s\n", shOk.error().message.c_str());
        static_cast<void>((*session)->close());
        return 1;
    }
    if (auto hzbOk = (*session)->setHzbSettings(config.hzbSettings); !hzbOk) {
        std::fprintf(
            stderr, "benchmark setHzbSettings failed: %s\n", hzbOk.error().message.c_str());
        static_cast<void>((*session)->close());
        return 1;
    }
    {
        const std::uint64_t layers =
            config.shadowSettings.mode == render::DirectionalShadowMode::Csm
                ? static_cast<std::uint64_t>(config.shadowSettings.cascadeCount)
                : (config.shadowSettings.mode == render::DirectionalShadowMode::Single ? 1u : 0u);
        meta.shadowVramBytes = static_cast<std::uint64_t>(config.shadowSettings.resolution) *
                               static_cast<std::uint64_t>(config.shadowSettings.resolution) * 4u *
                               layers;
    }

    const auto sceneCamera = (*session)->activeCamera();
    if (!sceneCamera && !config.cameraOverride) {
        std::fputs("benchmark scene has no active camera\n", stderr);
        static_cast<void>((*session)->close());
        return 1;
    }
    const render::StaticCamera baseCamera = config.cameraOverride.value_or(*sceneCamera);
    meta.deviceName = (*session)->report().deviceName;
    meta.deviceApi = (*session)->report().deviceApi
                         ? formatVulkanApi(*(*session)->report().deviceApi)
                         : std::string("unknown");
    meta.driverVersion = (*session)->report().driverVersion;
    meta.instanceCount = (*session)->activeInstanceCount();
    meta.activePresentMode = (*session)->activePresentMode();

    if (!config.captureFrames.empty()) {
        const fs::path captureDir = config.outputDir / "captures";
        const auto presentCaptureStep = [&](const render::StaticCamera& cam,
                                            runtime::FrameScreenshot* shot) -> bool {
            if (auto ok = (*session)->setCamera(cam); !ok) {
                std::fprintf(
                    stderr, "benchmark capture setCamera failed: %s\n", ok.error().message.c_str());
                return false;
            }
            while (true) {
                const auto status = (*session)->presentFrame(
                    runtime::PresentFrameRequest{
                        .screenshot = shot,
                        .overlay = nullptr,
                        .pollPolicy = runtime::EventPollPolicy::PollAtEntry,
                    });
                if (!status || *status == runtime::FrameStatus::Closed) {
                    std::fputs("benchmark capture presentFrame failed\n", stderr);
                    return false;
                }
                if (*status == runtime::FrameStatus::Presented) {
                    return true;
                }
            }
        };

        for (const auto mode : config.captureModes) {
            render::PostProcessSettings modePp = config.postProcess;
            modePp.gtao.debugVisualize = false;
            modePp.gtao.debugRaw = false;
            modePp.gtao.debugView = render::GtaoDebugView::None;
            modePp.sharpen.debugView = render::SharpenDebugView::None;
            switch (mode) {
            case BenchmarkCaptureMode::Final:
                break;
            case BenchmarkCaptureMode::AoFiltered:
                modePp.gtao.debugVisualize = true;
                modePp.gtao.debugRaw = false;
                modePp.gtao.debugView = render::GtaoDebugView::SpatialAo;
                break;
            case BenchmarkCaptureMode::AoRaw:
                modePp.gtao.debugVisualize = true;
                modePp.gtao.debugRaw = true;
                modePp.gtao.debugView = render::GtaoDebugView::RawAo;
                break;
            case BenchmarkCaptureMode::AoTemporal:
                modePp.gtao.debugView = render::GtaoDebugView::TemporalAo;
                break;
            case BenchmarkCaptureMode::AoHistoryWeight:
                modePp.gtao.debugView = render::GtaoDebugView::HistoryWeight;
                break;
            case BenchmarkCaptureMode::AoRejectReason:
                modePp.gtao.debugView = render::GtaoDebugView::RejectReason;
                break;
            case BenchmarkCaptureMode::SharpenDelta:
                modePp.sharpen.debugView = render::SharpenDebugView::SharpenDelta;
                break;
            case BenchmarkCaptureMode::SharpenContrast:
                modePp.sharpen.debugView = render::SharpenDebugView::LocalContrastAmp;
                break;
            }
            if (auto ppOk = (*session)->setPostProcess(modePp); !ppOk) {
                std::fprintf(
                    stderr,
                    "benchmark capture setPostProcess failed: %s\n",
                    ppOk.error().message.c_str());
                static_cast<void>((*session)->close());
                return 1;
            }
            const bool isTemporalCapture =
                modePp.usesTaa() || modePp.gtao.usesTemporalAccumulation() ||
                modePp.gtao.usesTemporalSampling() || config.hzbSettings.usesTwoPass();
            if (isTemporalCapture) {
                const std::uint32_t maxFrame = *std::ranges::max_element(config.captureFrames);
                const std::uint32_t settleWarmup = (std::min)(config.warmupFrames, 32u);
                const auto cam0 = evaluateBenchmarkCamera(
                    baseCamera,
                    0u,
                    config.sampleFrames,
                    config.cameraPath,
                    config.cameraPathAmplitude);
                for (std::uint32_t w = 0u; w < settleWarmup; ++w) {
                    if (!presentCaptureStep(cam0, nullptr)) {
                        static_cast<void>((*session)->close());
                        return 1;
                    }
                }
                for (std::uint32_t f = 0u; f <= maxFrame; ++f) {
                    const bool wantShot =
                        std::ranges::find(config.captureFrames, f) != config.captureFrames.end();
                    const auto cam = evaluateBenchmarkCamera(
                        baseCamera,
                        f,
                        config.sampleFrames,
                        config.cameraPath,
                        config.cameraPathAmplitude);
                    runtime::FrameScreenshot shot{};
                    if (!presentCaptureStep(cam, wantShot ? &shot : nullptr)) {
                        static_cast<void>((*session)->close());
                        return 1;
                    }
                    if (wantShot) {
                        char nameBuf[64]{};
                        std::snprintf(
                            nameBuf,
                            sizeof(nameBuf),
                            "%.*s_f%04u.png",
                            static_cast<int>(captureModeName(mode).size()),
                            captureModeName(mode).data(),
                            f);
                        const fs::path pngPath = captureDir / nameBuf;
                        if (auto wrotePng = writePngAtomic(pngPath, shot); !wrotePng) {
                            std::fprintf(stderr, "%s\n", wrotePng.error().c_str());
                            static_cast<void>((*session)->close());
                            return 1;
                        }
                        meta.capturedFiles.push_back(std::string("captures/") + nameBuf);
                    }
                }
            } else {
                for (const std::uint32_t frameIdx : config.captureFrames) {
                    const auto cam = evaluateBenchmarkCamera(
                        baseCamera,
                        frameIdx,
                        config.sampleFrames,
                        config.cameraPath,
                        config.cameraPathAmplitude);
                    runtime::FrameScreenshot shot{};
                    for (int step = 0; step < 2; ++step) {
                        if (!presentCaptureStep(cam, step == 1 ? &shot : nullptr)) {
                            static_cast<void>((*session)->close());
                            return 1;
                        }
                    }
                    char nameBuf[64]{};
                    std::snprintf(
                        nameBuf,
                        sizeof(nameBuf),
                        "%.*s_f%04u.png",
                        static_cast<int>(captureModeName(mode).size()),
                        captureModeName(mode).data(),
                        frameIdx);
                    const fs::path pngPath = captureDir / nameBuf;
                    if (auto wrotePng = writePngAtomic(pngPath, shot); !wrotePng) {
                        std::fprintf(stderr, "%s\n", wrotePng.error().c_str());
                        static_cast<void>((*session)->close());
                        return 1;
                    }
                    meta.capturedFiles.push_back(std::string("captures/") + nameBuf);
                }
            }
        }
        const auto histStats = (*session)->mainViewHistoryStats();
        meta.colorHistoryVramBytes = histStats.colorHistoryVramBytes;
        meta.depthHistoryVramBytes = histStats.depthHistoryVramBytes;
        meta.aoHistoryVramBytes = histStats.aoHistoryVramBytes;
        meta.totalHistoryVramBytes = histStats.estimatedVramBytes;
        const core::EndResult closed = (*session)->close();
        if (closed.result != core::ResultKind::Success) {
            std::fputs("benchmark capture session did not close cleanly\n", stderr);
            return 1;
        }
        if (auto wrote = writeBenchmarkOutputs(config, meta, {}); !wrote) {
            std::fprintf(stderr, "%s\n", wrote.error().c_str());
            return 1;
        }
        std::printf(
            "benchmark=%s\nstatus=completed\nmode=capture_only\ncaptures=%zu\n",
            config.name.c_str(),
            meta.capturedFiles.size());
        std::fflush(stdout);
        return 0;
    }

    std::vector<BenchmarkCpuSample> cpuSamples;
    std::vector<runtime::GpuFrameTimings> gpuSamples;
    cpuSamples.reserve(static_cast<std::size_t>(config.repeats) * config.sampleFrames);
    gpuSamples.reserve(static_cast<std::size_t>(config.repeats) * config.sampleFrames);

    const auto presentOne = [&](const render::StaticCamera& cam,
                                bool recordSample,
                                std::uint32_t repeatIndex,
                                std::uint32_t sampleIndex) -> bool {
        if (auto ok = (*session)->setCamera(cam); !ok) {
            std::fprintf(stderr, "benchmark setCamera failed: %s\n", ok.error().message.c_str());
            return false;
        }
        while (true) {
            const auto status = (*session)->presentFrame(
                runtime::PresentFrameRequest{
                    .screenshot = nullptr,
                    .overlay = nullptr,
                    .pollPolicy = runtime::EventPollPolicy::PollAtEntry,
                });
            if (!status) {
                std::fprintf(
                    stderr, "benchmark presentFrame failed: %s\n", status.error().message.c_str());
                return false;
            }
            if (*status == runtime::FrameStatus::Closed) {
                std::fputs("benchmark window closed unexpectedly\n", stderr);
                return false;
            }
            if (*status == runtime::FrameStatus::Presented) {
                if (recordSample) {
                    cpuSamples.push_back(
                        BenchmarkCpuSample{repeatIndex, sampleIndex, (*session)->lastCpuTimings()});
                }
                auto completed = (*session)->takeCompletedGpuTimings();
                if (recordSample) {
                    gpuSamples.insert(gpuSamples.end(), completed.begin(), completed.end());
                }
                return true;
            }
        }
    };

    for (std::uint32_t repeat = 0u; repeat < config.repeats; ++repeat) {
        for (std::uint32_t w = 0u; w < config.warmupFrames; ++w) {
            const auto cam = evaluateBenchmarkCamera(
                baseCamera,
                w % config.sampleFrames,
                config.sampleFrames,
                config.cameraPath,
                config.cameraPathAmplitude);
            if (!presentOne(cam, false, repeat, 0u)) {
                static_cast<void>((*session)->close());
                return 1;
            }
        }
        // Drain warmup frames so warmup GPU timings never leak into the formal measurement round.
        if (auto drainedWarmup = (*session)->drainCompletedGpuTimings(); !drainedWarmup) {
            std::fprintf(
                stderr,
                "benchmark warmup drain failed: %s\n",
                drainedWarmup.error().message.c_str());
            static_cast<void>((*session)->close());
            return 1;
        }

        for (std::uint32_t s = 0u; s < config.sampleFrames; ++s) {
            const auto cam = evaluateBenchmarkCamera(
                baseCamera, s, config.sampleFrames, config.cameraPath, config.cameraPathAmplitude);
            if (!presentOne(cam, true, repeat, s)) {
                static_cast<void>((*session)->close());
                return 1;
            }
        }
        auto tailGpu = (*session)->drainCompletedGpuTimings();
        if (!tailGpu) {
            std::fprintf(
                stderr, "benchmark tail drain failed: %s\n", tailGpu.error().message.c_str());
            static_cast<void>((*session)->close());
            return 1;
        }
        gpuSamples.insert(gpuSamples.end(), tailGpu->begin(), tailGpu->end());
    }

    const auto histStats = (*session)->mainViewHistoryStats();
    meta.colorHistoryVramBytes = histStats.colorHistoryVramBytes;
    meta.depthHistoryVramBytes = histStats.depthHistoryVramBytes;
    meta.aoHistoryVramBytes = histStats.aoHistoryVramBytes;
    meta.totalHistoryVramBytes = histStats.estimatedVramBytes;
    for (const auto& gpu : gpuSamples) {
        if (gpu.additionalHzbMemoryBytes > meta.hzbExtraVramBytes) {
            meta.hzbExtraVramBytes = gpu.additionalHzbMemoryBytes;
        }
        if (gpu.triangleCount.has_value() && *gpu.triangleCount > meta.triangleCount) {
            meta.triangleCount = *gpu.triangleCount;
        }
    }

    const core::EndResult closed = (*session)->close();
    if (closed.result != core::ResultKind::Success) {
        std::fputs("benchmark session did not close cleanly\n", stderr);
        return 1;
    }

    const auto joined = joinBenchmarkSamples(cpuSamples, gpuSamples, config.cullMode);
    if (auto wrote = writeBenchmarkOutputs(config, meta, joined); !wrote) {
        std::fprintf(stderr, "%s\n", wrote.error().c_str());
        return 1;
    }
    std::printf(
        "benchmark=%s\nstatus=completed\ninstances=%u\nsamples=%zu\npresent_mode=%.*s\n",
        config.name.c_str(),
        meta.instanceCount,
        joined.size(),
        static_cast<int>(presentModeName(meta.activePresentMode).size()),
        presentModeName(meta.activePresentMode).data());
    std::fflush(stdout);
    return 0;
}

} // namespace ar::app
