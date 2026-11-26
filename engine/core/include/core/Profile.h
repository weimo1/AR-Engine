#pragma once

// Optional Tracy CPU profiling macros controlled by the CMake option AR_ENABLE_TRACY (default OFF).
// When disabled, all macros expand to zero-overhead no-ops and no Tracy headers are included.

#if defined(AR_ENABLE_TRACY) && AR_ENABLE_TRACY
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4100 4127 4244 4324 4458)
#endif
#include <tracy/Tracy.hpp>
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

namespace ar::core {
inline constexpr bool kProfilingEnabled = true;
} // namespace ar::core

#define AR_PROFILE_FRAME() FrameMark
#define AR_PROFILE_SCOPE() ZoneScoped
#define AR_PROFILE_SCOPE_N(name) ZoneScopedN(name)
#define AR_PROFILE_THREAD(name) ::tracy::SetThreadName(name)
#else
namespace ar::core {
inline constexpr bool kProfilingEnabled = false;
} // namespace ar::core

#define AR_PROFILE_FRAME() ((void)0)
#define AR_PROFILE_SCOPE() ((void)0)
#define AR_PROFILE_SCOPE_N(name) ((void)(name))
#define AR_PROFILE_THREAD(name) ((void)(name))
#endif
