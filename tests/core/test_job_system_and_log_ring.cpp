#include "core/Diagnostics.h"
#include "core/JobSystem.h"
#include "core/Profile.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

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

    explicit TempDir(const fs::path& root, const char* tag)
        : path(
              root /
              (std::string("core-f0-") + tag + "-" +
               std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))) {
        fs::create_directories(path);
    }

    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

ar::core::RunSummaryIdentity testIdentity() {
    ar::core::RunSummaryIdentity id;
    id.buildId = "f0-test-build";
    id.inputHash = "f0-test-input";
    id.configuration = "Debug";
    id.source.revision = "test-rev";
    id.source.dirty = true;
    return id;
}

struct DecodedAssetResult {
    std::uint64_t sceneGeneration = 0;
    std::string assetName;
    std::size_t byteCount = 0;
};

// Runs the same background asset-decode + scene-switch cancel + shutdown + finish protocol on both
// a multi-worker pool and workerCount == 0 synchronous fallback.
void verifyAssetDecodeShutdownProtocol(std::size_t workerCount, const fs::path& root) {
    AR_PROFILE_SCOPE_N("verifyAssetDecodeShutdownProtocol");

    const TempDir temp(root, workerCount == 0 ? "sync" : "mt");
    const fs::path assetFile = temp.path / "dummy_mesh.bin";
    {
        std::ofstream out(assetFile, std::ios::binary);
        const std::string payload(4096u, 'A');
        out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
        REQUIRE(out.good());
    }

    ar::core::DiagnosticConfig diagCfg;
    diagCfg.outputRoot = temp.path / "diag";
    diagCfg.runId = workerCount == 0 ? "job_sync" : "job_mt";
    diagCfg.minLevel = ar::core::LogLevel::Info;
    diagCfg.quota.memoryRingCapacity = 32u;

    const auto identity = testIdentity();
    auto diagRes = ar::core::DiagnosticSession::create(diagCfg, identity);
    REQUIRE(diagRes.has_value());
    auto& diag = *diagRes.value();

    ar::core::JobSystemConfig jobCfg;
    jobCfg.workerCount = workerCount;
    jobCfg.maxQueuedJobs = 64u;
    jobCfg.threadNamePrefix = "ar-f0-test";
    auto poolRes = ar::core::JobSystem::create(jobCfg);
    REQUIRE(poolRes.has_value());
    auto& pool = *poolRes.value();
    CHECK(pool.workerCount() == workerCount);
    CHECK(pool.accepting());

    // 1. Valid active-generation background decode publishes its result.
    std::atomic<std::uint64_t> activeSceneGeneration{1u};
    std::mutex completedMutex;
    std::vector<DecodedAssetResult> completed;

    ar::core::CancelSource gen1Cancel;
    auto h1 = pool.submit(
        [assetFile, gen = std::uint64_t{1u}, &completedMutex, &completed](
            const ar::core::CancelToken& token) {
            AR_PROFILE_SCOPE_N("decode-gen1");
            if (token.cancelled()) {
                return;
            }
            std::ifstream in(assetFile, std::ios::binary | std::ios::ate);
            const auto sz = in.good() ? static_cast<std::size_t>(in.tellg()) : 0u;
            if (token.cancelled()) {
                return;
            }
            std::scoped_lock lock(completedMutex);
            completed.push_back(DecodedAssetResult{gen, "dummy_mesh.bin", sz});
        },
        gen1Cancel.token());
    REQUIRE(h1.has_value());
    h1->wait();
    CHECK(h1->done());
    CHECK_FALSE(h1->cancelled());

    std::size_t acceptedCount = 0;
    {
        std::scoped_lock lock(completedMutex);
        for (const auto& item : completed) {
            if (item.sceneGeneration == activeSceneGeneration.load()) {
                ++acceptedCount;
                CHECK(item.byteCount == 4096u);
            }
        }
        completed.clear();
    }
    REQUIRE(acceptedCount == 1u);

    // 2. Scene switch / shutdown mid-flight: cancel old generation, bump generation, join all
    //    workers before discarding stale results and finishing diagnostics.
    ar::core::CancelSource gen2Cancel;
    std::atomic<bool> inFlightEntered{false};
    std::atomic<bool> allowInFlightRelease{false};
    std::atomic<std::size_t> queuedExecutedAfterCancel{0u};

    auto hInFlight = pool.submit(
        [&inFlightEntered,
         &allowInFlightRelease,
         &completedMutex,
         &completed,
         workerCount,
         gen = std::uint64_t{1u}](const ar::core::CancelToken& token) {
            inFlightEntered.store(true, std::memory_order_release);
            if (workerCount > 0) {
                while (!allowInFlightRelease.load(std::memory_order_acquire) &&
                       !token.cancelled()) {
                    std::this_thread::yield();
                }
            }
            // Even if this worker produces a late result before observing cancellation, the owner
            // filters it out by generation after workers join.
            std::scoped_lock lock(completedMutex);
            completed.push_back(DecodedAssetResult{gen, "stale_mesh.bin", 128u});
        },
        gen2Cancel.token());
    REQUIRE(hInFlight.has_value());

    if (workerCount > 0) {
        while (!inFlightEntered.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
    }

    // Cancel before submitting a late job to verify pre-cancelled jobs do not execute.
    gen2Cancel.cancel();
    activeSceneGeneration.store(2u, std::memory_order_release);

    auto hCancelled = pool.submit(
        [&queuedExecutedAfterCancel](const ar::core::CancelToken& token) {
            if (!token.cancelled()) {
                queuedExecutedAfterCancel.fetch_add(1u, std::memory_order_relaxed);
            }
        },
        gen2Cancel.token());
    REQUIRE(hCancelled.has_value());

    // Strict shutdown sequence: stop accepting -> release/join all workers -> discard stale ->
    // finish diagnostics.
    pool.stopAccepting();
    CHECK_FALSE(pool.accepting());
    auto rejectedAfterStop = pool.submit([](const ar::core::CancelToken&) {});
    REQUIRE_FALSE(rejectedAfterStop.has_value());
    CHECK(rejectedAfterStop.error().category == ar::core::ErrorCategory::InvalidState);

    allowInFlightRelease.store(true, std::memory_order_release);
    pool.shutdown();
    CHECK(hInFlight->done());
    CHECK(hCancelled->done());
    CHECK(queuedExecutedAfterCancel.load() == 0u);

    // Owner discards any stale generation-1 decode results after workers have exited.
    std::size_t publishedAfterSwitch = 0;
    {
        std::scoped_lock lock(completedMutex);
        for (const auto& item : completed) {
            if (item.sceneGeneration == activeSceneGeneration.load()) {
                ++publishedAfterSwitch;
            }
        }
    }
    CHECK(publishedAfterSwitch == 0u);

    // Log final event after all workers joined, then finish diagnostics cleanly.
    ar::core::Event finalEvt;
    finalEvt.level = ar::core::LogLevel::Info;
    finalEvt.module = "runtime";
    finalEvt.eventId = "f0.shutdown.clean";
    finalEvt.message = "workers joined before diagnostic finish";
    REQUIRE(diag.emit(finalEvt).has_value());

    ar::core::RunSummaryInput summary;
    summary.runId = diagCfg.runId;
    summary.identity = identity;
    summary.primaryResult = ar::core::ResultKind::Success;
    const auto end = diag.finish(summary);
    CHECK(end.result == ar::core::ResultKind::Success);
    CHECK(end.diagnosticsComplete);
    AR_PROFILE_FRAME();
}

} // namespace

TEST_CASE(
    "JobSystem cancellation, sync fallback, parallelFor, and concurrent ring log buffer",
    "[core-job-system-and-log-ring]") {
    const fs::path root = testOutputRoot();

    SECTION("background asset decode shutdown protocol matches in multi-worker and sync modes") {
        verifyAssetDecodeShutdownProtocol(4u, root);
        verifyAssetDecodeShutdownProtocol(0u, root);
    }

    SECTION("JobSystem parallelFor covers every index once and rejects invalid arguments") {
        ar::core::JobSystemConfig invalidCfg;
        invalidCfg.maxQueuedJobs = 0u;
        CHECK_FALSE(ar::core::JobSystem::create(invalidCfg).has_value());

        for (std::size_t workers : {std::size_t{0u}, std::size_t{4u}}) {
            ar::core::JobSystemConfig cfg;
            cfg.workerCount = workers;
            cfg.maxQueuedJobs = 128u;
            auto pool = ar::core::JobSystem::create(cfg);
            REQUIRE(pool.has_value());

            constexpr std::size_t kCount = 513u;
            std::vector<std::uint32_t> hits(kCount, 0u);
            auto pf = (*pool)->parallelFor(
                kCount,
                17u,
                [&hits](std::size_t begin, std::size_t end, const ar::core::CancelToken&) {
                    for (std::size_t i = begin; i < end; ++i) {
                        hits[i] += 1u;
                    }
                });
            REQUIRE(pf.has_value());
            for (std::size_t i = 0; i < kCount; ++i) {
                REQUIRE(hits[i] == 1u);
            }

            // Null task and zero grainSize are rejected explicitly.
            CHECK_FALSE((*pool)->submit({}).has_value());
            CHECK_FALSE(
                (*pool)
                    ->parallelFor(
                        10u, 0u, [](std::size_t, std::size_t, const ar::core::CancelToken&) {})
                    .has_value());
        }
    }

    SECTION("DiagnosticSession concurrent emit populates bounded memory ring buffer safely") {
        const TempDir temp(root, "ring");
        ar::core::DiagnosticConfig cfg;
        cfg.outputRoot = temp.path / "diag";
        cfg.runId = "concurrent_ring";
        cfg.minLevel = ar::core::LogLevel::Info;
        cfg.quota.memoryRingCapacity = 64u;

        const auto identity = testIdentity();
        auto diagRes = ar::core::DiagnosticSession::create(cfg, identity);
        REQUIRE(diagRes.has_value());
        auto& diag = *diagRes.value();

        ar::core::JobSystemConfig jobCfg;
        jobCfg.workerCount = 4u;
        jobCfg.maxQueuedJobs = 512u;
        auto poolRes = ar::core::JobSystem::create(jobCfg);
        REQUIRE(poolRes.has_value());
        auto& pool = *poolRes.value();

        constexpr std::size_t kThreads = 4u;
        constexpr std::size_t kPerThread = 50u;
        constexpr std::size_t kTotal = kThreads * kPerThread;
        std::vector<ar::core::JobHandle> handles;
        handles.reserve(kThreads);
        for (std::size_t t = 0; t < kThreads; ++t) {
            auto h = pool.submit([&diag, t](const ar::core::CancelToken&) {
                for (std::size_t i = 0; i < kPerThread; ++i) {
                    ar::core::Event evt;
                    evt.level =
                        (i % 10u == 0u) ? ar::core::LogLevel::Warning : ar::core::LogLevel::Info;
                    evt.module = "worker";
                    evt.eventId = "f0.ring.event";
                    evt.message = "worker=" + std::to_string(t) + " idx=" + std::to_string(i);
                    REQUIRE(diag.emit(evt).has_value());
                }
            });
            REQUIRE(h.has_value());
            handles.push_back(std::move(*h));
        }
        for (const auto& h : handles) {
            h.wait();
        }
        pool.shutdown();

        const auto snap = diag.recentEntries();
        CHECK(snap.totalRecorded == kTotal);
        CHECK(snap.droppedCount == kTotal - 64u);
        REQUIRE(snap.entries.size() == 64u);
        for (std::size_t i = 1; i < snap.entries.size(); ++i) {
            CHECK(snap.entries[i].sequence == snap.entries[i - 1].sequence + 1u);
        }
        CHECK(snap.entries.back().sequence == kTotal);

        // Filtered snapshot returns only Warning or higher entries inside the ring window.
        const auto warnSnap = diag.recentEntries(ar::core::LogLevel::Warning);
        CHECK_FALSE(warnSnap.entries.empty());
        for (const auto& entry : warnSnap.entries) {
            CHECK(static_cast<int>(entry.level) >= static_cast<int>(ar::core::LogLevel::Warning));
        }

        // maxEntries limits returned tail to the newest N entries.
        const auto tailSnap = diag.recentEntries(std::nullopt, 5u);
        REQUIRE(tailSnap.entries.size() == 5u);
        CHECK(tailSnap.entries.back().sequence == kTotal);

        // Clearing the in-memory console view preserves disk diagnostics and totalRecorded.
        diag.clearRecentEntries();
        const auto afterClear = diag.recentEntries();
        CHECK(afterClear.entries.empty());
        CHECK(afterClear.totalRecorded == kTotal);

        ar::core::RunSummaryInput summary;
        summary.runId = cfg.runId;
        summary.identity = identity;
        summary.primaryResult = ar::core::ResultKind::Success;
        const auto end = diag.finish(summary);
        CHECK(end.result == ar::core::ResultKind::Success);
        CHECK(end.diagnosticsComplete);
    }
}
