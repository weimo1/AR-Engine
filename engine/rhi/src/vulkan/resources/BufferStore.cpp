#include "vulkan/resources/BufferStore.h"

#include <cstring>
#include <utility>

#include <vk_mem_alloc.h>

#include "vulkan/VulkanResult.h"
#include "vulkan/resources/VulkanFormat.h"

namespace ar::rhi {

namespace {

core::Error bufError(
    core::ErrorCategory category,
    core::ErrorStage stage,
    std::string message,
    std::optional<core::ErrorOrigin> origin = std::nullopt) {
    return core::Error{category, stage, std::move(message), std::move(origin)};
}

std::optional<core::ErrorOrigin> vkOrigin(VkResult result) {
    return core::ErrorOrigin{"vulkan", static_cast<std::int64_t>(result)};
}

} // namespace

std::unique_ptr<BufferStore>
BufferStore::Impl::create(const detail::VulkanDevice& vulkan, RetireQueue& retireQueue) {
    auto impl = std::make_unique<BufferStore::Impl>();
    impl->vulkan = &vulkan;
    impl->retireQueue = &retireQueue;
    return std::make_unique<BufferStore>(std::move(impl));
}

std::optional<ResolvedBuffer> BufferStore::Impl::resolve(BufferHandle handle) const noexcept {
    const Entry* entry = pool.tryGet(handle);
    if (entry == nullptr) {
        return std::nullopt;
    }
    return ResolvedBuffer{
        entry->buffer, entry->allocation, entry->mapped, entry->info, entry->retireId};
}

void BufferStore::Impl::registerDestroyHook(DestroyHook hook) {
    ownerThread.assertOwnerThread();
    destroyHooks.push_back(std::move(hook));
}

BufferStore::BufferStore(std::unique_ptr<Impl> impl) noexcept : m_impl(std::move(impl)) {}

BufferStore::~BufferStore() = default;

std::expected<BufferHandle, core::Error> BufferStore::create(const BufferDesc& desc) {
    m_impl->ownerThread.assertOwnerThread();
    if (desc.size == 0u) {
        return std::unexpected(bufError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "BufferDesc::size must be positive"));
    }
    if (desc.usage == BufferUsage::None) {
        return std::unexpected(bufError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "BufferDesc::usage must specify at least one BufferUsage bit"));
    }
    const auto& caps = m_impl->vulkan->caps();
    if (desc.size > caps.maxBufferSize) {
        return std::unexpected(bufError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "BufferDesc::size exceeds device maxBufferSize"));
    }
    if (core::hasAny(desc.usage, BufferUsage::ShaderDeviceAddress) &&
        !caps.supportsBufferDeviceAddress) {
        return std::unexpected(bufError(
            core::ErrorCategory::RequestedApiUnsupported,
            core::ErrorStage::Capability,
            "BufferUsage::ShaderDeviceAddress requested on device without bufferDeviceAddress"));
    }

    const bool needsBda =
        core::hasAny(desc.usage, BufferUsage::ShaderDeviceAddress) ||
        (m_impl->vulkan->caps().supportsBufferDeviceAddress &&
         core::hasAny(desc.usage, BufferUsage::StorageBuffer | BufferUsage::UniformBuffer));

    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = desc.size;
    bci.usage = detail::toVkBufferUsage(desc.usage);
    if (needsBda) {
        bci.usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    }
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    VmaAllocationCreateInfo aci{};
    switch (desc.memory) {
    case MemoryDomain::DeviceLocal:
        aci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        break;
    case MemoryDomain::CpuToGpu:
        aci.usage = VMA_MEMORY_USAGE_AUTO;
        aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                    VMA_ALLOCATION_CREATE_MAPPED_BIT;
        break;
    case MemoryDomain::GpuToCpu:
        aci.usage = VMA_MEMORY_USAGE_AUTO;
        aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
        break;
    }

    VkBuffer vkBuf = VK_NULL_HANDLE;
    VmaAllocation alloc = nullptr;
    VmaAllocationInfo allocInfo{};
    const VkResult res =
        vmaCreateBuffer(m_impl->vulkan->allocator(), &bci, &aci, &vkBuf, &alloc, &allocInfo);
    if (res != VK_SUCCESS) {
        return std::unexpected(bufError(
            core::ErrorCategory::InitializationFailed,
            core::ErrorStage::Capability,
            "vmaCreateBuffer failed: " + detail::vkResultName(res),
            vkOrigin(res)));
    }

    std::uint64_t bda = 0u;
    if (needsBda && m_impl->vulkan->table().vkGetBufferDeviceAddress != nullptr) {
        VkBufferDeviceAddressInfo addrInfo{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
        addrInfo.buffer = vkBuf;
        bda =
            m_impl->vulkan->table().vkGetBufferDeviceAddress(m_impl->vulkan->vkDevice(), &addrInfo);
    }

    if (!desc.debugName.empty()) {
        m_impl->vulkan->setObjectName(
            VK_OBJECT_TYPE_BUFFER, reinterpret_cast<std::uint64_t>(vkBuf), desc.debugName);
    }

    VmaAllocator allocator = m_impl->vulkan->allocator();
    const RetireRecordId retireId = m_impl->retireQueue->track(
        RetireResourceKind::Buffer,
        [allocator, vkBuf, alloc]() noexcept { vmaDestroyBuffer(allocator, vkBuf, alloc); });

    Impl::Entry entry;
    entry.buffer = vkBuf;
    entry.allocation = alloc;
    entry.mapped = allocInfo.pMappedData;
    entry.info =
        BufferInfo{desc.size, desc.usage, desc.memory, bda, allocInfo.pMappedData != nullptr};
    entry.retireId = retireId;

    const BufferHandle handle = m_impl->pool.create(entry);
    if (!handle.valid()) {
        m_impl->retireQueue->retire(retireId);
        return std::unexpected(bufError(
            core::ErrorCategory::InternalError,
            core::ErrorStage::Capability,
            "BufferStore slot pool capacity exhausted"));
    }
    return handle;
}

std::expected<void, core::Error> BufferStore::destroy(BufferHandle handle) {
    m_impl->ownerThread.assertOwnerThread();
    Impl::Entry* entry = m_impl->pool.tryGet(handle);
    if (entry == nullptr) {
        return std::unexpected(bufError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "BufferHandle is invalid or already destroyed"));
    }
    const RetireRecordId retireId = entry->retireId;
    for (auto& hook : m_impl->destroyHooks) {
        if (hook) {
            hook(handle);
        }
    }
    static_cast<void>(m_impl->pool.destroy(handle));
    m_impl->retireQueue->retire(retireId);
    return {};
}

bool BufferStore::isValid(BufferHandle handle) const noexcept {
    return m_impl->pool.tryGet(handle) != nullptr;
}

std::optional<BufferInfo> BufferStore::info(BufferHandle handle) const noexcept {
    const Impl::Entry* entry = m_impl->pool.tryGet(handle);
    return entry != nullptr ? std::optional<BufferInfo>{entry->info} : std::nullopt;
}

std::span<std::byte> BufferStore::mappedSpan(BufferHandle handle) noexcept {
    m_impl->ownerThread.assertOwnerThread();
    Impl::Entry* entry = m_impl->pool.tryGet(handle);
    if (entry == nullptr || entry->mapped == nullptr) {
        return {};
    }
    return std::span<std::byte>(
        static_cast<std::byte*>(entry->mapped), static_cast<std::size_t>(entry->info.size));
}

std::span<const std::byte> BufferStore::mappedSpan(BufferHandle handle) const noexcept {
    const Impl::Entry* entry = m_impl->pool.tryGet(handle);
    if (entry == nullptr || entry->mapped == nullptr) {
        return {};
    }
    return std::span<const std::byte>(
        static_cast<const std::byte*>(entry->mapped), static_cast<std::size_t>(entry->info.size));
}

std::uint64_t BufferStore::deviceAddress(BufferHandle handle) const noexcept {
    const Impl::Entry* entry = m_impl->pool.tryGet(handle);
    return entry != nullptr ? entry->info.deviceAddress : 0u;
}

std::expected<void, core::Error>
BufferStore::write(BufferHandle handle, std::uint64_t offset, std::span<const std::byte> bytes) {
    m_impl->ownerThread.assertOwnerThread();
    Impl::Entry* entry = m_impl->pool.tryGet(handle);
    if (entry == nullptr) {
        return std::unexpected(bufError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "BufferHandle is invalid or expired"));
    }
    if (entry->mapped == nullptr) {
        return std::unexpected(bufError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "direct CPU write requires a host-mapped buffer (CpuToGpu or GpuToCpu)"));
    }
    if (offset > entry->info.size || bytes.size() > entry->info.size - offset) {
        return std::unexpected(bufError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "BufferStore::write range exceeds buffer size"));
    }
    if (bytes.empty()) {
        return {};
    }
    std::memcpy(static_cast<std::byte*>(entry->mapped) + offset, bytes.data(), bytes.size());
    return flush(handle, offset, bytes.size());
}

std::expected<void, core::Error>
BufferStore::read(BufferHandle handle, std::uint64_t offset, std::span<std::byte> outBytes) const {
    m_impl->ownerThread.assertOwnerThread();
    const Impl::Entry* entry = m_impl->pool.tryGet(handle);
    if (entry == nullptr) {
        return std::unexpected(bufError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "BufferHandle is invalid or expired"));
    }
    if (entry->mapped == nullptr) {
        return std::unexpected(bufError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "direct CPU read requires a host-mapped buffer"));
    }
    if (offset > entry->info.size || outBytes.size() > entry->info.size - offset) {
        return std::unexpected(bufError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "BufferStore::read range exceeds buffer size"));
    }
    if (outBytes.empty()) {
        return {};
    }
    if (auto inv = invalidate(handle, offset, outBytes.size()); !inv) {
        return inv;
    }
    std::memcpy(
        outBytes.data(), static_cast<const std::byte*>(entry->mapped) + offset, outBytes.size());
    return {};
}

std::expected<void, core::Error>
BufferStore::flush(BufferHandle handle, std::uint64_t offset, std::uint64_t size) const {
    const Impl::Entry* entry = m_impl->pool.tryGet(handle);
    if (entry == nullptr || entry->mapped == nullptr) {
        return std::unexpected(bufError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "BufferStore::flush requires a live host-mapped buffer"));
    }
    if (offset > entry->info.size || (size != kWholeSize && size > entry->info.size - offset)) {
        return std::unexpected(bufError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "BufferStore::flush range exceeds buffer size"));
    }
    const VkDeviceSize flushSize = (size == kWholeSize) ? VK_WHOLE_SIZE : size;
    const VkResult res =
        vmaFlushAllocation(m_impl->vulkan->allocator(), entry->allocation, offset, flushSize);
    if (res != VK_SUCCESS) {
        return std::unexpected(bufError(
            core::ErrorCategory::OutputFailed,
            core::ErrorStage::Output,
            "vmaFlushAllocation failed: " + detail::vkResultName(res),
            vkOrigin(res)));
    }
    return {};
}

std::expected<void, core::Error>
BufferStore::invalidate(BufferHandle handle, std::uint64_t offset, std::uint64_t size) const {
    const Impl::Entry* entry = m_impl->pool.tryGet(handle);
    if (entry == nullptr || entry->mapped == nullptr) {
        return std::unexpected(bufError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "BufferStore::invalidate requires a live host-mapped buffer"));
    }
    if (offset > entry->info.size || (size != kWholeSize && size > entry->info.size - offset)) {
        return std::unexpected(bufError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "BufferStore::invalidate range exceeds buffer size"));
    }
    const VkDeviceSize invSize = (size == kWholeSize) ? VK_WHOLE_SIZE : size;
    const VkResult res =
        vmaInvalidateAllocation(m_impl->vulkan->allocator(), entry->allocation, offset, invSize);
    if (res != VK_SUCCESS) {
        return std::unexpected(bufError(
            core::ErrorCategory::OutputFailed,
            core::ErrorStage::Output,
            "vmaInvalidateAllocation failed: " + detail::vkResultName(res),
            vkOrigin(res)));
    }
    return {};
}

void BufferStore::setDebugName(BufferHandle handle, std::string_view name) const noexcept {
    const Impl::Entry* entry = m_impl->pool.tryGet(handle);
    if (entry != nullptr) {
        m_impl->vulkan->setObjectName(
            VK_OBJECT_TYPE_BUFFER, reinterpret_cast<std::uint64_t>(entry->buffer), name);
    }
}

std::size_t BufferStore::liveCount() const noexcept {
    return m_impl->pool.size();
}

} // namespace ar::rhi
