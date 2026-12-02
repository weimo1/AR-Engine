#include "render/MeshPool.h"
#include <atomic>
#include <cstring>
#include <limits>
#include <map>
#include "RenderTestHooks.h"
#include "StaticMeshGeometry.h"
#include "core/ThreadAffinity.h"
#include "rhi/SpanAllocator.h"
#include "world/GpuResources.h"
namespace ar::render {
namespace {
std::unexpected<core::Error> meshError(const char* message) {
    return std::unexpected(
        core::Error{core::ErrorCategory::InvalidArguments, core::ErrorStage::Validation, message});
}
} // namespace
#ifdef AR_ENABLE_TEST_HOOKS
namespace {
std::atomic<bool> gFailMesh{false};
}
namespace detail {
void failNextMeshUploadForTesting() noexcept {
    gFailMesh.store(true);
}
} // namespace detail
#endif
struct MeshAllocation::Impl {
    std::shared_ptr<detail::GpuBuffer> vertices, indices;
    std::shared_ptr<const assets::StaticMesh> source;
    StaticMeshRange range{};
};
MeshAllocation::MeshAllocation(std::shared_ptr<Impl> p) : m_impl(std::move(p)) {}
MeshAllocation::~MeshAllocation() = default;
StaticMeshRange MeshAllocation::range() const noexcept {
    return m_impl->range;
}
rhi::BufferHandle MeshAllocation::vertices() const noexcept {
    return m_impl->vertices->handle;
}
rhi::BufferHandle MeshAllocation::indices() const noexcept {
    return m_impl->indices->handle;
}
struct MeshPool::Impl {
    rhi::Device& device;
    core::ThreadOwnerGuard thread;
    std::shared_ptr<detail::GpuBuffer> vertices, indices;
    std::shared_ptr<rhi::SpanAllocator> vertexSpans, indexSpans;
    std::unique_ptr<rhi::CommandContext> commands;
    std::map<std::pair<core::Uuid, std::uint64_t>, std::shared_ptr<const MeshAllocation>> cache;
    std::uint64_t uploaded = 0;
    Impl(rhi::Device& d, std::uint32_t v, std::uint32_t i)
        : device(d), vertexSpans(std::make_shared<rhi::SpanAllocator>(v)),
          indexSpans(std::make_shared<rhi::SpanAllocator>(i)) {}
};
MeshPool::MeshPool(std::unique_ptr<Impl> p) : m_impl(std::move(p)) {}
MeshPool::~MeshPool() = default;
rhi::BufferHandle MeshPool::vertices() const noexcept {
    return m_impl->vertices->handle;
}
rhi::BufferHandle MeshPool::indices() const noexcept {
    return m_impl->indices->handle;
}
MeshPoolCapacity MeshPool::capacity() const noexcept {
    return {
        static_cast<std::uint32_t>(m_impl->vertexSpans->capacity()),
        static_cast<std::uint32_t>(m_impl->indexSpans->capacity()),
        static_cast<std::uint32_t>(m_impl->vertexSpans->usedBytes()),
        static_cast<std::uint32_t>(m_impl->indexSpans->usedBytes())};
}
std::expected<std::unique_ptr<MeshPool>, core::Error> MeshPool::fork() const {
    const auto& s = *m_impl;
    s.thread.assertOwnerThread();
    auto p = std::make_unique<Impl>(s.device, 0, 0);
    p->vertices = s.vertices;
    p->indices = s.indices;
    p->vertexSpans = s.vertexSpans;
    p->indexSpans = s.indexSpans;
    p->cache = s.cache;
    p->uploaded = s.uploaded;
    auto cmd = s.device.createCommandContext();
    if (!cmd) {
        return std::unexpected(cmd.error());
    }
    p->commands = std::move(*cmd);
    return std::unique_ptr<MeshPool>(new MeshPool(std::move(p)));
}
std::expected<std::unique_ptr<MeshPool>, core::Error>
MeshPool::create(rhi::Device& device, std::uint32_t v, std::uint32_t i) {
    if (!v || !i || v > std::uint32_t(std::numeric_limits<std::int32_t>::max())) {
        return meshError("Invalid mesh pool capacities");
    }
    auto p = std::make_unique<Impl>(device, v, i);
    p->vertices = std::make_shared<detail::GpuBuffer>(device);
    p->indices = std::make_shared<detail::GpuBuffer>(device);
    auto vb = device.buffers().create(
        {std::uint64_t(v) * sizeof(PackedStaticVertex),
         rhi::BufferUsage::VertexBuffer | rhi::BufferUsage::TransferDst |
             rhi::BufferUsage::TransferSrc,
         rhi::MemoryDomain::DeviceLocal});
    if (!vb) {
        return std::unexpected(vb.error());
    }
    p->vertices->handle = *vb;
    auto ib = device.buffers().create(
        {std::uint64_t(i) * 4,
         rhi::BufferUsage::IndexBuffer | rhi::BufferUsage::TransferDst |
             rhi::BufferUsage::TransferSrc,
         rhi::MemoryDomain::DeviceLocal});
    if (!ib) {
        return std::unexpected(ib.error());
    }
    p->indices->handle = *ib;
    auto cmd = device.createCommandContext();
    if (!cmd) {
        return std::unexpected(cmd.error());
    }
    p->commands = std::move(*cmd);
    return std::unique_ptr<MeshPool>(new MeshPool(std::move(p)));
}
std::expected<std::shared_ptr<const MeshAllocation>, core::Error> MeshPool::acquire(
    core::Uuid id, std::uint64_t version, std::shared_ptr<const assets::StaticMesh> source) {
    auto& p = *m_impl;
    p.thread.assertOwnerThread();
    if (!id.valid() || !version || !source) {
        return meshError("Mesh asset identity/version/source must be valid");
    }
    const auto key = std::pair{id, version};
    if (auto it = p.cache.find(key); it != p.cache.end()) {
        if (it->second->m_impl->source.get() != source.get()) {
            return meshError("Mesh asset version changed immutable source");
        }
        return it->second;
    }
    std::vector<PackedStaticVertex> vertices;
    std::vector<std::uint32_t> indices;
    auto local =
        detail::appendStaticMeshGeometry(vertices, indices, *source, StaticDrawLimits{}, true);
    if (!local) {
        return std::unexpected(local.error());
    }
    auto v = p.vertexSpans->allocate(vertices.size(), 1);
    if (!v) {
        return std::unexpected(v.error());
    }
    struct Reservation {
        rhi::SpanAllocator& vertices;
        rhi::SpanAllocator& indices;
        rhi::BufferSpan v{}, i{};
        bool retained = false;
        ~Reservation() {
            if (!retained) {
                if (i.valid()) {
                    static_cast<void>(indices.free(i));
                }
                if (v.valid()) {
                    static_cast<void>(vertices.free(v));
                }
            }
        }
    } reserved{*p.vertexSpans, *p.indexSpans, *v};
    auto i = p.indexSpans->allocate(indices.size(), 1);
    if (!i) {
        return std::unexpected(i.error());
    }
    reserved.i = *i;
    auto entry = std::make_shared<MeshAllocation::Impl>();
    entry->vertices = p.vertices;
    entry->indices = p.indices;
    entry->source = std::move(source);
    entry->range = *local;
    entry->range.firstIndex = static_cast<std::uint32_t>(i->offset);
    entry->range.vertexOffset = static_cast<std::int32_t>(v->offset);
    auto lease = std::shared_ptr<const MeshAllocation>(new MeshAllocation(std::move(entry)));
    const auto vertexBytes = std::as_bytes(std::span(vertices));
    const auto indexBytes = std::as_bytes(std::span(indices));
    detail::GpuBuffer staging(p.device);
    auto stage = p.device.buffers().create(
        {vertexBytes.size() + indexBytes.size(),
         rhi::BufferUsage::TransferSrc,
         rhi::MemoryDomain::CpuToGpu});
    if (!stage) {
        return std::unexpected(stage.error());
    }
    staging.handle = *stage;
    if (auto w = p.device.buffers().write(*stage, 0, vertexBytes); !w) {
        return std::unexpected(w.error());
    }
    if (auto w = p.device.buffers().write(*stage, vertexBytes.size(), indexBytes); !w) {
        return std::unexpected(w.error());
    }
    if (auto b = p.commands->begin(); !b) {
        return std::unexpected(b.error());
    }
    struct Discard {
        rhi::CommandContext& cmd;
        ~Discard() {
            cmd.discard();
        }
    } discard{*p.commands};
    std::array<rhi::BufferBarrier, 2> barriers{};
    const std::array handles{p.vertices->handle, p.indices->handle};
    for (std::size_t n = 0; n < 2; ++n) {
        barriers[n] = {
            handles[n],
            0,
            rhi::kWholeSize,
            rhi::PipelineStage::AllCommands,
            rhi::AccessFlags::MemoryRead | rhi::AccessFlags::MemoryWrite,
            rhi::PipelineStage::Copy,
            rhi::AccessFlags::TransferWrite};
    }
    p.commands->barrier(barriers, {});
    const rhi::BufferCopyRegion vc{0, v->offset * sizeof(PackedStaticVertex), vertexBytes.size()},
        ic{vertexBytes.size(), i->offset * 4, indexBytes.size()};
    p.commands->copyBuffer(*stage, p.vertices->handle, {&vc, 1});
    p.commands->copyBuffer(*stage, p.indices->handle, {&ic, 1});
    for (auto& b : barriers) {
        b.srcStage = rhi::PipelineStage::Copy;
        b.srcAccess = rhi::AccessFlags::TransferWrite;
        b.dstStage = rhi::PipelineStage::AllCommands;
        b.dstAccess = rhi::AccessFlags::MemoryRead;
    }
    p.commands->barrier(barriers, {});
#ifdef AR_ENABLE_TEST_HOOKS
    if (gFailMesh.exchange(false)) {
        return meshError("Injected mesh upload rejection before submit");
    }
#endif
    auto point = p.commands->submit();
    if (!point) {
        return std::unexpected(point.error());
    }
    // A failed wait cannot release potentially in-flight ranges for another asset to overwrite.
    reserved.retained = true;
    if (auto waited = p.device.queues().wait(*point); !waited) {
        return std::unexpected(waited.error());
    }
    reserved.retained = false;
    p.cache.emplace(key, lease);
    reserved.retained = true;
    p.uploaded += vertexBytes.size() + indexBytes.size();
    return lease;
}
std::uint64_t MeshPool::uploadedBytes() const noexcept {
    return m_impl->uploaded;
}
std::size_t MeshPool::meshCount() const noexcept {
    return m_impl->cache.size();
}
} // namespace ar::render
