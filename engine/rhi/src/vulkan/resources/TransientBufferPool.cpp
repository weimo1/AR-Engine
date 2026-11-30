#include "vulkan/resources/TransientBufferPool.h"

#include <algorithm>
#include <utility>

#include "core/Hash.h"

namespace ar::rhi {

namespace {

std::uint64_t hashBufferKey(const TransientBufferPool::Impl::Key& key) noexcept {
    core::HashBuilder hb;
    hb.append(key.size).append(key.usage).append(key.memory);
    return hb.finish();
}

} // namespace

std::unique_ptr<TransientBufferPool> TransientBufferPool::Impl::create(BufferStore& buffers) {
    auto impl = std::make_unique<TransientBufferPool::Impl>();
    impl->buffers = &buffers;
    return std::make_unique<TransientBufferPool>(std::move(impl));
}

void TransientBufferPool::Impl::releaseAll() {
    ownerThread.assertOwnerThread();
    if (buffers != nullptr) {
        for (auto& [hash, entries] : buckets) {
            static_cast<void>(hash);
            for (const Entry& e : entries) {
                static_cast<void>(buffers->destroy(e.handle));
            }
        }
    }
    buckets.clear();
    pooledCount = 0u;
    activeCheckouts = 0u;
}

TransientBufferPool::TransientBufferPool(std::unique_ptr<Impl> impl) noexcept
    : m_impl(std::move(impl)) {}

TransientBufferPool::~TransientBufferPool() = default;

std::expected<BufferHandle, core::Error>
TransientBufferPool::acquire(const TransientBufferRequest& request) {
    m_impl->ownerThread.assertOwnerThread();
    const Impl::Key key{request.desc.size, request.desc.usage, request.desc.memory};
    const std::uint64_t hash = hashBufferKey(key);
    const bool allowSameFrame =
        request.allowSameFrameReuse && (request.desc.memory == MemoryDomain::DeviceLocal);

    auto& bucket = m_impl->buckets[hash];
    for (Impl::Entry& entry : bucket) {
        if (entry.checkedOut || entry.key != key) {
            continue;
        }
        // Same-frame permission covers ordered reuse within one recording, never an
        // outstanding submit (including a submit on another physical queue).
        if (!entry.inUseUntil.isSatisfiedBy(m_impl->lastCompletedValues)) {
            continue;
        }
        if (entry.usedInCurrentFrame) {
            if (!allowSameFrame) {
                continue;
            }
        }
        entry.checkedOut = true;
        entry.usedInCurrentFrame = true;
        entry.lastUsedFrame = m_impl->currentFrame;
        ++m_impl->activeCheckouts;
        ++m_impl->hits;
        if (!request.desc.debugName.empty()) {
            m_impl->buffers->setDebugName(entry.handle, request.desc.debugName);
        }
        return entry.handle;
    }

    auto created = m_impl->buffers->create(request.desc);
    if (!created) {
        return std::unexpected(std::move(created.error()));
    }
    Impl::Entry entry;
    entry.handle = *created;
    entry.key = key;
    entry.lastUsedFrame = m_impl->currentFrame;
    entry.checkedOut = true;
    entry.usedInCurrentFrame = true;
    bucket.push_back(entry);
    ++m_impl->pooledCount;
    ++m_impl->activeCheckouts;
    ++m_impl->misses;
    return *created;
}

void TransientBufferPool::release(BufferHandle handle, SyncPoint usePoint) noexcept {
    m_impl->ownerThread.assertOwnerThread();
    for (auto& [hash, entries] : m_impl->buckets) {
        static_cast<void>(hash);
        for (Impl::Entry& entry : entries) {
            if (entry.handle == handle) {
                if (entry.checkedOut) {
                    entry.checkedOut = false;
                    if (m_impl->activeCheckouts > 0u) {
                        --m_impl->activeCheckouts;
                    }
                }
                entry.inUseUntil.record(usePoint);
                return;
            }
        }
    }
}

void TransientBufferPool::beginFrame(
    std::uint64_t currentFrame,
    std::span<const std::uint64_t, kMaxPhysicalQueues> completedValues) {
    m_impl->ownerThread.assertOwnerThread();
    m_impl->currentFrame = currentFrame;
    std::copy(completedValues.begin(), completedValues.end(), m_impl->lastCompletedValues.begin());

    for (auto it = m_impl->buckets.begin(); it != m_impl->buckets.end();) {
        auto& entries = it->second;
        for (std::size_t i = 0u; i < entries.size();) {
            Impl::Entry& entry = entries[i];
            entry.usedInCurrentFrame = false;
            const bool expired = !entry.checkedOut && (currentFrame > entry.lastUsedFrame) &&
                                 ((currentFrame - entry.lastUsedFrame) > m_impl->ttlFrames) &&
                                 entry.inUseUntil.isSatisfiedBy(completedValues);
            if (expired) {
                static_cast<void>(m_impl->buffers->destroy(entry.handle));
                entries.erase(entries.begin() + static_cast<std::ptrdiff_t>(i));
                --m_impl->pooledCount;
                ++m_impl->evictions;
            } else {
                ++i;
            }
        }
        if (entries.empty()) {
            it = m_impl->buckets.erase(it);
        } else {
            ++it;
        }
    }
}

void TransientBufferPool::setTtlFrames(std::uint32_t ttlFrames) noexcept {
    m_impl->ownerThread.assertOwnerThread();
    m_impl->ttlFrames = ttlFrames;
}

std::uint32_t TransientBufferPool::ttlFrames() const noexcept {
    return m_impl->ttlFrames;
}

std::size_t TransientBufferPool::pooledCount() const noexcept {
    return m_impl->pooledCount;
}

std::size_t TransientBufferPool::activeCheckoutCount() const noexcept {
    return m_impl->activeCheckouts;
}

std::uint64_t TransientBufferPool::cacheHits() const noexcept {
    return m_impl->hits;
}

std::uint64_t TransientBufferPool::cacheMisses() const noexcept {
    return m_impl->misses;
}

std::uint64_t TransientBufferPool::evictedCount() const noexcept {
    return m_impl->evictions;
}

} // namespace ar::rhi
