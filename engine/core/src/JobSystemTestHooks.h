#pragma once
#if defined(AR_ENABLE_TEST_HOOKS)
namespace ar::core::detail {
// Runs outside the dependency mutex after claiming completion, before terminal publication.
using CompletionProbe = void (*)(const char* debugName);
void setCompletionProbeForTesting(CompletionProbe probe) noexcept;
} // namespace ar::core::detail
#endif
