#pragma once

#if defined(AR_ENABLE_TEST_HOOKS)

namespace ar::runtime::detail {

// Forces the next StaticSceneSession::applyDirectionalLight() call (after input validation) to
// fail with the given message (one-shot), verifying atomic rollback without mutating scene source,
// published lighting, content revision, debug view, or emitting success logs.
void failNextDirectionalLightWriteForTesting(const char* message) noexcept;

} // namespace ar::runtime::detail

#endif
