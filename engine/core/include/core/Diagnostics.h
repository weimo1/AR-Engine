#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "core/BuildInfo.h"
#include "core/Error.h"

namespace ar::core {

enum class LogLevel {
    Trace,
    Debug,
    Info,
    Warning,
    Error,
    Critical,
};

const char* toString(LogLevel level);

// Every bound is a finite positive byte budget. Zero or negative values are rejected.
struct DiagnosticQuota {
    std::uint64_t textBytes = 8ull * 1024ull * 1024ull;
    std::uint64_t jsonlBytes = 8ull * 1024ull * 1024ull;
    std::uint64_t singleEventBytes = 16ull * 1024ull;
    std::uint64_t summaryBytes = 64ull * 1024ull;
    // Bounded in-memory ring buffer entry count for live console views (0 disables memory buffer).
    std::size_t memoryRingCapacity = 2048u;
};

struct DiagnosticConfig {
    std::filesystem::path outputRoot;
    std::string runId;
    LogLevel minLevel = LogLevel::Info;
    DiagnosticQuota quota;
};

// Borrowed for the duration of emit; the session copies nothing and keeps no reference.
struct Event {
    LogLevel level = LogLevel::Info;
    std::string module;
    std::string eventId;
    std::string message;
    std::optional<ErrorStage> stage;
    std::optional<ErrorOrigin> origin;
};

struct LogEntry {
    std::uint64_t sequence = 0;
    LogLevel level = LogLevel::Info;
    std::string timestamp;
    std::string threadId;
    std::string module;
    std::string eventId;
    std::string message;
    std::optional<ErrorStage> stage;
    std::optional<ErrorOrigin> origin;
};

struct LogRingSnapshot {
    std::vector<LogEntry> entries;
    std::uint64_t droppedCount = 0;
    std::uint64_t totalRecorded = 0;
};

enum class ResourceKind {
    Instance,
    DispatchState,
    OsModule,
    Presentation,
    DeviceResources,
};

enum class ResourceState {
    Retained,
    Unknown,
};

struct ResidualResource {
    ResourceKind kind = ResourceKind::Instance;
    ResourceState state = ResourceState::Retained;

    bool operator==(const ResidualResource& other) const;
};

// Identity fixed at create time. finish compares the echoed values against it.
struct RunSummaryIdentity {
    std::string buildId;
    std::string inputHash;
    std::string configuration;
    SourceStamp source;

    bool operator==(const RunSummaryIdentity& other) const;
};

struct RunSummaryInput {
    int schemaVersion = 1;
    std::string runId;
    RunSummaryIdentity identity;
    ResultKind primaryResult = ResultKind::Success;
    std::optional<Error> primaryError;
    std::vector<Error> cleanupErrors;
    bool resourcesReleased = true;
    std::vector<ResidualResource> residualResources;
    // Already encoded UTF-8 JSON object text produced by the caller; nullopt when the run has
    // no capability product. core validates syntax and the top-level type only.
    std::optional<std::string> capabilityJson;
    std::optional<Error> capabilityEncodingError;
};

struct EndResult {
    ResultKind result = ResultKind::Success;
    ResultKind primaryResult = ResultKind::Success;
    std::optional<Error> primaryError;
    std::vector<Error> diagnosticErrors;
    std::vector<Error> cleanupErrors;
    bool diagnosticsComplete = true;
    bool resourcesReleased = true;
    std::vector<ResidualResource> residualResources;

    bool operator==(const EndResult& other) const;
};

// Single-owner diagnostic session for one run; emit() and recentEntries() are mutex-protected so
// background workers can emit safely before the owner joins workers and calls finish().
class DiagnosticSession {
public:
    static std::expected<std::unique_ptr<DiagnosticSession>, Error>
    create(DiagnosticConfig config, RunSummaryIdentity identity);

    ~DiagnosticSession();

    DiagnosticSession(const DiagnosticSession&) = delete;
    DiagnosticSession& operator=(const DiagnosticSession&) = delete;
    DiagnosticSession(DiagnosticSession&&) = delete;
    DiagnosticSession& operator=(DiagnosticSession&&) = delete;

    // Read-only level filter: callers check before building an expensive message.
    [[nodiscard]] bool enabled(LogLevel level) const noexcept;

    // Thread-safe: encodes and writes both sinks and appends to the bounded in-memory ring buffer
    // before returning. After finish it returns invalid_state with message "invalid state: ...".
    std::expected<void, Error> emit(const Event& event);

    // Thread-safe snapshot of buffered in-memory entries in chronological sequence order.
    // maxEntries == 0 returns all buffered entries matching minLevel.
    [[nodiscard]] LogRingSnapshot recentEntries(
        std::optional<LogLevel> minLevel = std::nullopt, std::size_t maxEntries = 0u) const;

    // Clears only the in-memory ring view without affecting disk logs or sequence counters.
    void clearRecentEntries() noexcept;

    // Flushes the streams, writes summary.json once, and returns the owned end result.
    // Callers must join background workers before calling finish(). Repeated calls return cached.
    EndResult finish(const RunSummaryInput& input);

private:
    struct Impl;

    explicit DiagnosticSession(std::unique_ptr<Impl> impl) noexcept;

    std::unique_ptr<Impl> m_impl;
};

} // namespace ar::core
