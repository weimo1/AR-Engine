#include "vulkan/resources/TransientImagePool.h"

#include <algorithm>
#include <utility>

#include "core/Hash.h"
#include "vulkan/core/RhiAccess.h"
#include "vulkan/resources/ImageStore.h"

namespace ar::rhi {

namespace {

std::uint64_t hashImageKey(const TransientImagePool::Impl::Key& key) noexcept {
    core::HashBuilder hb;
    hb.append(key.type)
        .append(key.format)
        .append(key.width)
        .append(key.height)
        .append(key.depth)
        .append(key.mipLevels)
        .append(key.arrayLayers)
        .append(key.samples)
        .append(key.usage);
    return hb.finish();
}

} // namespace

std::unique_ptr<TransientImagePool>
TransientImagePool::Impl::create(const detail::VulkanDevice& vulkan, ImageStore& images) {
    auto impl = std::make_unique<TransientImagePool::Impl>();
    impl->vulkan = &vulkan;
    impl->images = &images;
    return std::make_unique<TransientImagePool>(std::move(impl));
}

void TransientImagePool::Impl::releaseAll() {
    ownerThread.assertOwnerThread();
    if (images != nullptr) {
        for (auto& [hash, entries] : buckets) {
            static_cast<void>(hash);
            for (const Entry& e : entries) {
                static_cast<void>(images->destroy(e.handle));
            }
        }
    }
    buckets.clear();
    pooledCount = 0u;
    activeCheckouts = 0u;
}

TransientImagePool::TransientImagePool(std::unique_ptr<Impl> impl) noexcept
    : m_impl(std::move(impl)) {}

TransientImagePool::~TransientImagePool() = default;

std::expected<ImageHandle, core::Error>
TransientImagePool::acquire(const TransientImageRequest& request) {
    m_impl->ownerThread.assertOwnerThread();
    const Impl::Key key{
        request.desc.type,
        request.desc.format,
        request.desc.width,
        request.desc.height,
        request.desc.depth,
        request.desc.mipLevels,
        request.desc.arrayLayers,
        request.desc.samples,
        request.desc.usage};
    const std::uint64_t hash = hashImageKey(key);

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
            if (!request.allowSameFrameReuse) {
                continue;
            }
        }
        entry.checkedOut = true;
        entry.usedInCurrentFrame = true;
        entry.lastUsedFrame = m_impl->currentFrame;
        ++m_impl->activeCheckouts;
        ++m_impl->hits;
        if (!request.desc.debugName.empty()) {
            m_impl->images->setDebugName(entry.handle, request.desc.debugName);
        }
        return entry.handle;
    }

    auto created = m_impl->images->create(request.desc);
    if (!created) {
        return std::unexpected(std::move(created.error()));
    }

    Impl::Entry entry;
    entry.handle = *created;
    entry.key = key;
    entry.lastUsedFrame = m_impl->currentFrame;
    entry.checkedOut = true;
    entry.usedInCurrentFrame = true;
    if (const auto resolved = detail::RhiAccess::impl(*m_impl->images).resolveImage(*created);
        resolved.has_value() && m_impl->vulkan->table().vkGetImageMemoryRequirements != nullptr) {
        m_impl->vulkan->table().vkGetImageMemoryRequirements(
            m_impl->vulkan->vkDevice(), resolved->image, &entry.memoryRequirements);
    }

    bucket.push_back(entry);
    ++m_impl->pooledCount;
    ++m_impl->activeCheckouts;
    ++m_impl->misses;
    return *created;
}

void TransientImagePool::release(ImageHandle handle, SyncPoint usePoint) noexcept {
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

void TransientImagePool::beginFrame(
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
                static_cast<void>(m_impl->images->destroy(entry.handle));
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

void TransientImagePool::setTtlFrames(std::uint32_t ttlFrames) noexcept {
    m_impl->ownerThread.assertOwnerThread();
    m_impl->ttlFrames = ttlFrames;
}

std::uint32_t TransientImagePool::ttlFrames() const noexcept {
    return m_impl->ttlFrames;
}

std::size_t TransientImagePool::pooledCount() const noexcept {
    return m_impl->pooledCount;
}

std::size_t TransientImagePool::activeCheckoutCount() const noexcept {
    return m_impl->activeCheckouts;
}

std::uint64_t TransientImagePool::cacheHits() const noexcept {
    return m_impl->hits;
}

std::uint64_t TransientImagePool::cacheMisses() const noexcept {
    return m_impl->misses;
}

std::uint64_t TransientImagePool::evictedCount() const noexcept {
    return m_impl->evictions;
}

} // namespace ar::rhi
