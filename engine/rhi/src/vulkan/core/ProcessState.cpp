#include "vulkan/core/ProcessState.h"

#include "TestingHooks.h"

namespace ar::rhi::detail {

ProcessState& processState() noexcept {
    static ProcessState state;
    return state;
}

#ifdef AR_ENABLE_TEST_HOOKS

bool isProcessQuarantined() noexcept {
    return processState().quarantined;
}

void clearProcessQuarantine() noexcept {
    processState().quarantined = false;
}

ProcessCounters processCounters() noexcept {
    const ProcessState& s = processState();
    return ProcessCounters{
        s.loadCalls,
        s.volkInitializeCalls,
        s.instanceCreateCalls,
        s.destroyInstanceCalls,
        s.volkFinalizeCalls,
        s.unloadCalls,
        s.reportCallsAfterClose,
        s.quarantineChecks};
}

void resetProcessCounters() noexcept {
    ProcessState& s = processState();
    s.loadCalls = 0;
    s.volkInitializeCalls = 0;
    s.instanceCreateCalls = 0;
    s.destroyInstanceCalls = 0;
    s.volkFinalizeCalls = 0;
    s.unloadCalls = 0;
    s.reportCallsAfterClose = 0;
    s.quarantineChecks = 0;
    s.shutdownOrder.clear();
}

std::vector<int> processShutdownOrder() {
    return processState().shutdownOrder;
}

void failNextUnloadForTesting() noexcept {
    processState().failUnloadOnce = true;
}

#endif // AR_ENABLE_TEST_HOOKS

} // namespace ar::rhi::detail
