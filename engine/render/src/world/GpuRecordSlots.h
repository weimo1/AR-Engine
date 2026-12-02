#pragma once
#include <algorithm>
#include <limits>
#include "rhi/Device.h"
#include "world/GpuResources.h"
#include "core/ThreadAffinity.h"
namespace ar::render::detail {
struct RecordBufferView {
    rhi::BufferHandle buffer{};
    std::uint32_t capacity = 0, count = 0;
    std::uint64_t revision = 0;
};
struct RecordBufferUpdate {
    RecordBufferView view{};
    rhi::SyncPoint ready{};
    std::uint64_t bytes = 0;
    bool full = false;
};
// Private shared mechanism for the two actual 160B instance / 128B material consumers.
// Callers own CPU versions; successful upload publishes GPU metadata only.
class GpuRecordSlots {
    struct Allocation {
        GpuBuffer storage, staging;
        std::uint32_t capacity;
        Allocation(rhi::Device& d, std::uint32_t n) : storage(d), staging(d), capacity(n) {}
    };
    struct Slot {
        std::unique_ptr<Allocation> allocation;
        rhi::SyncPointSet uses{};
        std::uint32_t count = 0;
        std::uint64_t revision = 0;
    };
    rhi::Device& device;
    std::uint32_t stride;
    std::unique_ptr<rhi::CommandContext> commands;
    std::vector<Slot> slots;
    core::ThreadOwnerGuard thread;
    GpuRecordSlots(rhi::Device& d, std::uint32_t count, std::uint32_t bytes)
        : device(d), stride(bytes), slots(count) {}

public:
    static std::unexpected<core::Error> error(const char* message) {
        return std::unexpected(
            core::Error{core::ErrorCategory::InvalidState, core::ErrorStage::Output, message});
    }
    static std::expected<std::unique_ptr<GpuRecordSlots>, core::Error>
    create(rhi::Device& d, std::uint32_t count, std::uint32_t bytes) {
        if (!count || !bytes || d.isClosed()) {
            return error("Record slots require a live Device and nonzero count/stride");
        }
        auto p = std::unique_ptr<GpuRecordSlots>(new GpuRecordSlots(d, count, bytes));
        return p;
    }
    std::expected<RecordBufferView, core::Error> view(std::uint32_t i) const {
        thread.assertOwnerThread();
        if (i >= slots.size()) {
            return error("Record slot outside configured frame window");
        }
        const auto& s = slots[i];
        return RecordBufferView{
            s.allocation ? s.allocation->storage.handle : rhi::BufferHandle{},
            s.allocation ? s.allocation->capacity : 0,
            s.count,
            s.revision};
    }
    std::expected<void, core::Error> writable(
        std::uint32_t i, std::span<const std::uint64_t, rhi::kMaxPhysicalQueues> completed) const {
        thread.assertOwnerThread();
        if (i >= slots.size()) {
            return error("Record slot outside configured frame window");
        }
        if (!slots[i].uses.isSatisfiedBy(completed)) {
            return error("Record slot still has submitted GPU consumers");
        }
        return {};
    }
    rhi::SyncPointSet lastUse(std::uint32_t i) const {
        return slots[i].uses;
    }
    bool needsFull(std::uint32_t i, std::uint32_t count) const {
        return !slots[i].allocation || count > slots[i].allocation->capacity;
    }
    std::expected<void, core::Error> recordUse(std::uint32_t i, rhi::SyncPoint point) {
        thread.assertOwnerThread();
        if (i >= slots.size() || !slots[i].allocation || !point.valid() ||
            point.queueId != device.queues().queueInfo(rhi::QueueType::Graphics).physicalId) {
            return error("Invalid record slot Graphics consumer submission");
        }
        slots[i].uses.record(point);
        return {};
    }
    struct Prepared {
        GpuRecordSlots* owner = nullptr;
        std::uint32_t index = 0, count = 0;
        std::uint64_t revision = 0, bytes = 0;
        bool full = false;
        std::unique_ptr<Allocation> candidate;
    };
    std::expected<Prepared, core::Error> stage(
        rhi::CommandContext& cmd,
        std::uint32_t i,
        std::uint32_t count,
        std::uint64_t revision,
        std::span<const std::byte> bytes,
        std::span<const rhi::BufferCopyRegion> copies,
        bool full,
        std::span<const std::uint64_t, rhi::kMaxPhysicalQueues> completed) {
        if (!cmd.isRecording() || cmd.queueType() != rhi::QueueType::Graphics) {
            return error("Record transaction requires recording Graphics context");
        }
        if (auto w = writable(i, completed); !w) {
            return std::unexpected(w.error());
        }
        auto& slot = slots[i];
        const bool grow = needsFull(i, count);
        if (grow && (!full || bytes.size() != std::uint64_t(count) * stride)) {
            return error("New record allocation requires a full snapshot");
        }
        std::unique_ptr<Allocation> candidate;
        if (grow) {
            std::uint32_t capacity = slot.allocation ? slot.allocation->capacity : 1;
            while (capacity < count) {
                if (capacity > std::numeric_limits<std::uint32_t>::max() / 2) {
                    capacity = count;
                    break;
                }
                capacity *= 2;
            }
            candidate = std::make_unique<Allocation>(device, capacity);
            auto storage = device.buffers().create(
                {std::uint64_t(capacity) * stride,
                 rhi::BufferUsage::StorageBuffer | rhi::BufferUsage::TransferSrc |
                     rhi::BufferUsage::TransferDst,
                 rhi::MemoryDomain::DeviceLocal,
                 "World records"});
            if (!storage) {
                return std::unexpected(storage.error());
            }
            candidate->storage.handle = *storage;
            auto staging = device.buffers().create(
                {std::uint64_t(capacity) * stride,
                 rhi::BufferUsage::TransferSrc,
                 rhi::MemoryDomain::CpuToGpu,
                 "World record staging"});
            if (!staging) {
                return std::unexpected(staging.error());
            }
            candidate->staging.handle = *staging;
        }
        auto& target = candidate ? *candidate : *slot.allocation;
        for (const auto& c : copies) {
            if (c.srcOffset > bytes.size() || c.size > bytes.size() - c.srcOffset ||
                c.dstOffset > std::uint64_t(count) * stride ||
                c.size > std::uint64_t(count) * stride - c.dstOffset) {
                return error("Record copy outside snapshot or valid prefix");
            }
        }
        if (!bytes.empty()) {
            auto wrote = device.buffers().write(target.staging.handle, 0, bytes);
            if (!wrote) {
                return std::unexpected(wrote.error());
            }
        }
        if (!copies.empty()) {
            rhi::BufferBarrier before{
                target.storage.handle,
                0,
                rhi::kWholeSize,
                rhi::PipelineStage::AllCommands,
                rhi::AccessFlags::MemoryRead | rhi::AccessFlags::MemoryWrite,
                rhi::PipelineStage::Copy,
                rhi::AccessFlags::TransferWrite};
            cmd.barrier({&before, 1}, {});
            cmd.copyBuffer(target.staging.handle, target.storage.handle, copies);
            rhi::BufferBarrier after{
                target.storage.handle,
                0,
                rhi::kWholeSize,
                rhi::PipelineStage::Copy,
                rhi::AccessFlags::TransferWrite,
                rhi::PipelineStage::AllCommands,
                rhi::AccessFlags::MemoryRead};
            cmd.barrier({&after, 1}, {});
        }
        return Prepared{this, i, count, revision, bytes.size(), full, std::move(candidate)};
    }
    RecordBufferUpdate commit(Prepared&& p, rhi::SyncPoint point) noexcept {
        auto& slot = slots[p.index];
        if (p.candidate) {
            slot.allocation = std::move(p.candidate);
        }
        slot.uses.record(point);
        slot.count = p.count;
        slot.revision = p.revision;
        return {*view(p.index), point, p.bytes, p.full};
    }
    std::expected<RecordBufferUpdate, core::Error> upload(
        std::uint32_t i,
        std::uint32_t count,
        std::uint64_t revision,
        std::span<const std::byte> bytes,
        std::span<const rhi::BufferCopyRegion> copies,
        bool full,
        std::span<const std::uint64_t, rhi::kMaxPhysicalQueues> completed,
        bool rejectBeforeSubmit = false) {
        thread.assertOwnerThread();
        // World transactions supply their own recorder through stage().
        if (!commands) {
            auto cmd = device.createCommandContext();
            if (!cmd) {
                return std::unexpected(cmd.error());
            }
            commands = std::move(*cmd);
        }
        if (auto begin = commands->begin(); !begin) {
            return std::unexpected(begin.error());
        }
        struct Guard {
            rhi::CommandContext& cmd;
            ~Guard() {
                cmd.discard();
            }
        } guard{*commands};
        auto prepared = stage(*commands, i, count, revision, bytes, copies, full, completed);
        if (!prepared) {
            return std::unexpected(prepared.error());
        }
        if (rejectBeforeSubmit) {
            return error("Injected record upload rejection before queue submit");
        }
        auto submitted = commands->submit();
        if (!submitted) {
            return std::unexpected(submitted.error());
        }
        return commit(std::move(*prepared), *submitted);
    }
};
} // namespace ar::render::detail
