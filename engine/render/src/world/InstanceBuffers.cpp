#include "render/InstanceBuffers.h"
#include <atomic>
#include "world/GpuRecordSlots.h"
#include "RenderTestHooks.h"
namespace ar::render {
namespace {
#ifdef AR_ENABLE_TEST_HOOKS
std::atomic<bool> gFailInstanceSubmit{false};
#endif
InstanceBufferView convert(detail::RecordBufferView v) {
    return {v.buffer, v.capacity, v.count, v.revision};
}
} // namespace
#ifdef AR_ENABLE_TEST_HOOKS
namespace detail {
void failNextInstanceSubmitForTesting() noexcept {
    gFailInstanceSubmit.store(true);
}
} // namespace detail
#endif
struct InstanceBuffers::Impl {
    InstanceTable& table;
    std::unique_ptr<detail::GpuRecordSlots> slots;
    std::vector<bool> forceFull;
    Impl(InstanceTable& t) : table(t), forceFull(t.frameSlots(), false) {}
};
InstanceBuffers::InstanceBuffers(std::unique_ptr<Impl> p) noexcept : m_impl(std::move(p)) {}
InstanceBuffers::~InstanceBuffers() = default;
std::expected<std::unique_ptr<InstanceBuffers>, core::Error>
InstanceBuffers::create(rhi::Device& device, InstanceTable& table) {
    auto p = std::make_unique<Impl>(table);
    auto slots =
        detail::GpuRecordSlots::create(device, table.frameSlots(), sizeof(gpu::InstanceGpu));
    if (!slots) {
        return std::unexpected(slots.error());
    }
    p->slots = std::move(*slots);
    return std::unique_ptr<InstanceBuffers>(new InstanceBuffers(std::move(p)));
}
std::expected<InstanceBufferView, core::Error> InstanceBuffers::view(std::uint32_t slot) const {
    auto v = m_impl->slots->view(slot);
    if (!v) {
        return std::unexpected(v.error());
    }
    return convert(*v);
}
std::expected<void, core::Error> InstanceBuffers::recordUse(std::uint32_t slot, rhi::SyncPoint p) {
    return m_impl->slots->recordUse(slot, p);
}
std::expected<InstanceBufferUpdate, core::Error> InstanceBuffers::update(
    std::uint32_t slot, std::span<const std::uint64_t, rhi::kMaxPhysicalQueues> completed) {
    auto& impl = *m_impl;
    if (auto w = impl.slots->writable(slot, completed); !w) {
        return std::unexpected(w.error());
    }
    const bool full = impl.slots->needsFull(slot, impl.table.size()) || impl.forceFull[slot];
    auto plan = impl.table.prepare(slot, full);
    if (!plan) {
        return std::unexpected(plan.error());
    }
    if (auto valid = impl.table.validate(*plan); !valid) {
        return std::unexpected(valid.error());
    }
    if (!plan->changed()) {
        return InstanceBufferUpdate{*view(slot), {}, 0, false};
    }
    std::vector<rhi::BufferCopyRegion> copies;
    copies.reserve(plan->ranges().size());
    for (const auto& range : plan->ranges()) {
        copies.push_back(
            {std::uint64_t(range.packedOffset) * sizeof(gpu::InstanceGpu),
             std::uint64_t(range.firstInstance) * sizeof(gpu::InstanceGpu),
             std::uint64_t(range.count) * sizeof(gpu::InstanceGpu)});
    }
    bool reject = false;
#ifdef AR_ENABLE_TEST_HOOKS
    reject = gFailInstanceSubmit.exchange(false);
#endif
    auto result = impl.slots->upload(
        slot,
        plan->instanceCount(),
        plan->revision(),
        std::as_bytes(plan->records()),
        copies,
        full,
        completed,
        reject);
    if (!result) {
        return std::unexpected(result.error());
    }
    if (auto committed = impl.table.commit(*plan); !committed) {
        impl.forceFull[slot] = true;
        return std::unexpected(committed.error());
    }
    impl.forceFull[slot] = false;
    return InstanceBufferUpdate{convert(result->view), result->ready, result->bytes, result->full};
}
} // namespace ar::render
