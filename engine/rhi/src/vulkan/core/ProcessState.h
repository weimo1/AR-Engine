#pragma once

#include <cstddef>
#include <vector>

namespace ar::rhi::detail {

// Process-wide facts shared by CapabilityQuerySession and legacy RhiSession:
// a cleanup that retained resources leaves the loaded library and possibly the volk entry table
// behind, so reusing them from a new session would silently work on a polluted process.
struct ProcessState {
    bool active = false;
    bool quarantined = false;
#ifdef AR_ENABLE_TEST_HOOKS
    std::size_t loadCalls = 0;
    std::size_t volkInitializeCalls = 0;
    std::size_t instanceCreateCalls = 0;
    std::size_t destroyInstanceCalls = 0;
    std::size_t volkFinalizeCalls = 0;
    std::size_t unloadCalls = 0;
    std::size_t reportCallsAfterClose = 0;
    std::size_t quarantineChecks = 0;
    std::vector<int> shutdownOrder;
    bool failUnloadOnce = false;
#endif
};

[[nodiscard]] ProcessState& processState() noexcept;

} // namespace ar::rhi::detail
