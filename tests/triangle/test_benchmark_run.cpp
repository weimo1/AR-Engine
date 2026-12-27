#include "BenchmarkRun.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace {

namespace fs = std::filesystem;
using Json = nlohmann::json;

fs::path testOutputRoot() {
#ifdef _WIN32
    wchar_t output[4096]{};
    std::size_t length = 0;
    REQUIRE(_wgetenv_s(&length, output, std::size(output), L"AR_TEST_OUTPUT_ROOT") == 0);
    REQUIRE(length > 1);
    return output;
#else
    const auto* output = std::getenv("AR_TEST_OUTPUT_ROOT");
    REQUIRE(output != nullptr);
    return output;
#endif
}

struct TempDir {
    fs::path path;

    explicit TempDir(const fs::path& root)
        : path(
              root /
              ("bench-unit-" +
               std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))) {
        fs::create_directories(path);
    }

    ~TempDir() {
        std::error_code error;
        fs::remove_all(path, error);
    }
};

} // namespace

TEST_CASE(
    "BenchmarkRun parses specs, computes exact quantiles, joins CPU/GPU strictly by frameNumber, "
    "isolates overflow samples, and exports parseable CSV + JSON",
    "[app-benchmark-run]") {
    using namespace ar;
    const TempDir temp(testOutputRoot());
    const app::AppPaths paths{
        temp.path / "shaders",
        temp.path / "content",
        temp.path / "presets",
        temp.path / "default-out"};

    SECTION("loadBenchmarkConfig validates required fields and rejects bad configs") {
        const fs::path specPath = temp.path / "valid.json";
        {
            std::ofstream out(specPath, std::ios::binary);
            out << Json{{"version", 1}, {"name", "medium-heap-gpu"}, {"preset_version", "p6-v1"}, {"seed", 42}, {"binding", "descriptor_heap"}, {"cull", "gpu"}, {"present_mode", "immediate"}, {"width", 1280}, {"height", 720}, {"shadows", true}, {"shadow_resolution", 2048}, {"exposure_ev", 0.5}, {"warmup_frames", 8}, {"sample_frames", 60}, {"repeats", 2}, {"output_dir", "out_run"}}
                       .dump(2);
        }
        const auto loaded = app::loadBenchmarkConfig(specPath, paths);
        REQUIRE(loaded.has_value());
        CHECK(loaded->name == "medium-heap-gpu");
        CHECK(loaded->seed == 42u);
        CHECK(loaded->descriptorHeap);
        CHECK(loaded->cullMode == render::StaticCullMode::GpuCompute);
        CHECK(loaded->presentMode == rhi::PresentMode::Immediate);
        CHECK(loaded->scene == paths.content / "showroom" / "scene.json");
        CHECK(loaded->assetRoot == paths.content / "showroom" / "assets");
        CHECK(loaded->outputDir == temp.path / "out_run");
        CHECK(loaded->capacity == UINT32_MAX);

        // Reject invalid cull mode, invalid version, missing output_dir, half scene override.
        const auto writeBad = [&](const std::string& filename, const Json& j) {
            const fs::path p = temp.path / filename;
            std::ofstream out(p, std::ios::binary);
            out << j.dump();
            return p;
        };
        CHECK_FALSE(
            app::loadBenchmarkConfig(
                writeBad("bad_ver.json", {{"version", 2}, {"name", "a"}, {"output_dir", "o"}}),
                paths)
                .has_value());
        CHECK_FALSE(
            app::loadBenchmarkConfig(
                writeBad(
                    "bad_cull.json",
                    {{"version", 1}, {"name", "a"}, {"cull", "magic"}, {"output_dir", "o"}}),
                paths)
                .has_value());
        CHECK_FALSE(
            app::loadBenchmarkConfig(
                writeBad(
                    "half_scene.json",
                    {{"version", 1}, {"name", "a"}, {"scene", "s.json"}, {"output_dir", "o"}}),
                paths)
                .has_value());
        CHECK_FALSE(
            app::loadBenchmarkConfig(
                writeBad("no_out.json", {{"version", 1}, {"name", "a"}}), paths)
                .has_value());

        // Portable $USER_OUTPUT token resolves inside paths.output and rejects traversal.
        const auto portableSpec = app::loadBenchmarkConfig(
            writeBad(
                "portable.json",
                {{"version", 1},
                 {"name", "portable"},
                 {"output_dir", "$USER_OUTPUT/benchmark/demo"}}),
            paths);
        REQUIRE(portableSpec.has_value());
        CHECK(portableSpec->outputDir == paths.output / "benchmark" / "demo");
        CHECK_FALSE(
            app::loadBenchmarkConfig(
                writeBad(
                    "bad_escape.json",
                    {{"version", 1}, {"name", "bad"}, {"output_dir", "$USER_OUTPUT/../escape"}}),
                paths)
                .has_value());
        CHECK_FALSE(
            app::loadBenchmarkConfig(
                writeBad(
                    "bad_token.json",
                    {{"version", 1}, {"name", "bad"}, {"output_dir", "$USER_OUTPUT_X/a"}}),
                paths)
                .has_value());
    }

    SECTION("evaluateBenchmarkCamera produces unit quaternions and sweeps across frames") {
        render::StaticCamera base{};
        base.position = {0.F, 4.F, 12.F};
        base.orientation = {0.F, 0.F, 0.F, 1.F};
        const auto c0 = app::evaluateBenchmarkCamera(base, 0u, 100u);
        const auto c25 = app::evaluateBenchmarkCamera(base, 25u, 100u);
        const auto c75 = app::evaluateBenchmarkCamera(base, 75u, 100u);
        const auto normSq = [](const std::array<float, 4>& q) {
            return q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
        };
        CHECK(normSq(c0.orientation) == Catch::Approx(1.F).margin(1e-5F));
        CHECK(normSq(c25.orientation) == Catch::Approx(1.F).margin(1e-5F));
        CHECK(normSq(c75.orientation) == Catch::Approx(1.F).margin(1e-5F));
        CHECK(c25.orientation != c75.orientation);
        CHECK(c25.position[0] > base.position[0] + 0.5F);
        CHECK(c75.position[0] < base.position[0] - 0.5F);
    }

    SECTION("loadBenchmarkConfig parses GTAO settings, camera paths, and separated capture mode") {
        const auto writeSpec = [&](const std::string& filename, const Json& j) {
            const fs::path p = temp.path / filename;
            std::ofstream out(p, std::ios::binary);
            out << j.dump(2);
            return p;
        };

        const auto gtaoSpec = app::loadBenchmarkConfig(
            writeSpec(
                "gtao_valid.json",
                {{"version", 1},
                 {"name", "sponza-1080p-compute-18"},
                 {"binding", "descriptor_heap"},
                 {"cull", "gpu"},
                 {"environment", "constant"},
                 {"camera_path", "corner_reveal"},
                 {"camera_path_amplitude", 1.5},
                 {"camera",
                  {{"position", {9.0, 1.65, 0.0}},
                   {"orientation", {0.0, 0.70710678, 0.0, 0.70710678}},
                   {"fov_y", 1.03},
                   {"near", 0.05},
                   {"far", 100.0}}},
                 {"post_process",
                  {{"gtao",
                    {{"enabled", true},
                     {"sampling", "balanced18"},
                     {"depth_mips", true},
                     {"depth_backend", "compute"},
                     {"smooth_depth_lod", true},
                     {"radius_meters", 0.85},
                     {"strength", 1.1},
                     {"falloff", 0.6}}}}},
                 {"width", 1920},
                 {"height", 1080},
                 {"warmup_frames", 16},
                 {"sample_frames", 60},
                 {"capture_frames", {0, 30, 59}},
                 {"capture_modes", {"final", "ao_filtered", "ao_raw"}},
                 {"output_dir", "gtao_out"}}),
            paths);
        REQUIRE(gtaoSpec.has_value());
        CHECK(gtaoSpec->environment == render::EnvironmentPreset::Constant);
        CHECK(gtaoSpec->cameraPath == app::BenchmarkCameraPath::CornerReveal);
        REQUIRE(gtaoSpec->cameraPathAmplitude.has_value());
        CHECK(*gtaoSpec->cameraPathAmplitude == Catch::Approx(1.5F));
        REQUIRE(gtaoSpec->cameraOverride.has_value());
        CHECK(gtaoSpec->cameraOverride->position[0] == Catch::Approx(9.0F));
        CHECK(gtaoSpec->postProcess.gtao.enabled);
        CHECK(gtaoSpec->postProcess.gtao.sampling == render::GtaoSampling::Balanced18);
        CHECK(gtaoSpec->postProcess.gtao.depthMips);
        CHECK(gtaoSpec->postProcess.gtao.depthBackend == render::GtaoDepthBackend::Compute);
        CHECK(gtaoSpec->postProcess.gtao.smoothDepthLod);
        CHECK(gtaoSpec->postProcess.gtao.radiusMeters == Catch::Approx(0.85F));
        REQUIRE(gtaoSpec->captureFrames.size() == 3u);
        REQUIRE(gtaoSpec->captureModes.size() == 3u);

        CHECK_FALSE(
            app::loadBenchmarkConfig(
                writeSpec(
                    "bad_backend.json",
                    {{"version", 1},
                     {"name", "bad"},
                     {"post_process", {{"gtao", {{"depth_backend", "vulkan"}}}}},
                     {"output_dir", "o"}}),
                paths)
                .has_value());
        CHECK_FALSE(
            app::loadBenchmarkConfig(
                writeSpec(
                    "bad_capture_idx.json",
                    {{"version", 1},
                     {"name", "bad"},
                     {"sample_frames", 10},
                     {"capture_frames", {10}},
                     {"output_dir", "o"}}),
                paths)
                .has_value());
        CHECK_FALSE(
            app::loadBenchmarkConfig(
                writeSpec(
                    "bad_path.json",
                    {{"version", 1},
                     {"name", "bad"},
                     {"camera_path", "teleport"},
                     {"output_dir", "o"}}),
                paths)
                .has_value());

        const auto aoExp = app::loadBenchmarkConfig(
            writeSpec(
                "gtao_ao_exp.json",
                {{"version", 1},
                 {"name", "gtao-ao-exp"},
                 {"post_process",
                  {{"gtao",
                    {{"enabled", true},
                     {"eval_backend", "compute"},
                     {"blur_backend", "compute_shared16"},
                     {"thickness_mode", "xegtao_comp"},
                     {"thickness_heuristic", 0.5},
                     {"max_screen_radius_px", 256}}}}},
                 {"output_dir", "out-exp"}}),
            paths);
        REQUIRE(aoExp.has_value());
        CHECK(aoExp->postProcess.gtao.evalBackend == render::GtaoEvalBackend::Compute);
        CHECK(aoExp->postProcess.gtao.blurBackend == render::GtaoBlurBackend::ComputeShared16);
        CHECK(
            aoExp->postProcess.gtao.thicknessMode == render::GtaoThicknessMode::XeGtaoCompensation);
        CHECK(aoExp->postProcess.gtao.thicknessHeuristic == Catch::Approx(0.5F));
        CHECK(aoExp->postProcess.gtao.maxScreenRadiusPx == 256u);
        CHECK_FALSE(
            app::loadBenchmarkConfig(
                writeSpec(
                    "bad_blur.json",
                    {{"version", 1},
                     {"name", "bad"},
                     {"post_process", {{"gtao", {{"blur_backend", "lds32"}}}}},
                     {"output_dir", "o"}}),
                paths)
                .has_value());

        const auto ppSpec = app::loadBenchmarkConfig(
            writeSpec(
                "postprocess_t132.json",
                {{"version", 1},
                 {"name", "t132-pp"},
                 {"post_process",
                  {{"bloom",
                    {{"enabled", true},
                     {"threshold", 1.1},
                     {"intensity", 0.3},
                     {"knee", 0.4},
                     {"mip_count", 6}}},
                   {"fxaa",
                    {{"enabled", true},
                     {"contrast_threshold", 0.04},
                     {"relative_threshold", 0.15},
                     {"subpixel_quality", 0.6}}},
                   {"tone_mapping", {{"mode", "agx"}}}}},
                 {"output_dir", "out-pp"}}),
            paths);
        REQUIRE(ppSpec.has_value());
        CHECK(ppSpec->postProcess.bloom.enabled);
        CHECK(ppSpec->postProcess.bloom.threshold == Catch::Approx(1.1F));
        CHECK(ppSpec->postProcess.bloom.intensity == Catch::Approx(0.3F));
        CHECK(ppSpec->postProcess.bloom.knee == Catch::Approx(0.4F));
        CHECK(ppSpec->postProcess.bloom.mipCount == 6u);
        CHECK(ppSpec->postProcess.fxaa.enabled);
        CHECK(ppSpec->postProcess.fxaa.subpixelQuality == Catch::Approx(0.6F));
        CHECK(ppSpec->postProcess.toneMapping.mode == render::ToneMapMode::AgX);
        const auto ta0910Spec = app::loadBenchmarkConfig(
            writeSpec(
                "ta09_ta10.json",
                {{"version", 1},
                 {"name", "ta09-ta10"},
                 {"post_process",
                  {{"aa_mode", "taa"},
                   {"sharpen", {{"mode", "rcas"}, {"strength", 0.45}}},
                   {"gtao",
                    {{"enabled", true},
                     {"temporal_sampling", true},
                     {"temporal_enabled", true},
                     {"temporal_history_weight", 0.85},
                     {"temporal_variance_gamma", 1.35}}}}},
                 {"capture_frames", Json::array({0})},
                 {"capture_modes",
                  Json::array({"final", "ao_temporal", "ao_reject_reason", "sharpen_delta"})},
                 {"output_dir", "o"}}),
            paths);
        REQUIRE(ta0910Spec.has_value());
        CHECK(ta0910Spec->postProcess.sharpen.mode == render::SharpenMode::Rcas);
        CHECK(ta0910Spec->postProcess.sharpen.strength == Catch::Approx(0.45F));
        CHECK(ta0910Spec->postProcess.gtao.temporalSampling);
        CHECK(ta0910Spec->postProcess.gtao.temporalEnabled);
        CHECK(ta0910Spec->postProcess.gtao.temporalHistoryWeight == Catch::Approx(0.85F));
        CHECK(ta0910Spec->postProcess.gtao.temporalVarianceGamma == Catch::Approx(1.35F));
        CHECK(ta0910Spec->captureModes.size() == 4u);
        CHECK_FALSE(
            app::loadBenchmarkConfig(
                writeSpec(
                    "bad_sharpen.json",
                    {{"version", 1},
                     {"name", "bad"},
                     {"post_process", {{"sharpen", {{"mode", "lanczos_99"}}}}},
                     {"output_dir", "o"}}),
                paths)
                .has_value());
        CHECK_FALSE(
            app::loadBenchmarkConfig(
                writeSpec(
                    "bad_tm.json",
                    {{"version", 1},
                     {"name", "bad"},
                     {"post_process", {{"tone_mapping", {{"mode", "filmic_v9"}}}}},
                     {"output_dir", "o"}}),
                paths)
                .has_value());

        render::StaticCamera base{};
        base.position = {9.F, 1.65F, 0.F};
        base.orientation = {0.F, 0.70710678F, 0.F, 0.70710678F}; // Looking down -X, right = -Z.
        const auto s0 =
            app::evaluateBenchmarkCamera(base, 0u, 60u, app::BenchmarkCameraPath::Static);
        const auto s59 =
            app::evaluateBenchmarkCamera(base, 59u, 60u, app::BenchmarkCameraPath::Static);
        CHECK(s0.position == s59.position);
        CHECK(s0.orientation == s59.orientation);

        const auto st0 =
            app::evaluateBenchmarkCamera(base, 0u, 60u, app::BenchmarkCameraPath::Strafe, 1.5F);
        const auto st59 =
            app::evaluateBenchmarkCamera(base, 59u, 60u, app::BenchmarkCameraPath::Strafe, 1.5F);
        CHECK(st0.position[2] == Catch::Approx(1.5F).margin(1e-3F));
        CHECK(st59.position[2] == Catch::Approx(-1.5F).margin(1e-3F));

        const auto ad0 =
            app::evaluateBenchmarkCamera(base, 0u, 60u, app::BenchmarkCameraPath::Advance, 4.0F);
        const auto ad59 =
            app::evaluateBenchmarkCamera(base, 59u, 60u, app::BenchmarkCameraPath::Advance, 4.0F);
        CHECK(ad0.position[0] == Catch::Approx(9.0F).margin(1e-3F));
        CHECK(ad59.position[0] == Catch::Approx(5.0F).margin(1e-3F));
        CHECK(ad59.position[1] == Catch::Approx(1.65F).margin(1e-4F));

        const auto cr0 = app::evaluateBenchmarkCamera(
            base, 0u, 60u, app::BenchmarkCameraPath::CornerReveal, 1.6F);
        const auto cr59 = app::evaluateBenchmarkCamera(
            base, 59u, 60u, app::BenchmarkCameraPath::CornerReveal, 1.6F);
        CHECK(cr0.position != cr59.position);
        CHECK(cr0.orientation != cr59.orientation);
    }

    SECTION("computeMetricStats calculates exact median, P95, min, max, mean") {
        const std::vector<double> values{10.0, 2.0, 4.0, 8.0, 6.0, 12.0, 14.0, 16.0, 18.0, 20.0};
        const auto stats = app::computeMetricStats(values, 2u);
        CHECK(stats.sampleCount == 10u);
        CHECK(stats.missingCount == 2u);
        REQUIRE(stats.minMs.has_value());
        REQUIRE(stats.medianMs.has_value());
        REQUIRE(stats.p95Ms.has_value());
        REQUIRE(stats.maxMs.has_value());
        REQUIRE(stats.meanMs.has_value());
        CHECK(*stats.minMs == Catch::Approx(2.0));
        CHECK(*stats.maxMs == Catch::Approx(20.0));
        CHECK(*stats.medianMs == Catch::Approx(11.0));
        // 0.95 * (10 - 1) = 8.55 => 18.0 * 0.45 + 20.0 * 0.55 = 19.1
        CHECK(*stats.p95Ms == Catch::Approx(19.1));
        CHECK(*stats.meanMs == Catch::Approx(11.0));
    }

    SECTION("joinBenchmarkSamples joins strictly by frameNumber and isolates overflowed samples") {
        std::vector<app::BenchmarkCpuSample> cpuSamples{
            {0u,
             0u,
             render::CpuFrameTimings{
                 .frameNumber = 10u,
                 .cullMs = 0.25,
                 .recordSubmitMs = 0.50,
                 .totalCpuMs = 0.75,
                 .visibleCount = 100u,
                 .drawCount = 100u,
                 .overflowed = false,
             }},
            {0u,
             1u,
             render::CpuFrameTimings{
                 .frameNumber = 11u,
                 .cullMs = 0.35,
                 .recordSubmitMs = 0.60,
                 .totalCpuMs = 0.95,
                 .visibleCount = 110u,
                 .drawCount = 110u,
                 .overflowed = false,
             }},
            // Frame 12 has missing GPU sample; must NOT pull frame 99!
            {0u,
             2u,
             render::CpuFrameTimings{
                 .frameNumber = 12u,
                 .cullMs = 0.45,
                 .recordSubmitMs = 0.70,
                 .totalCpuMs = 1.15,
                 .visibleCount = 120u,
                 .drawCount = 120u,
                 .overflowed = false,
             }},
            // Frame 13 overflowed; must be excluded from formal stats and counted separately!
            {0u,
             3u,
             render::CpuFrameTimings{
                 .frameNumber = 13u,
                 .cullMs = 9.99,
                 .recordSubmitMs = 9.99,
                 .totalCpuMs = 19.98,
                 .visibleCount = 500u,
                 .drawCount = 128u,
                 .overflowed = true,
             }},
        };
        std::vector<render::GpuFrameTimings> gpuSamples{
            render::GpuFrameTimings{
                .frameNumber = 99u,
                .available = true,
                .unavailableReason = {},
                .shadowMs = 0.1,
                .cullMs = std::nullopt,
                .geometryMs = 1.0,
                .lightingMs = 0.2,
                .skyboxMs = std::nullopt,
                .displayMs = 0.1,
                .overlayMs = std::nullopt,
                .totalGpuMs = 1.4,
            },
            render::GpuFrameTimings{
                .frameNumber = 11u,
                .available = true,
                .unavailableReason = {},
                .shadowMs = 0.2,
                .cullMs = std::nullopt,
                .geometryMs = 2.0,
                .lightingMs = 0.4,
                .skyboxMs = std::nullopt,
                .displayMs = 0.2,
                .overlayMs = std::nullopt,
                .totalGpuMs = 2.8,
                .gtaoDepthMs = 0.08,
                .gtaoMainMs = 0.42,
                .gtaoBlurMs = 0.16,
                .gtaoTotalMs = 0.66,
                .bloomMs = 0.22,
                .fxaaMs = 0.14,
            },
            render::GpuFrameTimings{
                .frameNumber = 10u,
                .available = true,
                .unavailableReason = {},
                .shadowMs = 0.1,
                .cullMs = std::nullopt,
                .geometryMs = 1.0,
                .lightingMs = 0.3,
                .skyboxMs = std::nullopt,
                .displayMs = 0.1,
                .overlayMs = std::nullopt,
                .totalGpuMs = 1.5,
                .gtaoDepthMs = 0.06,
                .gtaoMainMs = 0.38,
                .gtaoBlurMs = 0.14,
                .gtaoTotalMs = 0.58,
                .bloomMs = 0.18,
                .taaMs = 0.24,
                .fxaaMs = 0.10,
            },
            render::GpuFrameTimings{
                .frameNumber = 13u,
                .available = true,
                .unavailableReason = {},
                .shadowMs = 0.5,
                .cullMs = std::nullopt,
                .geometryMs = 5.0,
                .lightingMs = 0.5,
                .skyboxMs = std::nullopt,
                .displayMs = 0.5,
                .overlayMs = std::nullopt,
                .totalGpuMs = 6.5,
            },
        };

        const auto joined =
            app::joinBenchmarkSamples(cpuSamples, gpuSamples, render::StaticCullMode::CpuFrustum);
        REQUIRE(joined.size() == 4u);
        CHECK(joined[0].frameNumber == 10u);
        CHECK(joined[0].gpuAvailable);
        CHECK(joined[0].gpuTotalMs == Catch::Approx(1.5));
        CHECK(joined[1].frameNumber == 11u);
        CHECK(joined[1].gpuAvailable);
        CHECK(joined[1].gpuTotalMs == Catch::Approx(2.8));
        CHECK(joined[2].frameNumber == 12u);
        CHECK_FALSE(joined[2].gpuAvailable);
        CHECK_FALSE(joined[2].gpuUnavailableReason.empty());
        CHECK_FALSE(joined[2].gpuTotalMs.has_value());
        CHECK(joined[3].overflowed);

        app::BenchmarkConfig cfg{};
        cfg.name = "unit-export";
        cfg.cullMode = render::StaticCullMode::CpuFrustum;
        cfg.outputDir = temp.path / "exported";
        app::BenchmarkSummaryMetadata meta{};
        meta.deviceName = "TestGPU";
        meta.deviceApi = "1.4.0";
        meta.buildConfiguration = "Debug";
        meta.buildIdentity = "abc123";
        meta.instanceCount = 256u;
        meta.activePresentMode = rhi::PresentMode::Immediate;

        REQUIRE(app::writeBenchmarkOutputs(cfg, meta, joined).has_value());
        REQUIRE(fs::is_regular_file(cfg.outputDir / "frames.csv"));
        REQUIRE(fs::is_regular_file(cfg.outputDir / "summary.json"));

        std::ifstream summaryStream(cfg.outputDir / "summary.json");
        Json summary;
        summaryStream >> summary;
        CHECK(summary.at("status") == "completed");
        CHECK(summary.at("total_recorded_samples") == 4u);
        CHECK(summary.at("formal_non_overflow_samples") == 3u);
        CHECK(summary.at("overflow_sample_count") == 1u);
        CHECK(summary.at("metrics").at("cpu_cull_ms").at("sample_count") == 3u);
        CHECK(
            summary.at("metrics").at("cpu_cull_ms").at("median_ms").get<double>() ==
            Catch::Approx(0.35));
        CHECK(summary.at("metrics").at("gpu_total_ms").at("sample_count") == 2u);
        CHECK(summary.at("metrics").at("gpu_total_ms").at("missing_count") == 1u);
        CHECK(
            summary.at("metrics").at("gpu_total_ms").at("median_ms").get<double>() ==
            Catch::Approx(2.15));
        CHECK(summary.at("metrics").at("gpu_gtao_depth_ms").at("sample_count") == 2u);
        CHECK(
            summary.at("metrics").at("gpu_gtao_depth_ms").at("median_ms").get<double>() ==
            Catch::Approx(0.07));
        CHECK(
            summary.at("metrics").at("gpu_gtao_main_ms").at("median_ms").get<double>() ==
            Catch::Approx(0.40));
        CHECK(
            summary.at("metrics").at("gpu_gtao_blur_ms").at("median_ms").get<double>() ==
            Catch::Approx(0.15));
        CHECK(
            summary.at("metrics").at("gpu_gtao_total_ms").at("median_ms").get<double>() ==
            Catch::Approx(0.62));
        CHECK(
            summary.at("metrics").at("gpu_bloom_ms").at("median_ms").get<double>() ==
            Catch::Approx(0.20));
        CHECK(
            summary.at("metrics").at("gpu_fxaa_ms").at("median_ms").get<double>() ==
            Catch::Approx(0.12));
        CHECK(summary.at("metrics").at("gpu_taa_ms").at("sample_count") == 1u);
        CHECK(
            summary.at("metrics").at("gpu_taa_ms").at("median_ms").get<double>() ==
            Catch::Approx(0.24));
        CHECK(summary.at("metrics").at("gpu_cull_ms").at("sample_count") == 0u);
    }

    SECTION(
        "loadBenchmarkConfig parses post_process.aa_mode and taa parameters and rejects invalid "
        "values") {
        const auto writeSpec = [&](const std::string& filename, const Json& j) {
            const fs::path p = temp.path / filename;
            std::ofstream out(p, std::ios::binary);
            out << j.dump(2);
            return p;
        };

        const auto taaSpec = app::loadBenchmarkConfig(
            writeSpec(
                "taa_valid.json",
                {{"version", 1},
                 {"name", "sponza-1080p-taa"},
                 {"binding", "descriptor_heap"},
                 {"post_process",
                  {{"aa_mode", "taa"},
                   {"taa",
                    {{"clip_mode", "variance"},
                     {"velocity_dilation", "cross5"},
                     {"history_filter", "catmull_rom"},
                     {"current_filter", "blackman_harris"},
                     {"adaptive_weight", true},
                     {"karis_weighting", true},
                     {"sky_rotation_reprojection", true},
                     {"depth_disocclusion", true},
                     {"base_history_weight", 0.9},
                     {"min_history_weight", 0.05},
                     {"variance_gamma", 1.25},
                     {"depth_abs_tolerance", 0.08},
                     {"depth_rel_tolerance", 0.03},
                     {"velocity_rejection_scale", 0.04},
                     {"reactive_strength", 0.85}}}}},
                 {"output_dir", "taa_out"}}),
            paths);
        REQUIRE(taaSpec.has_value());
        CHECK(taaSpec->postProcess.aaMode == render::AntiAliasingMode::Taa);
        CHECK(taaSpec->postProcess.usesTaa());
        CHECK_FALSE(taaSpec->postProcess.usesFxaa());
        CHECK(taaSpec->postProcess.taa.clipMode == render::TaaClipMode::VarianceClip);
        CHECK(taaSpec->postProcess.taa.velocityDilation == render::TaaVelocityDilation::Cross5);
        CHECK(taaSpec->postProcess.taa.historyFilter == render::TaaHistoryFilter::CatmullRom5Tap);
        CHECK(taaSpec->postProcess.taa.currentFilter == render::TaaCurrentFilter::Gaussian3x3);
        CHECK(taaSpec->postProcess.taa.varianceGamma == Catch::Approx(1.25F));
        CHECK(taaSpec->postProcess.taa.reactiveStrength == Catch::Approx(0.85F));

        CHECK_FALSE(
            app::loadBenchmarkConfig(
                writeSpec(
                    "bad_aa_mode.json",
                    {{"version", 1},
                     {"name", "bad-aa"},
                     {"post_process", {{"aa_mode", "msaa"}}},
                     {"output_dir", "o"}}),
                paths)
                .has_value());
        CHECK_FALSE(
            app::loadBenchmarkConfig(
                writeSpec(
                    "bad_taa_clip.json",
                    {{"version", 1},
                     {"name", "bad-clip"},
                     {"post_process", {{"aa_mode", "taa"}, {"taa", {{"clip_mode", "unknown"}}}}},
                     {"output_dir", "o"}}),
                paths)
                .has_value());
        CHECK_FALSE(
            app::loadBenchmarkConfig(
                writeSpec(
                    "bad_taa_gamma.json",
                    {{"version", 1},
                     {"name", "bad-gamma"},
                     {"post_process", {{"aa_mode", "taa"}, {"taa", {{"variance_gamma", 99.0}}}}},
                     {"output_dir", "o"}}),
                paths)
                .has_value());
    }
}

TEST_CASE("Benchmark replacement preserves an existing directory", "[app-benchmark-run]") {
    const TempDir temp(testOutputRoot());
    ar::app::BenchmarkConfig config{};
    config.outputDir = temp.path;
    fs::create_directory(temp.path / "frames.csv");
    ar::app::BenchmarkSummaryMetadata metadata{};
    CHECK_FALSE(ar::app::writeBenchmarkOutputs(config, metadata, {}));
    CHECK(fs::is_directory(temp.path / "frames.csv"));
    for (const auto& entry : fs::directory_iterator(temp.path)) {
        CHECK(entry.path().filename().string().find(".tmp.") == std::string::npos);
    }
}

#ifdef _WIN32
TEST_CASE(
    "Benchmark replace failure keeps previous bytes and cleans its temporary",
    "[app-benchmark-run]") {
    const TempDir temp(testOutputRoot());
    const auto target = temp.path / "frames.csv";
    {
        std::ofstream output(target);
        output << "previous benchmark";
    }
    struct Lock {
        HANDLE handle;
        ~Lock() {
            if (handle != INVALID_HANDLE_VALUE) {
                CloseHandle(handle);
            }
        }
    } lock{CreateFileW(
        target.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr)};
    REQUIRE(lock.handle != INVALID_HANDLE_VALUE);
    ar::app::BenchmarkConfig config{};
    config.outputDir = temp.path;
    ar::app::BenchmarkSummaryMetadata metadata{};
    CHECK_FALSE(ar::app::writeBenchmarkOutputs(config, metadata, {}));
    std::ifstream input(target);
    std::string contents{std::istreambuf_iterator<char>(input), {}};
    CHECK(contents == "previous benchmark");
    for (const auto& entry : fs::directory_iterator(temp.path)) {
        CHECK(entry.path().filename().string().find(".tmp.") == std::string::npos);
    }
}
#endif
