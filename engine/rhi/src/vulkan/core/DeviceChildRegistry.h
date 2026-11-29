#pragma once

#include <vector>

namespace ar::rhi::detail {

// Non-owning bidirectional tracker owned by Device::Impl so Device::close() deterministically
// closes any still-alive child CommandContext / Swapchain before tearing down VkDevice, VMA,
// RetireQueue, or resource stores. Surviving child std::unique_ptr wrappers then become inert.
struct DeviceChildRegistry {
    struct Entry {
        void* owner = nullptr;
        void (*closeFromDevice)(void* owner, bool deviceLost) noexcept = nullptr;
    };

    std::vector<Entry> children;

    void registerChild(void* owner, void (*closeFn)(void*, bool) noexcept) {
        if (owner == nullptr || closeFn == nullptr) {
            return;
        }
        children.push_back(Entry{owner, closeFn});
    }

    void unregisterChild(void* owner) noexcept {
        std::erase_if(children, [owner](const Entry& entry) { return entry.owner == owner; });
    }

    void closeAll(bool deviceLost) noexcept {
        auto snapshot = std::move(children);
        children.clear();
        for (const auto& entry : snapshot) {
            if (entry.owner != nullptr && entry.closeFromDevice != nullptr) {
                entry.closeFromDevice(entry.owner, deviceLost);
            }
        }
    }
};

} // namespace ar::rhi::detail
