#pragma once

#include <thread>

#include "core/Assert.h"

namespace ar::core {

// Records the calling thread as the process's logical main thread (called at session/test setup).
void setMainThread() noexcept;

// Returns true if setMainThread() was called on this thread (or never set yet in unit tests).
[[nodiscard]] bool isMainThread() noexcept;

// Lightweight debug thread-ownership guard for single-threaded core/scene/render containers.
class ThreadOwnerGuard {
public:
    ThreadOwnerGuard() noexcept;

    void bindToCurrentThread() noexcept;
    [[nodiscard]] bool isOwnerThread() const noexcept;
    void assertOwnerThread() const noexcept {
        AR_ASSERT(isOwnerThread(), "object accessed from non-owner thread");
    }

private:
    std::thread::id m_ownerThread;
};

} // namespace ar::core

#define AR_ASSERT_MAIN_THREAD()                                                                    \
    AR_ASSERT(::ar::core::isMainThread(), "operation must run on the main thread")
