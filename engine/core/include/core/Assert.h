#pragma once

#include <cstdlib>
#include <utility>

namespace ar::core::detail {

[[noreturn]] void reportAssertionFailure(
    const char* expression, const char* message, const char* file, int line) noexcept;

} // namespace ar::core::detail

#if !defined(NDEBUG)
#define AR_ASSERT(expr, msg)                                                                       \
    do {                                                                                           \
        if (!(expr)) {                                                                             \
            ::ar::core::detail::reportAssertionFailure(#expr, (msg), __FILE__, __LINE__);          \
        }                                                                                          \
    } while (false)

#define AR_VERIFY(expr, msg) AR_ASSERT(expr, msg)

#define AR_UNREACHABLE()                                                                           \
    ::ar::core::detail::reportAssertionFailure(                                                    \
        "unreachable", "reached unreachable code", __FILE__, __LINE__)
#else
#define AR_ASSERT(expr, msg) ((void)0)

#define AR_VERIFY(expr, msg)                                                                       \
    do {                                                                                           \
        (void)(expr);                                                                              \
    } while (false)

#define AR_UNREACHABLE() ::std::unreachable()
#endif
