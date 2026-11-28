#include "core/Assert.h"

#include <cstdio>
#include <cstdlib>

namespace ar::core::detail {

[[noreturn]] void reportAssertionFailure(
    const char* expression, const char* message, const char* file, int line) noexcept {
    std::fprintf(
        stderr,
        "[AR_ASSERT] %s:%d: assertion '%s' failed: %s\n",
        file != nullptr ? file : "<unknown>",
        line,
        expression != nullptr ? expression : "<expr>",
        message != nullptr ? message : "");
    std::fflush(stderr);
    std::abort();
}

} // namespace ar::core::detail
