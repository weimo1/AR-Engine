#pragma once

#include <cstdint>
#include <expected>
#include <memory>
#include <string>
#include <vector>

#include "core/Diagnostics.h"
#include "core/Error.h"
#include "rhi/Capabilities.h"
#include "rhi/LoaderSource.h"

namespace ar::rhi {

// Narrow device-less Vulkan capability query request (zero rendering or presentation switches).
struct CapabilityQuery {
    LoaderSource loader = SystemLoader{};
    std::uint32_t requestedApi = kApiVersion1_4;
    DeviceSelection device = FirstEnumerated{};
    // Optional device extensions the caller requires. A missing entry only clears the
    // required_capabilities_supported judgment; product eligibility is runtime's decision.
    std::vector<std::string> requiredDeviceExtensions;
};

// Returned when a query or session open fails. The report holds whatever was already established
// and is owned by the caller. A rollback that could not release everything lists the leftovers in
// residualResources, so the caller's summary can state them instead of implying a clean release.
struct QueryFailure {
    core::Error error;
    std::vector<core::Error> cleanupErrors;
    std::vector<core::ResidualResource> residualResources;
    CapabilityReport report;
};

// Device-less Vulkan capability query session owning only the loaded Vulkan loader and temporary
// VkInstance until close(). Never creates a logical VkDevice, swapchain, or presentation pipeline.
// Threading: owner thread only; keep diagnostics alive through close().
class CapabilityQuerySession {
public:
    [[nodiscard]] static std::expected<std::unique_ptr<CapabilityQuerySession>, QueryFailure>
    open(const CapabilityQuery& query, core::DiagnosticSession& diagnostics);

    ~CapabilityQuerySession();

    CapabilityQuerySession(const CapabilityQuerySession&) = delete;
    CapabilityQuerySession& operator=(const CapabilityQuerySession&) = delete;
    CapabilityQuerySession(CapabilityQuerySession&&) = delete;
    CapabilityQuerySession& operator=(CapabilityQuerySession&&) = delete;

    // Valid until close(); copy first if the report must outlive the session.
    [[nodiscard]] const CapabilityReport& report() const noexcept;

    // First call destroys the temporary instance, finalizes volk and unloads the loader.
    // Repeated calls return the cached result without touching the OS again.
    CloseResult close();

private:
    struct Impl;
    explicit CapabilityQuerySession(std::unique_ptr<Impl> impl) noexcept;

    std::unique_ptr<Impl> m_impl;
};

} // namespace ar::rhi
