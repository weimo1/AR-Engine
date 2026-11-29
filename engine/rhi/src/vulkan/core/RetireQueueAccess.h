#pragma once

#include <cstddef>

#include "rhi/Queue.h"

namespace ar::rhi::detail {

// Internal/test-only bridge for deterministic shutdown-path unit testing of RetireQueue.
// Production shutdown must go through Device::close().
struct RetireQueueShutdownAccess {
    static std::size_t reclaimAllForShutdown(RetireQueue& queue) {
        return queue.reclaimAllForShutdown();
    }
    static void abandonAll(RetireQueue& queue) noexcept {
        queue.abandonAll();
    }
};

} // namespace ar::rhi::detail
