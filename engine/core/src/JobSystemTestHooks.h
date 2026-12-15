#pragma once
#if defined(AR_ENABLE_TEST_HOOKS)
namespace ar::core::detail {
// Runs outside the dependency mutex after claiming completion, before terminal publication.
using CompletionProbe = void (*)(const char* debugName);
void setCompletionProbeForTesting(CompletionProbe probe) noexcept;
// Injects one std::bad_alloc on the next prerequisite dependent attachment or lane queue push.
void failNextDependentAttachForTesting() noexcept;
void failNextLaneEnqueueForTesting() noexcept;
} // namespace ar::core::detail
#endif
