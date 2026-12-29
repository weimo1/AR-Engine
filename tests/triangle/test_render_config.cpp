#include "editor/app/config/RenderConfig.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

namespace {

namespace fs = std::filesystem;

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
    explicit TempDir(const char* prefix) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = testOutputRoot() / (std::string(prefix) + "_" + std::to_string(stamp));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

void writeBinary(const fs::path& path, std::string_view content) {
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    REQUIRE(out.good());
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.flush();
    REQUIRE(out.good());
}

std::string readText(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    REQUIRE(in.good());
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

} // namespace

TEST_CASE(
    "RenderConfigStore layered workflow: baseline, project, user, save, clear",
    "[editor-render-config]") {
    const TempDir dir("ar_rcfg_workflow");
    const fs::path projectIni = dir.path / "config" / "rendering.ini";
    const fs::path userIni = dir.path / "output" / "editor" / "config" / "user.ini";
    const fs::path defaultIni = dir.path / "output" / "editor" / "config" / "default.ini";

    // 1. Missing files -> standard baseline (Bloom disabled, matches PostProcessSettings{}).
    {
        ar::app::RenderConfigStore store;
        const auto loaded =
            store.load(ar::app::RenderConfigBaseline::Standard, projectIni, userIni, defaultIni);
        CHECK(loaded.resolved == ar::render::PostProcessSettings{});
        CHECK(loaded.errors.empty());
        CHECK(loaded.warnings.empty());
        CHECK_FALSE(store.hasUnsavedChanges());
    }

    // 2. Project enables Bloom at 0.30, User overrides to 0.45.
    const std::string projectContent = "[Bloom]\n"
                                       "r.bloom.enabled=true\n"
                                       "r.bloom.intensity=0.30\n";
    writeBinary(projectIni, projectContent);
    writeBinary(userIni, "[Bloom]\nr.bloom.intensity=0.45\n");

    ar::app::RenderConfigStore store;
    const auto loaded =
        store.load(ar::app::RenderConfigBaseline::Standard, projectIni, userIni, defaultIni);
    CHECK(loaded.projectIniLoaded);
    CHECK(loaded.userIniLoaded);
    CHECK(loaded.errors.empty());
    CHECK(loaded.resolved.bloom.enabled == true);
    CHECK(loaded.resolved.bloom.intensity == Catch::Approx(0.45F));

    const auto snap0 = store.snapshot();
    REQUIRE(snap0.findKey("r.bloom.enabled") != nullptr);
    CHECK(snap0.findKey("r.bloom.enabled")->source == ar::app::ConfigValueSource::ProjectIni);
    CHECK(snap0.findKey("r.bloom.intensity")->source == ar::app::ConfigValueSource::UserIni);

    // 3. Session edit to 0.60 without saving -> reload still sees 0.45.
    ar::render::PostProcessSettings active = loaded.resolved;
    {
        auto grayscale = active;
        grayscale.gtao.debugVisualize = true;
        auto raw = grayscale;
        raw.gtao.debugRaw = true;
        const auto preview = store.stagePostProcessEdit(grayscale, raw);
        REQUIRE(preview.has_value());
        CHECK_FALSE(preview->anyManagedChange);
        CHECK(preview->anyEffectiveValueChange);
        CHECK(preview->candidate.gtao.debugRaw);
        store.commitStagedEdit(*preview);
        CHECK_FALSE(store.hasUnsavedChanges());
    }
    ar::render::PostProcessSettings edited = active;
    edited.bloom.intensity = 0.60F;
    CHECK(active.gtao.sampling == ar::render::GtaoSampling::Baseline32);
    CHECK_FALSE(active.gtao.depthMips);
    CHECK_FALSE(active.gtao.smoothDepthLod);
    {
        auto fixed = active;
        fixed.gtao.depthMips = true;
        auto smooth = fixed;
        smooth.gtao.smoothDepthLod = true;
        const auto experiment = store.stagePostProcessEdit(fixed, smooth);
        REQUIRE(experiment.has_value());
        CHECK(experiment->anyEffectiveValueChange);
        CHECK_FALSE(experiment->anyManagedChange);
        CHECK(experiment->candidate.gtao.smoothDepthLod);
    }
    edited.gtao.depthMips = true;
    edited.gtao.sampling = ar::render::GtaoSampling::Radial16;
    const auto staged = store.stagePostProcessEdit(active, edited);
    REQUIRE(staged.has_value());
    CHECK(staged->anyManagedChange);
    store.commitStagedEdit(*staged);
    active = staged->candidate;
    CHECK(store.hasUnsavedChanges());
    CHECK(
        store.snapshot().findKey("r.bloom.intensity")->source ==
        ar::app::ConfigValueSource::SessionEdit);

    {
        ar::app::RenderConfigStore reopened;
        const auto reloaded =
            reopened.load(ar::app::RenderConfigBaseline::Standard, projectIni, userIni, defaultIni);
        CHECK(reloaded.resolved.bloom.intensity == Catch::Approx(0.45F));
    }

    // 4. Explicit save -> reload sees 0.60; project INI untouched.
    REQUIRE(store.saveUserIni().has_value());
    CHECK_FALSE(store.hasUnsavedChanges());
    CHECK(readText(projectIni) == projectContent);
    {
        ar::app::RenderConfigStore reopened;
        const auto reloaded =
            reopened.load(ar::app::RenderConfigBaseline::Standard, projectIni, userIni, defaultIni);
        CHECK(reloaded.resolved.bloom.enabled == true);
        CHECK(reloaded.resolved.bloom.intensity == Catch::Approx(0.60F));
        CHECK(reloaded.resolved.gtao.depthMips);
        CHECK(reloaded.resolved.gtao.sampling == ar::render::GtaoSampling::Radial16);
        auto invalid = reloaded.resolved;
        invalid.gtao.sampling = static_cast<ar::render::GtaoSampling>(3);
        CHECK_FALSE(ar::render::isValidPostProcessSettings(invalid));
    }

    // 5. Clear user override for r.bloom.intensity and save -> reload falls back to Project 0.30.
    const auto cleared = store.stageClearUserOverride("r.bloom.intensity", active);
    REQUIRE(cleared.has_value());
    CHECK(cleared->candidate.bloom.intensity == Catch::Approx(0.30F));
    store.commitStagedEdit(*cleared);
    REQUIRE(store.saveUserIni().has_value());
    {
        ar::app::RenderConfigStore reopened;
        const auto reloaded =
            reopened.load(ar::app::RenderConfigBaseline::Standard, projectIni, userIni, defaultIni);
        CHECK(reloaded.resolved.bloom.enabled == true);
        CHECK(reloaded.resolved.bloom.intensity == Catch::Approx(0.30F));
        CHECK(
            reopened.snapshot().findKey("r.bloom.intensity")->source ==
            ar::app::ConfigValueSource::ProjectIni);
    }
}

TEST_CASE(
    "RenderConfigStore validates UTF-8, BOM, CRLF, unknown keys, bounds, and atomic rollback",
    "[editor-render-config]") {
    const TempDir dir("ar_rcfg_edge");
    const fs::path utf8Subdir = dir.path / fs::path(u8"中文配置目录");
    const fs::path projectIni = utf8Subdir / "rendering.ini";
    const fs::path userIni = utf8Subdir / "user.ini";
    const fs::path defaultIni = utf8Subdir / "default.ini";

    // UTF-8 BOM + CRLF + whitespace + unknown key + valid GTAO radiusMeters=8 (wider than UI
    // slider)
    const std::string bomCrlf =
        "\xEF\xBB\xBF"
        "; comment line\r\n"
        "# hash comment\r\n"
        "[GTAO]\r\n"
        "  r.gtao.enabled = true \r\n"
        "  r.gtao.sampling = 1 \r\n"
        "  r.gtao.radiusMeters = 8 \r\n"
        "  r.future.experimentalFlag = custom_value # inline text stays value\r\n";
    writeBinary(userIni, bomCrlf);

    ar::app::RenderConfigStore store;
    const auto loaded =
        store.load(ar::app::RenderConfigBaseline::Showcase, projectIni, userIni, defaultIni);
    CHECK(loaded.errors.empty());
    CHECK(loaded.warnings.size() == 1u);
    CHECK(loaded.warnings[0].key == "r.future.experimentalFlag");
    CHECK(loaded.resolved.bloom.enabled == true); // Showcase baseline preserved
    CHECK(loaded.resolved.bloom.threshold == Catch::Approx(1.25F));
    CHECK(loaded.resolved.fxaa.enabled == true);
    CHECK(loaded.resolved.gtao.enabled == true);
    CHECK(loaded.resolved.gtao.sampling == ar::render::GtaoSampling::Balanced18);
    CHECK(loaded.resolved.gtao.radiusMeters == Catch::Approx(8.0F));

    // Saving preserves unknown key verbatim.
    REQUIRE(store.saveUserIni().has_value());
    const std::string savedText = readText(userIni);
    CHECK(
        savedText.find("r.future.experimentalFlag = custom_value # inline text stays value") !=
        std::string::npos);

    // Invalid key at the end rejects the ENTIRE layer (no partial settings applied), and reports
    // structured key/source/line diagnostics without overwriting user preferences.
    writeBinary(
        userIni,
        "[Bloom]\n"
        "r.bloom.enabled=false\n"
        "[GTAO]\n"
        "r.gtao.radiusMeters=17\n");
    const auto badRange =
        store.load(ar::app::RenderConfigBaseline::Showcase, projectIni, userIni, defaultIni);
    REQUIRE(badRange.errors.size() == 1u);
    CHECK(badRange.errors[0].file == userIni);
    CHECK(badRange.errors[0].line == 4u);
    CHECK(badRange.errors[0].key == "r.gtao.radiusMeters");
    CHECK(badRange.userIniCorrupted);
    CHECK(badRange.resolved.bloom.enabled == true); // Showcase baseline intact, NOT partially false
    CHECK(badRange.resolved.gtao.radiusMeters == Catch::Approx(0.75F));

    // Corrupted user.ini refuses overwrite on save.
    const auto refusedSave = store.saveUserIni();
    CHECK_FALSE(refusedSave.has_value());

    // A malformed project.ini reports its structured source/key/line while keeping valid user.ini
    // preferences intact and savable.
    writeBinary(projectIni, "[Bloom]\nr.bloom.intensity=-0.5\n");
    writeBinary(userIni, "[Bloom]\nr.bloom.intensity=0.42\n");
    const auto badProjectGoodUser =
        store.load(ar::app::RenderConfigBaseline::Standard, projectIni, userIni, defaultIni);
    REQUIRE(badProjectGoodUser.errors.size() == 1u);
    CHECK(badProjectGoodUser.errors[0].file == projectIni);
    CHECK(badProjectGoodUser.errors[0].line == 2u);
    CHECK(badProjectGoodUser.errors[0].key == "r.bloom.intensity");
    CHECK_FALSE(badProjectGoodUser.projectIniLoaded);
    CHECK(badProjectGoodUser.userIniLoaded);
    CHECK_FALSE(badProjectGoodUser.userIniCorrupted);
    CHECK(badProjectGoodUser.resolved.bloom.intensity == Catch::Approx(0.42F));
    REQUIRE(store.snapshot().findKey("r.bloom.intensity") != nullptr);
    CHECK(
        store.snapshot().findKey("r.bloom.intensity")->source ==
        ar::app::ConfigValueSource::UserIni);
    CHECK(store.saveUserIni().has_value());
    fs::remove(projectIni);

    // Duplicate key rejects entire layer.
    writeBinary(
        userIni,
        "[Bloom]\n"
        "r.bloom.intensity=0.5\n"
        "r.bloom.intensity=0.8\n");
    const auto dupLayer =
        store.load(ar::app::RenderConfigBaseline::Standard, projectIni, userIni, defaultIni);
    CHECK_FALSE(dupLayer.errors.empty());
    CHECK(dupLayer.resolved.bloom.intensity == Catch::Approx(0.25F));

    // NaN / negative / invalid suffix / integer overflow all rejected.
    for (const char* badLine :
         {"r.bloom.threshold=NaN\n",
          "r.bloom.threshold=inf\n",
          "r.bloom.threshold=-0.1\n",
          "r.bloom.threshold=1.0abc\n",
          "r.gtao.radiusMeters=0\n",
          "r.bloom.mipCount=0\n",
          "r.bloom.mipCount=9\n",
          "r.bloom.enabled=1\n"}) {
        writeBinary(userIni, badLine);
        const auto res =
            store.load(ar::app::RenderConfigBaseline::Standard, projectIni, userIni, defaultIni);
        CHECK_FALSE(res.errors.empty());
    }

    // Export default.ini is deterministic and never read on startup.
    fs::remove(userIni);
    const auto cleanLoad =
        store.load(ar::app::RenderConfigBaseline::Standard, projectIni, userIni, defaultIni);
    REQUIRE(store.exportDefaultIni().has_value());
    const std::string exp1 = readText(defaultIni);
    REQUIRE(store.exportDefaultIni().has_value());
    const std::string exp2 = readText(defaultIni);
    CHECK(exp1 == exp2);
    CHECK(exp1.find("r.bloom.enabled=false") != std::string::npos);

    // Atomic replace failure preserves existing user.ini and dirty state, allowing retry.
    writeBinary(userIni, "[Bloom]\nr.bloom.intensity=0.40\n");
    const auto validLoad =
        store.load(ar::app::RenderConfigBaseline::Standard, projectIni, userIni, defaultIni);
    ar::render::PostProcessSettings edited = validLoad.resolved;
    edited.bloom.intensity = 0.90F;
    const auto staged = store.stagePostProcessEdit(validLoad.resolved, edited);
    REQUIRE(staged.has_value());
    store.commitStagedEdit(*staged);
    const auto failedSave =
        store.saveUserIni([](const fs::path&, const fs::path&) -> std::expected<void, std::string> {
            return std::unexpected("injected replace failure");
        });
    CHECK_FALSE(failedSave.has_value());
    CHECK(store.hasUnsavedChanges());
    CHECK(readText(userIni).find("0.40") != std::string::npos);

    // Retry succeeds cleanly.
    REQUIRE(store.saveUserIni().has_value());
    CHECK_FALSE(store.hasUnsavedChanges());
    CHECK(readText(userIni).find("0.9") != std::string::npos);

    // Invalid UTF-8 byte sequences are rejected cleanly and mark user.ini corrupted.
    for (const std::string badUtf8 :
         {std::string("[Bloom]\nr.bloom.enabled=true\n; \xFF\xFE\n"),
          std::string("[Bloom]\n; \xC0\xAF overlong\n"),
          std::string("[Bloom]\n; \xED\xA0\x80 surrogate\n"),
          std::string("[Bloom]\n; \xE4\xB8 truncated\n")}) {
        writeBinary(userIni, badUtf8);
        const auto badRes =
            store.load(ar::app::RenderConfigBaseline::Standard, projectIni, userIni, defaultIni);
        CHECK_FALSE(badRes.errors.empty());
        CHECK(badRes.userIniCorrupted);
        CHECK_FALSE(store.saveUserIni().has_value());
    }

    // Saving payload that exceeds kMaxIniFileBytes (e.g. near-limit unknown keys + new user
    // override) is rejected before replacing disk file, preserving old file and unsaved state.
    {
        std::string nearLimit;
        nearLimit.reserve(ar::app::kMaxIniFileBytes);
        nearLimit += "[Extra]\n";
        std::size_t idx = 0u;
        const std::string pad(200u, 'x');
        while (nearLimit.size() + 220u < ar::app::kMaxIniFileBytes) {
            nearLimit += "u.k" + std::to_string(idx++) + "=" + pad + "\n";
        }
        REQUIRE(nearLimit.size() < ar::app::kMaxIniFileBytes);
        writeBinary(userIni, nearLimit);
        const auto okLoad =
            store.load(ar::app::RenderConfigBaseline::Standard, projectIni, userIni, defaultIni);
        REQUIRE(okLoad.errors.empty());
        ar::render::PostProcessSettings editedAll = okLoad.resolved;
        editedAll.bloom.enabled = true;
        editedAll.bloom.threshold = 2.0F;
        editedAll.bloom.intensity = 0.8F;
        editedAll.bloom.knee = 0.7F;
        editedAll.bloom.mipCount = 7u;
        editedAll.fxaa.enabled = true;
        editedAll.gtao.enabled = true;
        editedAll.gtao.radiusMeters = 2.5F;
        editedAll.gtao.strength = 1.5F;
        editedAll.gtao.falloff = 0.5F;
        const auto stagedAll = store.stagePostProcessEdit(okLoad.resolved, editedAll);
        REQUIRE(stagedAll.has_value());
        store.commitStagedEdit(*stagedAll);
        const auto overLimitSave = store.saveUserIni();
        CHECK_FALSE(overLimitSave.has_value());
        CHECK(store.hasUnsavedChanges());
        CHECK(readText(userIni) == nearLimit);
    }

    // Cached snapshot reference stays stable across repeated reads and does not bump revision on
    // no-op.
    {
        fs::remove(userIni);
        const auto clean =
            store.load(ar::app::RenderConfigBaseline::Standard, projectIni, userIni, defaultIni);
        const auto* ptr1 = &store.snapshot();
        const auto* ptr2 = &store.snapshot();
        CHECK(ptr1 == ptr2);
        const auto revBefore = store.effectiveRevision();
        const auto noop = store.stagePostProcessEdit(clean.resolved, clean.resolved);
        REQUIRE(noop.has_value());
        CHECK_FALSE(noop->anyEffectiveValueChange);
        CHECK_FALSE(noop->anySourceChange);
        store.commitStagedEdit(*noop);
        CHECK(store.effectiveRevision() == revBefore);
    }

    // T132.5: ToneMapMode, Bloom, and FXAA persist cleanly across save/reload and reject invalid
    // bounds atomically without partial mutation.
    {
        fs::remove(userIni);
        fs::remove(projectIni);
        const auto init =
            store.load(ar::app::RenderConfigBaseline::Standard, projectIni, userIni, defaultIni);
        REQUIRE(init.errors.empty());
        CHECK(init.resolved.toneMapping.mode == ar::render::ToneMapMode::ACES);

        auto pp = init.resolved;
        pp.toneMapping.mode = ar::render::ToneMapMode::Neutral;
        pp.bloom.enabled = true;
        pp.bloom.threshold = 1.4F;
        pp.bloom.intensity = 0.35F;
        pp.bloom.knee = 0.6F;
        pp.bloom.mipCount = 6u;
        pp.fxaa.enabled = true;

        const auto stagedT132 = store.stagePostProcessEdit(init.resolved, pp);
        REQUIRE(stagedT132.has_value());
        CHECK(stagedT132->anyManagedChange);
        store.commitStagedEdit(*stagedT132);
        REQUIRE(store.saveUserIni().has_value());
        CHECK_FALSE(store.hasUnsavedChanges());

        ar::app::RenderConfigStore reloadedStore;
        const auto reloaded = reloadedStore.load(
            ar::app::RenderConfigBaseline::Standard, projectIni, userIni, defaultIni);
        CHECK(reloaded.errors.empty());
        CHECK(reloaded.resolved.toneMapping.mode == ar::render::ToneMapMode::Neutral);
        CHECK(reloaded.resolved.bloom.enabled);
        CHECK(reloaded.resolved.bloom.threshold == Catch::Approx(1.4F));
        CHECK(reloaded.resolved.bloom.intensity == Catch::Approx(0.35F));
        CHECK(reloaded.resolved.bloom.knee == Catch::Approx(0.6F));
        CHECK(reloaded.resolved.bloom.mipCount == 6u);
        CHECK(reloaded.resolved.fxaa.enabled);
        REQUIRE(reloadedStore.snapshot().findKey("r.tonemap.mode") != nullptr);
        CHECK(
            reloadedStore.snapshot().findKey("r.tonemap.mode")->source ==
            ar::app::ConfigValueSource::UserIni);

        // Invalid r.tonemap.mode=4 rejects the entire user.ini layer atomically.
        writeBinary(
            userIni,
            "[Bloom]\n"
            "r.bloom.enabled=true\n"
            "[ToneMapping]\n"
            "r.tonemap.mode=4\n");
        ar::app::RenderConfigStore badStore;
        const auto bad =
            badStore.load(ar::app::RenderConfigBaseline::Standard, projectIni, userIni, defaultIni);
        REQUIRE(bad.errors.size() == 1u);
        CHECK(bad.errors[0].key == "r.tonemap.mode");
        CHECK(bad.userIniCorrupted);
        CHECK_FALSE(bad.resolved.bloom.enabled);
        CHECK(bad.resolved.toneMapping.mode == ar::render::ToneMapMode::ACES);
    }

    // TA-08: r.aa.mode (Off/FXAA/TAA) persistence, legacy r.fxaa.enabled migration, and atomic
    // rejection of out-of-range r.aa.mode.
    {
        fs::remove(userIni);
        fs::remove(projectIni);

        // Legacy INI with only r.fxaa.enabled=true (no r.aa.mode) maps cleanly to FXAA.
        writeBinary(userIni, "[FXAA]\nr.fxaa.enabled=true\n");
        ar::app::RenderConfigStore legacyStore;
        const auto legacy = legacyStore.load(
            ar::app::RenderConfigBaseline::Standard, projectIni, userIni, defaultIni);
        CHECK(legacy.errors.empty());
        CHECK(legacy.resolved.resolvedAntiAliasingMode() == ar::render::AntiAliasingMode::Fxaa);
        CHECK(legacy.resolved.usesFxaa());
        CHECK_FALSE(legacy.resolved.usesTaa());

        // Explicit r.aa.mode=2 (TAA) takes precedence over legacy r.fxaa.enabled=true.
        writeBinary(userIni, "[FXAA]\nr.fxaa.enabled=true\n[AntiAliasing]\nr.aa.mode=2\n");
        ar::app::RenderConfigStore taaStore;
        const auto taaLoaded =
            taaStore.load(ar::app::RenderConfigBaseline::Standard, projectIni, userIni, defaultIni);
        CHECK(taaLoaded.errors.empty());
        CHECK(taaLoaded.resolved.aaMode == ar::render::AntiAliasingMode::Taa);
        CHECK(taaLoaded.resolved.usesTaa());
        CHECK_FALSE(taaLoaded.resolved.usesFxaa());

        // Stage edit from Off -> TAA, save, and reload roundtrip.
        fs::remove(userIni);
        ar::app::RenderConfigStore saveStore;
        const auto base = saveStore.load(
            ar::app::RenderConfigBaseline::Standard, projectIni, userIni, defaultIni);
        REQUIRE(base.errors.empty());
        auto editedAa = base.resolved;
        editedAa.aaMode = ar::render::AntiAliasingMode::Taa;
        editedAa.fxaa.enabled = false;
        const auto stagedAa = saveStore.stagePostProcessEdit(base.resolved, editedAa);
        REQUIRE(stagedAa.has_value());
        CHECK(stagedAa->anyManagedChange);
        saveStore.commitStagedEdit(*stagedAa);
        REQUIRE(saveStore.saveUserIni().has_value());
        CHECK(readText(userIni).find("r.aa.mode=2") != std::string::npos);

        ar::app::RenderConfigStore reloadStore;
        const auto reloaded = reloadStore.load(
            ar::app::RenderConfigBaseline::Standard, projectIni, userIni, defaultIni);
        CHECK(reloaded.errors.empty());
        CHECK(reloaded.resolved.aaMode == ar::render::AntiAliasingMode::Taa);
        CHECK(reloaded.resolved.usesTaa());
        REQUIRE(reloadStore.snapshot().findKey("r.aa.mode") != nullptr);
        CHECK(
            reloadStore.snapshot().findKey("r.aa.mode")->source ==
            ar::app::ConfigValueSource::UserIni);

        // Invalid r.aa.mode=3 atomically rejects user.ini.
        writeBinary(userIni, "[Bloom]\nr.bloom.enabled=true\n[AntiAliasing]\nr.aa.mode=3\n");
        ar::app::RenderConfigStore badAaStore;
        const auto badAa = badAaStore.load(
            ar::app::RenderConfigBaseline::Standard, projectIni, userIni, defaultIni);
        REQUIRE(badAa.errors.size() == 1u);
        CHECK(badAa.errors[0].key == "r.aa.mode");
        CHECK(badAa.userIniCorrupted);
        CHECK_FALSE(badAa.resolved.bloom.enabled);
        CHECK_FALSE(badAa.resolved.usesTaa());
    }

    // E4b T138: [Shadow] CSM config persistence, string alias parsing, clear/factory reset,
    // and atomic rejection of invalid shadow parameters.
    {
        fs::remove(userIni);
        fs::remove(projectIni);

        ar::app::RenderConfigStore shadowStore;
        const auto init = shadowStore.load(
            ar::app::RenderConfigBaseline::Standard, projectIni, userIni, defaultIni);
        REQUIRE(init.errors.empty());
        CHECK(init.resolvedShadow == ar::render::DirectionalShadowSettings{});

        auto editedShadow = init.resolvedShadow;
        editedShadow.mode = ar::render::DirectionalShadowMode::Csm;
        editedShadow.resolution = 1024u;
        editedShadow.maxDistance = 120.0F;
        editedShadow.splitLambda = 0.65F;
        editedShadow.cascadeBlendFraction = 0.20F;
        editedShadow.csmNormalBiasTexels = 2.0F;
        editedShadow.depthBias = 0.001F;
        editedShadow.pcfRadiusTexels = 1.5F;
        editedShadow.visualizeCascades = true; // unmanaged debug field must not dirty INI

        const auto stagedShadow = shadowStore.stageShadowEdit(init.resolvedShadow, editedShadow);
        REQUIRE(stagedShadow.has_value());
        CHECK(stagedShadow->affectsShadow);
        CHECK_FALSE(stagedShadow->affectsPostProcess);
        CHECK(stagedShadow->anyManagedChange);
        shadowStore.commitStagedEdit(*stagedShadow);
        REQUIRE(shadowStore.saveUserIni().has_value());
        const std::string savedShadowText = readText(userIni);
        CHECK(savedShadowText.find("[Shadow]") != std::string::npos);
        CHECK(savedShadowText.find("r.shadow.mode=2") != std::string::npos);
        CHECK(savedShadowText.find("r.shadow.resolution=1024") != std::string::npos);

        // Reload roundtrip.
        ar::app::RenderConfigStore reloadShadow;
        const auto reloaded = reloadShadow.load(
            ar::app::RenderConfigBaseline::Standard, projectIni, userIni, defaultIni);
        REQUIRE(reloaded.errors.empty());
        CHECK(reloaded.resolvedShadow.mode == ar::render::DirectionalShadowMode::Csm);
        CHECK(reloaded.resolvedShadow.resolution == 1024u);
        CHECK(reloaded.resolvedShadow.maxDistance == Catch::Approx(120.0F));
        CHECK(reloaded.resolvedShadow.splitLambda == Catch::Approx(0.65F));
        CHECK(reloaded.resolvedShadow.cascadeBlendFraction == Catch::Approx(0.20F));
        CHECK(reloaded.resolvedShadow.csmNormalBiasTexels == Catch::Approx(2.0F));
        CHECK(reloaded.resolvedShadow.depthBias == Catch::Approx(0.001F));
        CHECK(reloaded.resolvedShadow.pcfRadiusTexels == Catch::Approx(1.5F));

        // Reset r.shadow.mode to factory default (Single).
        const auto reset = reloadShadow.stageResetToFactory(
            "r.shadow.mode", reloaded.resolved, reloaded.resolvedShadow);
        REQUIRE(reset.has_value());
        CHECK(reset->affectsShadow);
        CHECK(reset->candidateShadow.mode == ar::render::DirectionalShadowMode::Single);

        // Friendly string aliases (off / single / csm) parse cleanly.
        writeBinary(userIni, "[Shadow]\nr.shadow.mode=csm\nr.shadow.splitLambda=0.8\n");
        ar::app::RenderConfigStore aliasStore;
        const auto aliasLoaded = aliasStore.load(
            ar::app::RenderConfigBaseline::Standard, projectIni, userIni, defaultIni);
        REQUIRE(aliasLoaded.errors.empty());
        CHECK(aliasLoaded.resolvedShadow.mode == ar::render::DirectionalShadowMode::Csm);
        CHECK(aliasLoaded.resolvedShadow.splitLambda == Catch::Approx(0.8F));

        // Out-of-range r.shadow.splitLambda=1.5 rejects user.ini atomically.
        writeBinary(userIni, "[Shadow]\nr.shadow.mode=2\nr.shadow.splitLambda=1.5\n");
        ar::app::RenderConfigStore badShadowStore;
        const auto badShadow = badShadowStore.load(
            ar::app::RenderConfigBaseline::Standard, projectIni, userIni, defaultIni);
        REQUIRE(badShadow.errors.size() == 1u);
        CHECK(badShadow.errors[0].key == "r.shadow.splitLambda");
        CHECK(badShadow.userIniCorrupted);
        CHECK(badShadow.resolvedShadow.mode == ar::render::DirectionalShadowMode::Single);
    }

    // T143: [Occlusion] r.occlusion.mode persistence, clear/reset, and atomic rejection.
    {
        fs::remove(userIni);
        fs::remove(projectIni);

        ar::app::RenderConfigStore occStore;
        const auto init =
            occStore.load(ar::app::RenderConfigBaseline::Standard, projectIni, userIni, defaultIni);
        REQUIRE(init.errors.empty());
        CHECK(init.resolvedHzb.cullingMode == ar::render::OcclusionCullingMode::FrustumOnly);

        auto editedHzb = init.resolvedHzb;
        editedHzb.cullingMode = ar::render::OcclusionCullingMode::HzbTwoPass;
        editedHzb.debugView = ar::render::HzbDebugView::FurthestMip; // unmanaged debug field
        const auto stagedHzb = occStore.stageHzbEdit(init.resolvedHzb, editedHzb);
        REQUIRE(stagedHzb.has_value());
        CHECK(stagedHzb->affectsHzb);
        CHECK(stagedHzb->anyManagedChange);
        occStore.commitStagedEdit(*stagedHzb);
        REQUIRE(occStore.saveUserIni().has_value());
        const std::string savedOccText = readText(userIni);
        CHECK(savedOccText.find("[Occlusion]") != std::string::npos);
        CHECK(savedOccText.find("r.occlusion.mode=3") != std::string::npos);

        ar::app::RenderConfigStore reloadOcc;
        const auto reloaded = reloadOcc.load(
            ar::app::RenderConfigBaseline::Standard, projectIni, userIni, defaultIni);
        REQUIRE(reloaded.errors.empty());
        CHECK(reloaded.resolvedHzb.cullingMode == ar::render::OcclusionCullingMode::HzbTwoPass);

        // Out-of-range r.occlusion.mode=4 rejects user.ini atomically.
        writeBinary(userIni, "[Occlusion]\nr.occlusion.mode=4\n");
        ar::app::RenderConfigStore badOccStore;
        const auto badOcc = badOccStore.load(
            ar::app::RenderConfigBaseline::Standard, projectIni, userIni, defaultIni);
        REQUIRE(badOcc.errors.size() == 1u);
        CHECK(badOcc.errors[0].key == "r.occlusion.mode");
        CHECK(badOcc.userIniCorrupted);
        CHECK(badOcc.resolvedHzb.cullingMode == ar::render::OcclusionCullingMode::FrustumOnly);
    }

    // T145.5: [Shadow] AdaptiveRange persistence, friendly aliases, atomic rejection, and
    // non-persistent debugView / freezeAdaptiveRange isolation.
    {
        fs::remove(userIni);
        fs::remove(projectIni);

        ar::app::RenderConfigStore sdsmStore;
        const auto init = sdsmStore.load(
            ar::app::RenderConfigBaseline::Standard, projectIni, userIni, defaultIni);
        REQUIRE(init.errors.empty());
        CHECK(init.resolvedShadow.splitMode == ar::render::ShadowSplitMode::Fixed);

        // Changing only temporary debug fields must NOT dirty INI persistence.
        auto dbgOnly = init.resolvedShadow;
        dbgOnly.freezeAdaptiveRange = true;
        dbgOnly.debugView = ar::render::ShadowDebugView::TexelDensity;
        const auto stagedDbg = sdsmStore.stageShadowEdit(init.resolvedShadow, dbgOnly);
        REQUIRE(stagedDbg.has_value());
        CHECK_FALSE(stagedDbg->anyManagedChange);
        sdsmStore.commitStagedEdit(*stagedDbg);
        CHECK_FALSE(sdsmStore.hasUnsavedChanges());

        // Persisting formal AdaptiveRange keys roundtrips cleanly.
        auto editedSdsm = init.resolvedShadow;
        editedSdsm.mode = ar::render::DirectionalShadowMode::Csm;
        editedSdsm.splitMode = ar::render::ShadowSplitMode::AdaptiveRange;
        editedSdsm.adaptiveRangePadding = 0.08F;
        editedSdsm.adaptiveShrinkRate = 0.12F;
        editedSdsm.adaptiveHysteresisFrames = 10u;
        editedSdsm.freezeAdaptiveRange = true;
        editedSdsm.debugView = ar::render::ShadowDebugView::FixedVsAdaptive;
        const auto stagedSdsm = sdsmStore.stageShadowEdit(init.resolvedShadow, editedSdsm);
        REQUIRE(stagedSdsm.has_value());
        CHECK(stagedSdsm->anyManagedChange);
        sdsmStore.commitStagedEdit(*stagedSdsm);
        REQUIRE(sdsmStore.saveUserIni().has_value());

        const std::string savedSdsmText = readText(userIni);
        CHECK(savedSdsmText.find("r.shadow.splitMode=1") != std::string::npos);
        CHECK(savedSdsmText.find("r.shadow.adaptiveHysteresis=10") != std::string::npos);
        CHECK(savedSdsmText.find("freezeAdaptiveRange") == std::string::npos);
        CHECK(savedSdsmText.find("FixedVsAdaptive") == std::string::npos);

        ar::app::RenderConfigStore reloadedStore;
        const auto reloaded = reloadedStore.load(
            ar::app::RenderConfigBaseline::Standard, projectIni, userIni, defaultIni);
        REQUIRE(reloaded.errors.empty());
        CHECK(reloaded.resolvedShadow.mode == ar::render::DirectionalShadowMode::Csm);
        CHECK(reloaded.resolvedShadow.splitMode == ar::render::ShadowSplitMode::AdaptiveRange);
        CHECK(reloaded.resolvedShadow.adaptiveRangePadding == Catch::Approx(0.08F));
        CHECK(reloaded.resolvedShadow.adaptiveShrinkRate == Catch::Approx(0.12F));
        CHECK(reloaded.resolvedShadow.adaptiveHysteresisFrames == 10u);
        CHECK_FALSE(reloaded.resolvedShadow.freezeAdaptiveRange);
        CHECK(reloaded.resolvedShadow.debugView == ar::render::ShadowDebugView::None);

        // Friendly string alias "adaptive" & out-of-range rejection.
        writeBinary(userIni, "[Shadow]\nr.shadow.mode=csm\nr.shadow.splitMode=adaptive\n");
        ar::app::RenderConfigStore aliasStore;
        const auto aliasRes = aliasStore.load(
            ar::app::RenderConfigBaseline::Standard, projectIni, userIni, defaultIni);
        REQUIRE(aliasRes.errors.empty());
        CHECK(aliasRes.resolvedShadow.splitMode == ar::render::ShadowSplitMode::AdaptiveRange);

        writeBinary(userIni, "[Shadow]\nr.shadow.splitMode=2\n");
        ar::app::RenderConfigStore badStore;
        const auto badRes =
            badStore.load(ar::app::RenderConfigBaseline::Standard, projectIni, userIni, defaultIni);
        REQUIRE(badRes.errors.size() == 1u);
        CHECK(badRes.errors[0].key == "r.shadow.splitMode");
        CHECK(badRes.userIniCorrupted);
        CHECK(badRes.resolvedShadow.splitMode == ar::render::ShadowSplitMode::Fixed);
    }
}
