#include "graph/RgInternal.h"

#include <algorithm>
#include <array>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "core/Assert.h"
#include "core/Hash.h"

namespace ar::render {

namespace {

struct ImageViewBindingKey {
    std::uint64_t viewRaw = 0u;
    rhi::BindlessKind kind = rhi::BindlessKind::SampledImage;
    constexpr bool operator==(const ImageViewBindingKey&) const noexcept = default;
};

struct ImageViewBindingKeyHash {
    std::size_t operator()(const ImageViewBindingKey& k) const noexcept {
        core::HashBuilder hb;
        hb.append(k.viewRaw).append(static_cast<std::uint8_t>(k.kind));
        return static_cast<std::size_t>(hb.finish());
    }
};

struct BufferBindingKey {
    std::uint64_t bufferRaw = 0u;
    std::uint64_t offset = 0u;
    std::uint64_t size = 0u;
    rhi::BindlessKind kind = rhi::BindlessKind::StorageBuffer;
    constexpr bool operator==(const BufferBindingKey&) const noexcept = default;
};

struct BufferBindingKeyHash {
    std::size_t operator()(const BufferBindingKey& k) const noexcept {
        core::HashBuilder hb;
        hb.append(k.bufferRaw)
            .append(k.offset)
            .append(k.size)
            .append(static_cast<std::uint8_t>(k.kind));
        return static_cast<std::size_t>(hb.finish());
    }
};

bool isFullImageDefaultRange(const RgTextureDesc& desc, const rhi::SubresourceRange& r) noexcept {
    const rhi::ImageAspect defAspect =
        rhi::isDepthFormat(desc.format) ? rhi::ImageAspect::Depth : rhi::ImageAspect::Color;
    return r.aspectMask == defAspect && r.baseMipLevel == 0u && r.levelCount == desc.mipLevels &&
           r.baseArrayLayer == 0u && r.layerCount == desc.arrayLayers;
}

std::expected<rhi::ImageViewHandle, core::Error> resolveImageViewForRange(
    rhi::Device& device,
    rhi::ImageHandle img,
    const RgTextureDesc& desc,
    const rhi::SubresourceRange& range,
    bool force2DAttachment,
    std::optional<rhi::ImageViewType> explicitViewType = std::nullopt) {
    const auto defaultViewType = [&]() noexcept -> rhi::ImageViewType {
        if (desc.type == rhi::ImageType::Image3D) {
            return rhi::ImageViewType::View3D;
        }
        if (desc.type == rhi::ImageType::ImageCube) {
            return (desc.arrayLayers > 6u) ? rhi::ImageViewType::ViewCubeArray
                                           : rhi::ImageViewType::ViewCube;
        }
        return (desc.arrayLayers > 1u) ? rhi::ImageViewType::View2DArray
                                       : rhi::ImageViewType::View2D;
    };
    const bool matchesDefaultViewType =
        !explicitViewType.has_value() || *explicitViewType == defaultViewType();
    if (!force2DAttachment && isFullImageDefaultRange(desc, range) && matchesDefaultViewType) {
        return device.images().getDefaultView(img);
    }
    if (force2DAttachment && desc.type == rhi::ImageType::Image2D &&
        isFullImageDefaultRange(desc, range) && matchesDefaultViewType) {
        return device.images().getDefaultView(img);
    }
    std::optional<rhi::ImageViewType> viewOverride = explicitViewType;
    if (!viewOverride.has_value() && force2DAttachment) {
        viewOverride =
            (range.layerCount > 1u) ? rhi::ImageViewType::View2DArray : rhi::ImageViewType::View2D;
    }
    return device.images().getOrCreateSubView(img, range, rhi::Format::Undefined, viewOverride);
}

void pushUniqueImage(std::vector<rhi::ImageHandle>& list, rhi::ImageHandle h) {
    if (!h.valid()) {
        return;
    }
    if (std::find(list.begin(), list.end(), h) == list.end()) {
        list.push_back(h);
    }
}

void pushUniqueBuffer(std::vector<rhi::BufferHandle>& list, rhi::BufferHandle h) {
    if (!h.valid()) {
        return;
    }
    if (std::find(list.begin(), list.end(), h) == list.end()) {
        list.push_back(h);
    }
}

} // namespace

// ============================================================================
// TransientBindingCache
// ============================================================================

struct TransientBindingCache::Impl {
    std::unordered_map<ImageViewBindingKey, rhi::BindingInfo, ImageViewBindingKeyHash> imageViews;
    std::unordered_map<BufferBindingKey, rhi::BindingInfo, BufferBindingKeyHash> buffers;
    std::uint64_t hits = 0u;
    std::uint64_t misses = 0u;
};

TransientBindingCache::TransientBindingCache() : m_impl(std::make_unique<Impl>()) {}
TransientBindingCache::~TransientBindingCache() = default;
TransientBindingCache::TransientBindingCache(TransientBindingCache&&) noexcept = default;
TransientBindingCache& TransientBindingCache::operator=(TransientBindingCache&&) noexcept = default;

std::expected<std::uint32_t, core::Error>
TransientBindingCache::resolveSampledImage(rhi::Device& device, rhi::ImageViewHandle view) {
    const ImageViewBindingKey key{view.raw, rhi::BindlessKind::SampledImage};
    auto it = m_impl->imageViews.find(key);
    if (it != m_impl->imageViews.end()) {
        if (device.images().isViewValid(view) &&
            device.binding().resolve(it->second.handle).has_value()) {
            ++m_impl->hits;
            return it->second.shaderIndex;
        }
        m_impl->imageViews.erase(it);
    }
    auto reg = device.binding().registerSampledImage(view);
    if (!reg) {
        return std::unexpected(std::move(reg.error()));
    }
    m_impl->imageViews.emplace(key, *reg);
    ++m_impl->misses;
    return reg->shaderIndex;
}

std::expected<std::uint32_t, core::Error>
TransientBindingCache::resolveStorageImage(rhi::Device& device, rhi::ImageViewHandle view) {
    const ImageViewBindingKey key{view.raw, rhi::BindlessKind::StorageImage};
    auto it = m_impl->imageViews.find(key);
    if (it != m_impl->imageViews.end()) {
        if (device.images().isViewValid(view) &&
            device.binding().resolve(it->second.handle).has_value()) {
            ++m_impl->hits;
            return it->second.shaderIndex;
        }
        m_impl->imageViews.erase(it);
    }
    auto reg = device.binding().registerStorageImage(view);
    if (!reg) {
        return std::unexpected(std::move(reg.error()));
    }
    m_impl->imageViews.emplace(key, *reg);
    ++m_impl->misses;
    return reg->shaderIndex;
}

std::expected<std::uint32_t, core::Error> TransientBindingCache::resolveStorageBuffer(
    rhi::Device& device, rhi::BufferHandle buffer, std::uint64_t offset, std::uint64_t size) {
    const BufferBindingKey key{buffer.raw, offset, size, rhi::BindlessKind::StorageBuffer};
    auto it = m_impl->buffers.find(key);
    if (it != m_impl->buffers.end()) {
        if (device.buffers().isValid(buffer) &&
            device.binding().resolve(it->second.handle).has_value()) {
            ++m_impl->hits;
            return it->second.shaderIndex;
        }
        m_impl->buffers.erase(it);
    }
    auto reg = device.binding().registerStorageBuffer(buffer, offset, size);
    if (!reg) {
        return std::unexpected(std::move(reg.error()));
    }
    m_impl->buffers.emplace(key, *reg);
    ++m_impl->misses;
    return reg->shaderIndex;
}

std::expected<std::uint32_t, core::Error> TransientBindingCache::resolveUniformBuffer(
    rhi::Device& device, rhi::BufferHandle buffer, std::uint64_t offset, std::uint64_t size) {
    const BufferBindingKey key{buffer.raw, offset, size, rhi::BindlessKind::UniformBuffer};
    auto it = m_impl->buffers.find(key);
    if (it != m_impl->buffers.end()) {
        if (device.buffers().isValid(buffer) &&
            device.binding().resolve(it->second.handle).has_value()) {
            ++m_impl->hits;
            return it->second.shaderIndex;
        }
        m_impl->buffers.erase(it);
    }
    auto reg = device.binding().registerUniformBuffer(buffer, offset, size);
    if (!reg) {
        return std::unexpected(std::move(reg.error()));
    }
    m_impl->buffers.emplace(key, *reg);
    ++m_impl->misses;
    return reg->shaderIndex;
}

void TransientBindingCache::pruneInvalid(const rhi::Device& device) {
    for (auto it = m_impl->imageViews.begin(); it != m_impl->imageViews.end();) {
        const rhi::ImageViewHandle view{it->first.viewRaw};
        if (!device.images().isViewValid(view) ||
            !device.binding().resolve(it->second.handle).has_value()) {
            it = m_impl->imageViews.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = m_impl->buffers.begin(); it != m_impl->buffers.end();) {
        const rhi::BufferHandle buf{it->first.bufferRaw};
        if (!device.buffers().isValid(buf) ||
            !device.binding().resolve(it->second.handle).has_value()) {
            it = m_impl->buffers.erase(it);
        } else {
            ++it;
        }
    }
}

void TransientBindingCache::clear(rhi::BindingSystem& binding) {
    for (const auto& [key, info] : m_impl->imageViews) {
        static_cast<void>(key);
        if (binding.resolve(info.handle).has_value()) {
            binding.unregister(info.handle);
        }
    }
    for (const auto& [key, info] : m_impl->buffers) {
        static_cast<void>(key);
        if (binding.resolve(info.handle).has_value()) {
            binding.unregister(info.handle);
        }
    }
    m_impl->imageViews.clear();
    m_impl->buffers.clear();
}

std::size_t TransientBindingCache::cachedImageViewCount() const noexcept {
    return m_impl->imageViews.size();
}
std::size_t TransientBindingCache::cachedBufferCount() const noexcept {
    return m_impl->buffers.size();
}
std::uint64_t TransientBindingCache::cacheHits() const noexcept {
    return m_impl->hits;
}
std::uint64_t TransientBindingCache::cacheMisses() const noexcept {
    return m_impl->misses;
}

std::optional<rhi::BindingInfo> TransientBindingCache::findImageBindingInfo(
    rhi::ImageViewHandle view, rhi::BindlessKind kind) const noexcept {
    const ImageViewBindingKey key{view.raw, kind};
    const auto it = m_impl->imageViews.find(key);
    if (it == m_impl->imageViews.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::optional<rhi::BindingInfo> TransientBindingCache::findBufferBindingInfo(
    rhi::BufferHandle buffer,
    std::uint64_t offset,
    std::uint64_t size,
    rhi::BindlessKind kind) const noexcept {
    const BufferBindingKey key{buffer.raw, offset, size, kind};
    const auto it = m_impl->buffers.find(key);
    if (it == m_impl->buffers.end()) {
        return std::nullopt;
    }
    return it->second;
}

// ============================================================================
// RgExecutionReceipt
// ============================================================================

void RgExecutionReceipt::retireConservatively() noexcept {
    rhi::SyncPoint conservative{};
    if (active() && m_device != nullptr && !m_device->isClosed()) {
        conservative = m_device->queues().lastSubmitted(m_queueRole);
        const rhi::SyncPoint releaseFence = conservative.valid() ? conservative : rhi::SyncPoint{};
        for (const rhi::ImageHandle img : m_uniqueImages) {
            m_device->transientImages().release(img, releaseFence);
        }
        for (const rhi::BufferHandle buf : m_uniqueBuffers) {
            m_device->transientBuffers().release(buf, releaseFence);
        }
        m_uniqueImages.clear();
        m_uniqueBuffers.clear();
    }
    if (m_traceCaptureToken != 0u) {
        // Conservative retirement protects transient GPU resources without fabricating an explicit
        // Submitted state for an unconfirmed recording.
        detail::bindingTraceMarkConservativelyRetired(
            m_bindingTrace, m_traceCaptureToken, conservative);
        m_bindingTrace.reset();
        m_traceCaptureToken = 0u;
    }
    m_device = nullptr;
}

RgExecutionReceipt::~RgExecutionReceipt() noexcept {
    retireConservatively();
}

RgExecutionReceipt::RgExecutionReceipt(RgExecutionReceipt&& other) noexcept
    : m_device(std::exchange(other.m_device, nullptr)), m_queueRole(other.m_queueRole),
      m_uniqueImages(std::move(other.m_uniqueImages)),
      m_uniqueBuffers(std::move(other.m_uniqueBuffers)),
      m_bindingTrace(std::move(other.m_bindingTrace)),
      m_traceCaptureToken(std::exchange(other.m_traceCaptureToken, 0u)) {
    other.m_uniqueImages.clear();
    other.m_uniqueBuffers.clear();
    other.m_bindingTrace.reset();
}

RgExecutionReceipt& RgExecutionReceipt::operator=(RgExecutionReceipt&& other) noexcept {
    if (this != &other) {
        retireConservatively();
        m_device = std::exchange(other.m_device, nullptr);
        m_queueRole = other.m_queueRole;
        m_uniqueImages = std::move(other.m_uniqueImages);
        m_uniqueBuffers = std::move(other.m_uniqueBuffers);
        m_bindingTrace = std::move(other.m_bindingTrace);
        m_traceCaptureToken = std::exchange(other.m_traceCaptureToken, 0u);
        other.m_uniqueImages.clear();
        other.m_uniqueBuffers.clear();
        other.m_bindingTrace.reset();
    }
    return *this;
}

void RgExecutionReceipt::commit(rhi::Device& device, rhi::SyncPoint submitPoint) noexcept {
    for (const rhi::ImageHandle img : m_uniqueImages) {
        device.transientImages().release(img, submitPoint);
    }
    for (const rhi::BufferHandle buf : m_uniqueBuffers) {
        device.transientBuffers().release(buf, submitPoint);
    }
    m_uniqueImages.clear();
    m_uniqueBuffers.clear();
    if (m_traceCaptureToken != 0u) {
        detail::bindingTraceMarkSubmitted(m_bindingTrace, m_traceCaptureToken, submitPoint);
        m_bindingTrace.reset();
        m_traceCaptureToken = 0u;
    }
    m_device = nullptr;
}

void RgExecutionReceipt::abort(rhi::Device& device) noexcept {
    for (const rhi::ImageHandle img : m_uniqueImages) {
        device.transientImages().release(img, rhi::SyncPoint{});
    }
    for (const rhi::BufferHandle buf : m_uniqueBuffers) {
        device.transientBuffers().release(buf, rhi::SyncPoint{});
    }
    m_uniqueImages.clear();
    m_uniqueBuffers.clear();
    if (m_traceCaptureToken != 0u) {
        detail::bindingTraceMarkAborted(m_bindingTrace, m_traceCaptureToken);
        m_bindingTrace.reset();
        m_traceCaptureToken = 0u;
    }
    m_device = nullptr;
}

// ============================================================================
// RgExecutionState token resolution & runtime safety guard
// ============================================================================

namespace detail {

void RgExecutionState::failRecord(core::ErrorCategory category, std::string message) {
    if (!recordError.has_value()) {
        recordError = core::Error{category, core::ErrorStage::Validation, std::move(message)};
    }
}

const RgTextureAccessRecord* RgExecutionState::resolveTextureAccess(
    std::uint16_t passIndex, std::uint16_t accessIndex, std::uint32_t graphGen) {
    if (recordError.has_value()) {
        return nullptr;
    }
    if (graph == nullptr || graphGen != graph->graphGen || passIndex >= graph->passes.size()) {
        failRecord(
            core::ErrorCategory::InvalidArguments,
            "RenderGraph record context received a stale or cross-pass texture token");
        return nullptr;
    }
    const auto& pass = graph->passes[passIndex];
    if (accessIndex >= pass.textureAccessCount) {
        failRecord(
            core::ErrorCategory::InvalidArguments,
            "RenderGraph record context received an out-of-range texture access token");
        return nullptr;
    }
    return &graph->textureAccesses[pass.textureAccessBegin + accessIndex];
}

const RgBufferAccessRecord* RgExecutionState::resolveBufferAccess(
    std::uint16_t passIndex, std::uint16_t accessIndex, std::uint32_t graphGen) {
    if (recordError.has_value()) {
        return nullptr;
    }
    if (graph == nullptr || graphGen != graph->graphGen || passIndex >= graph->passes.size()) {
        failRecord(
            core::ErrorCategory::InvalidArguments,
            "RenderGraph record context received a stale or cross-pass buffer token");
        return nullptr;
    }
    const auto& pass = graph->passes[passIndex];
    if (accessIndex >= pass.bufferAccessCount) {
        failRecord(
            core::ErrorCategory::InvalidArguments,
            "RenderGraph record context received an out-of-range buffer access token");
        return nullptr;
    }
    return &graph->bufferAccesses[pass.bufferAccessBegin + accessIndex];
}

std::uint32_t RgExecutionState::resolveTextureBindlessSlot(
    const RgTextureAccessRecord& access, rhi::BindlessKind kind) {
    const rhi::ImageHandle physImg = resolvedImages[access.textureId];
    if (!physImg.valid()) {
        failRecord(
            core::ErrorCategory::InvalidState,
            "RenderGraph texture token has no resolved physical ImageHandle");
        return rhi::kBindlessDefaultSlot;
    }
    const auto& tex = graph->textures[access.textureId];
    auto view = resolveImageViewForRange(
        *device, physImg, tex.desc, access.range, false, access.viewTypeOverride);
    if (!view) {
        failRecord(view.error().category, view.error().message);
        return rhi::kBindlessDefaultSlot;
    }
    auto slot = (kind == rhi::BindlessKind::StorageImage)
                    ? bindingCache->resolveStorageImage(*device, *view)
                    : bindingCache->resolveSampledImage(*device, *view);
    if (!slot) {
        failRecord(slot.error().category, slot.error().message);
        return rhi::kBindlessDefaultSlot;
    }
    return *slot;
}

std::uint32_t RgExecutionState::resolveBufferBindlessSlot(
    const RgBufferAccessRecord& access, rhi::BindlessKind kind) {
    const rhi::BufferHandle physBuf = resolvedBuffers[access.bufferId];
    if (!physBuf.valid()) {
        failRecord(
            core::ErrorCategory::InvalidState,
            "RenderGraph buffer token has no resolved physical BufferHandle");
        return rhi::kBindlessDefaultSlot;
    }
    const auto& buf = graph->buffers[access.bufferId];
    auto slot = (kind == rhi::BindlessKind::UniformBuffer)
                    ? bindingCache->resolveUniformBuffer(*device, physBuf, 0u, buf.desc.size)
                    : bindingCache->resolveStorageBuffer(*device, physBuf, 0u, buf.desc.size);
    if (!slot) {
        failRecord(slot.error().category, slot.error().message);
        return rhi::kBindlessDefaultSlot;
    }
    return *slot;
}

rhi::BufferView RgExecutionState::resolveBufferView(const RgBufferAccessRecord& access) {
    const rhi::BufferHandle physBuf = resolvedBuffers[access.bufferId];
    if (!physBuf.valid()) {
        failRecord(
            core::ErrorCategory::InvalidState,
            "RenderGraph buffer token has no resolved physical BufferHandle");
        return {};
    }
    return rhi::BufferView{physBuf, 0u, graph->buffers[access.bufferId].desc.size};
}

std::uint64_t RgExecutionState::resolveBufferDeviceAddress(const RgBufferAccessRecord& access) {
    const rhi::BufferHandle physBuf = resolvedBuffers[access.bufferId];
    if (!physBuf.valid()) {
        failRecord(
            core::ErrorCategory::InvalidState,
            "RenderGraph buffer token has no resolved physical BufferHandle");
        return 0u;
    }
    return device->buffers().deviceAddress(physBuf);
}

BindingTraceEntry RgExecutionState::buildTextureTraceEntry(
    const RgTextureAccessRecord& access,
    rhi::BindlessKind kind,
    std::string_view fieldName,
    std::string_view resourceUsage,
    std::string_view debugAlias) const {
    BindingTraceEntry entry{};
    entry.fieldName = std::string(fieldName);
    if (!debugAlias.empty() && debugAlias != fieldName) {
        entry.debugAlias = std::string(debugAlias);
    }
    entry.resourceUsage = std::string(resourceUsage);
    entry.isTexture = true;
    entry.bindlessKind = kind;
    entry.rgResourceId = access.textureId;
    entry.rgVersion = access.isWrite ? access.outputVersion : access.inputVersion;
    entry.rgGraphGen = graph != nullptr ? graph->graphGen : 0u;
    entry.subresourceRange = access.range;
    if (graph == nullptr || device == nullptr || bindingCache == nullptr ||
        access.textureId >= graph->textures.size()) {
        return entry;
    }
    const auto& tex = graph->textures[access.textureId];
    entry.rgResourceName = std::string(tex.label);
    entry.textureFormat = tex.desc.format;
    entry.textureExtent = rhi::Extent2D{tex.desc.width, tex.desc.height};
    entry.textureMipLevels = tex.desc.mipLevels;
    if (entry.subresourceRange.levelCount == rhi::kRemainingMipLevels) {
        entry.subresourceRange.levelCount =
            tex.desc.mipLevels > entry.subresourceRange.baseMipLevel
                ? (tex.desc.mipLevels - entry.subresourceRange.baseMipLevel)
                : 0u;
    }
    if (entry.subresourceRange.layerCount == rhi::kRemainingArrayLayers) {
        entry.subresourceRange.layerCount =
            tex.desc.arrayLayers > entry.subresourceRange.baseArrayLayer
                ? (tex.desc.arrayLayers - entry.subresourceRange.baseArrayLayer)
                : 0u;
    }

    const rhi::ImageHandle physImg = resolvedImages[access.textureId];
    entry.physicalResourceRaw = physImg.raw;
    if (physImg.valid()) {
        auto view = resolveImageViewForRange(
            *device, physImg, tex.desc, access.range, false, access.viewTypeOverride);
        if (view) {
            entry.physicalViewRaw = view->raw;
            if (const auto info = bindingCache->findImageBindingInfo(*view, kind)) {
                entry.cpuHandleIndex = info->handle.index();
                entry.cpuHandleGeneration = info->handle.generation();
                entry.shaderIndex = info->shaderIndex;
                entry.bindlessKind = info->kind;
            }
        }
    }
    return entry;
}

BindingTraceEntry RgExecutionState::buildBufferTraceEntry(
    const RgBufferAccessRecord& access,
    rhi::BindlessKind kind,
    std::string_view fieldName,
    std::string_view resourceUsage,
    std::string_view debugAlias) const {
    BindingTraceEntry entry{};
    entry.fieldName = std::string(fieldName);
    if (!debugAlias.empty() && debugAlias != fieldName) {
        entry.debugAlias = std::string(debugAlias);
    }
    entry.resourceUsage = std::string(resourceUsage);
    entry.isBuffer = true;
    entry.bindlessKind = kind;
    entry.rgResourceId = access.bufferId;
    entry.rgVersion = access.isWrite ? access.outputVersion : access.inputVersion;
    entry.rgGraphGen = graph != nullptr ? graph->graphGen : 0u;
    if (graph == nullptr || device == nullptr || bindingCache == nullptr ||
        access.bufferId >= graph->buffers.size()) {
        return entry;
    }
    const auto& buf = graph->buffers[access.bufferId];
    entry.rgResourceName = std::string(buf.label);
    entry.bufferOffset = 0u;
    entry.bufferSize = buf.desc.size;
    const rhi::BufferHandle physBuf = resolvedBuffers[access.bufferId];
    entry.physicalResourceRaw = physBuf.raw;
    if (physBuf.valid()) {
        if (const auto info =
                bindingCache->findBufferBindingInfo(physBuf, 0u, buf.desc.size, kind)) {
            entry.cpuHandleIndex = info->handle.index();
            entry.cpuHandleGeneration = info->handle.generation();
            entry.shaderIndex = info->shaderIndex;
            entry.bindlessKind = info->kind;
        }
    }
    return entry;
}

BindingTraceEntry RgExecutionState::buildSamplerTraceEntry(
    std::uint32_t samplerSlot,
    std::string_view fieldName,
    std::string_view resourceUsage,
    std::string_view debugAlias) const {
    BindingTraceEntry entry{};
    entry.fieldName = std::string(fieldName);
    if (!debugAlias.empty() && debugAlias != fieldName) {
        entry.debugAlias = std::string(debugAlias);
    }
    entry.resourceUsage = std::string(resourceUsage);
    entry.isSampler = true;
    entry.bindlessKind = rhi::BindlessKind::Sampler;
    entry.shaderIndex = samplerSlot;
    if (device != nullptr) {
        if (const auto info =
                device->binding().findActiveBySlot(rhi::BindlessKind::Sampler, samplerSlot)) {
            entry.cpuHandleIndex = info->handle.index();
            entry.cpuHandleGeneration = info->handle.generation();
            entry.shaderIndex = info->shaderIndex;
        }
    }
    return entry;
}

} // namespace detail

// ============================================================================
// Narrow Record Contexts (Raster / Compute / Transfer)
// ============================================================================

void RasterContext::bindPipeline(rhi::PipelineHandle pipeline) {
    if (!m_exec->recordError.has_value()) {
        m_exec->cmd->bindPipeline(pipeline);
    }
}

void RasterContext::pushConstants(std::span<const std::byte> bytes, std::uint32_t offset) {
    if (!m_exec->recordError.has_value()) {
        m_exec->cmd->pushConstants(bytes, offset);
    }
}

void RasterContext::setViewport(const rhi::Viewport& viewport) {
    if (!m_exec->recordError.has_value()) {
        m_exec->cmd->setViewport(viewport);
    }
}

void RasterContext::setScissor(const rhi::Rect2D& scissor) {
    if (!m_exec->recordError.has_value()) {
        m_exec->cmd->setScissor(scissor);
    }
}

void RasterContext::setDepthBias(float constantFactor, float clamp, float slopeFactor) {
    if (!m_exec->recordError.has_value()) {
        m_exec->cmd->setDepthBias(constantFactor, clamp, slopeFactor);
    }
}

void RasterContext::bindVertexBuffer(
    std::uint32_t binding, RgVertexBuffer buffer, std::uint64_t offset) {
    if (!buffer.valid() || buffer.passId() != m_passIndex) {
        m_exec->failRecord(
            core::ErrorCategory::InvalidArguments,
            "RasterContext::bindVertexBuffer received a cross-pass or invalid RgVertexBuffer");
        return;
    }
    if (const auto* acc =
            m_exec->resolveBufferAccess(m_passIndex, buffer.accessIndex(), buffer.graphGen())) {
        m_exec->cmd->bindVertexBuffer(binding, m_exec->resolvedBuffers[acc->bufferId], offset);
    }
}

void RasterContext::bindIndexBuffer(
    RgIndexBuffer buffer, std::uint64_t offset, rhi::IndexType indexType) {
    if (!buffer.valid() || buffer.passId() != m_passIndex) {
        m_exec->failRecord(
            core::ErrorCategory::InvalidArguments,
            "RasterContext::bindIndexBuffer received a cross-pass or invalid RgIndexBuffer");
        return;
    }
    if (const auto* acc =
            m_exec->resolveBufferAccess(m_passIndex, buffer.accessIndex(), buffer.graphGen())) {
        m_exec->cmd->bindIndexBuffer(m_exec->resolvedBuffers[acc->bufferId], offset, indexType);
    }
}

void RasterContext::draw(
    std::uint32_t vertexCount,
    std::uint32_t instanceCount,
    std::uint32_t firstVertex,
    std::uint32_t firstInstance) {
    if (!m_exec->recordError.has_value()) {
        m_exec->cmd->draw(vertexCount, instanceCount, firstVertex, firstInstance);
    }
}

void RasterContext::drawIndexed(
    std::uint32_t indexCount,
    std::uint32_t instanceCount,
    std::uint32_t firstIndex,
    std::int32_t vertexOffset,
    std::uint32_t firstInstance) {
    if (!m_exec->recordError.has_value()) {
        m_exec->cmd->drawIndexed(
            indexCount, instanceCount, firstIndex, vertexOffset, firstInstance);
    }
}

void RasterContext::drawIndirect(
    RgIndirectBuffer buffer, std::uint64_t offset, std::uint32_t drawCount, std::uint32_t stride) {
    if (!buffer.valid() || buffer.passId() != m_passIndex) {
        m_exec->failRecord(
            core::ErrorCategory::InvalidArguments,
            "RasterContext::drawIndirect received a cross-pass or invalid RgIndirectBuffer");
        return;
    }
    if (const auto* acc =
            m_exec->resolveBufferAccess(m_passIndex, buffer.accessIndex(), buffer.graphGen())) {
        m_exec->cmd->drawIndirect(
            m_exec->resolvedBuffers[acc->bufferId], offset, drawCount, stride);
    }
}

void RasterContext::drawIndexedIndirect(
    RgIndirectBuffer buffer, std::uint64_t offset, std::uint32_t drawCount, std::uint32_t stride) {
    if (!buffer.valid() || buffer.passId() != m_passIndex) {
        m_exec->failRecord(
            core::ErrorCategory::InvalidArguments,
            "RasterContext::drawIndexedIndirect received a cross-pass or invalid RgIndirectBuffer");
        return;
    }
    if (const auto* acc =
            m_exec->resolveBufferAccess(m_passIndex, buffer.accessIndex(), buffer.graphGen())) {
        m_exec->cmd->drawIndexedIndirect(
            m_exec->resolvedBuffers[acc->bufferId], offset, drawCount, stride);
    }
}

void RasterContext::drawIndexedIndirectCount(
    RgIndirectBuffer buffer,
    std::uint64_t offset,
    RgIndirectBuffer countBuffer,
    std::uint64_t countOffset,
    std::uint32_t maxDrawCount,
    std::uint32_t stride) {
    if (!buffer.valid() || buffer.passId() != m_passIndex || !countBuffer.valid() ||
        countBuffer.passId() != m_passIndex) {
        m_exec->failRecord(
            core::ErrorCategory::InvalidArguments,
            "RasterContext::drawIndexedIndirectCount received a cross-pass or invalid token");
        return;
    }
    const auto* cmdAcc =
        m_exec->resolveBufferAccess(m_passIndex, buffer.accessIndex(), buffer.graphGen());
    const auto* cntAcc =
        m_exec->resolveBufferAccess(m_passIndex, countBuffer.accessIndex(), countBuffer.graphGen());
    if (cmdAcc != nullptr && cntAcc != nullptr) {
        m_exec->cmd->drawIndexedIndirectCount(
            m_exec->resolvedBuffers[cmdAcc->bufferId],
            offset,
            m_exec->resolvedBuffers[cntAcc->bufferId],
            countOffset,
            maxDrawCount,
            stride);
    }
}

std::uint32_t RasterContext::sampledSlot(RgSampledTexture token) {
    if (!token.valid() || token.passId() != m_passIndex) {
        m_exec->failRecord(
            core::ErrorCategory::InvalidArguments,
            "RasterContext::sampledSlot received a cross-pass or invalid RgSampledTexture");
        return rhi::kBindlessDefaultSlot;
    }
    const auto* acc =
        m_exec->resolveTextureAccess(m_passIndex, token.accessIndex(), token.graphGen());
    return acc != nullptr
               ? m_exec->resolveTextureBindlessSlot(*acc, rhi::BindlessKind::SampledImage)
               : rhi::kBindlessDefaultSlot;
}

std::uint32_t RasterContext::bufferSlot(RgBufferRead token) {
    if (!token.valid() || token.passId() != m_passIndex) {
        m_exec->failRecord(
            core::ErrorCategory::InvalidArguments,
            "RasterContext::bufferSlot received a cross-pass or invalid RgBufferRead");
        return rhi::kBindlessDefaultSlot;
    }
    const auto* acc =
        m_exec->resolveBufferAccess(m_passIndex, token.accessIndex(), token.graphGen());
    if (acc == nullptr) {
        return rhi::kBindlessDefaultSlot;
    }
    const auto kind = (acc->kind == detail::RgBufferAccessKind::UniformRead)
                          ? rhi::BindlessKind::UniformBuffer
                          : rhi::BindlessKind::StorageBuffer;
    return m_exec->resolveBufferBindlessSlot(*acc, kind);
}

rhi::BufferView RasterContext::bufferView(RgBufferRead token) {
    if (!token.valid() || token.passId() != m_passIndex) {
        m_exec->failRecord(
            core::ErrorCategory::InvalidArguments,
            "RasterContext::bufferView received a cross-pass or invalid RgBufferRead");
        return {};
    }
    const auto* acc =
        m_exec->resolveBufferAccess(m_passIndex, token.accessIndex(), token.graphGen());
    return acc != nullptr ? m_exec->resolveBufferView(*acc) : rhi::BufferView{};
}

std::uint64_t RasterContext::deviceAddress(RgBufferRead token) {
    if (!token.valid() || token.passId() != m_passIndex) {
        m_exec->failRecord(
            core::ErrorCategory::InvalidArguments,
            "RasterContext::deviceAddress received a cross-pass or invalid RgBufferRead");
        return 0u;
    }
    const auto* acc =
        m_exec->resolveBufferAccess(m_passIndex, token.accessIndex(), token.graphGen());
    return acc != nullptr ? m_exec->resolveBufferDeviceAddress(*acc) : 0u;
}

rhi::Rect2D RasterContext::renderArea() const noexcept {
    return m_renderArea;
}

rhi::Extent2D RasterContext::renderExtent() const noexcept {
    return m_renderArea.extent;
}

bool RasterContext::isBindingTraceActive() const noexcept {
    return m_exec != nullptr && m_exec->bindingTrace != nullptr &&
           detail::bindingTraceMatchesPass(m_exec->bindingTrace, passLabel());
}

std::string_view RasterContext::passLabel() const noexcept {
    if (m_exec == nullptr || m_exec->graph == nullptr ||
        m_passIndex >= m_exec->graph->passes.size()) {
        return {};
    }
    return m_exec->graph->passes[m_passIndex].label;
}

rhi::BindingBackend RasterContext::bindingBackend() const noexcept {
    return (m_exec != nullptr && m_exec->device != nullptr) ? m_exec->device->binding().backend()
                                                            : rhi::BindingBackend::DescriptorSet13;
}

BindingTraceEntry RasterContext::inspectSampledBinding(
    RgSampledTexture token,
    std::string_view fieldName,
    std::string_view resourceUsage,
    std::string_view debugAlias) const {
    if (m_exec == nullptr || !token.valid() || token.passId() != m_passIndex) {
        return {};
    }
    const auto* acc =
        m_exec->resolveTextureAccess(m_passIndex, token.accessIndex(), token.graphGen());
    return acc != nullptr
               ? m_exec->buildTextureTraceEntry(
                     *acc, rhi::BindlessKind::SampledImage, fieldName, resourceUsage, debugAlias)
               : BindingTraceEntry{};
}

BindingTraceEntry RasterContext::inspectBufferBinding(
    RgBufferRead token,
    std::string_view fieldName,
    std::string_view resourceUsage,
    std::string_view debugAlias) const {
    if (m_exec == nullptr || !token.valid() || token.passId() != m_passIndex) {
        return {};
    }
    const auto* acc =
        m_exec->resolveBufferAccess(m_passIndex, token.accessIndex(), token.graphGen());
    if (acc == nullptr) {
        return {};
    }
    const auto kind = (acc->kind == detail::RgBufferAccessKind::UniformRead)
                          ? rhi::BindlessKind::UniformBuffer
                          : rhi::BindlessKind::StorageBuffer;
    return m_exec->buildBufferTraceEntry(*acc, kind, fieldName, resourceUsage, debugAlias);
}

BindingTraceEntry RasterContext::inspectSamplerBinding(
    std::uint32_t samplerSlot,
    std::string_view fieldName,
    std::string_view resourceUsage,
    std::string_view debugAlias) const {
    return m_exec != nullptr
               ? m_exec->buildSamplerTraceEntry(samplerSlot, fieldName, resourceUsage, debugAlias)
               : BindingTraceEntry{};
}

void RasterContext::emitBindingTracePass(BindingTracePassSnapshot&& snapshot) {
    if (m_exec != nullptr && m_exec->bindingTrace != nullptr) {
        detail::bindingTraceRecordPass(m_exec->bindingTrace, std::move(snapshot));
    }
}

bool RasterContext::validateFrameArrayOwner(RgGraphIdentity owner) {
    if (m_exec == nullptr || m_exec->graph == nullptr) {
        return false;
    }
    if (!owner.valid() || owner.instanceId != m_exec->graph->instanceId ||
        owner.generation != m_exec->graph->graphGen) {
        m_exec->failRecord(
            core::ErrorCategory::InvalidArguments,
            "RasterContext::readArray received an uninitialized, stale, or cross-graph FrameArray");
        return false;
    }
    return true;
}

void ComputeContext::bindPipeline(rhi::PipelineHandle pipeline) {
    if (!m_exec->recordError.has_value()) {
        m_exec->cmd->bindPipeline(pipeline);
    }
}

void ComputeContext::pushConstants(std::span<const std::byte> bytes, std::uint32_t offset) {
    if (!m_exec->recordError.has_value()) {
        m_exec->cmd->pushConstants(bytes, offset);
    }
}

void ComputeContext::dispatch(
    std::uint32_t groupCountX, std::uint32_t groupCountY, std::uint32_t groupCountZ) {
    if (!m_exec->recordError.has_value()) {
        m_exec->cmd->dispatch(groupCountX, groupCountY, groupCountZ);
    }
}

void ComputeContext::dispatchThreads(
    std::uint32_t width,
    std::uint32_t height,
    std::uint32_t depth,
    std::uint32_t groupSizeX,
    std::uint32_t groupSizeY,
    std::uint32_t groupSizeZ) {
    if (m_exec->recordError.has_value()) {
        return;
    }
    if (groupSizeX == 0u || groupSizeY == 0u || groupSizeZ == 0u) {
        m_exec->failRecord(
            core::ErrorCategory::InvalidArguments,
            "ComputeContext::dispatchThreads requires positive workgroup dimensions");
        return;
    }
    if (width == 0u || height == 0u || depth == 0u) {
        return;
    }
    m_exec->cmd->dispatchThreads(width, height, depth, groupSizeX, groupSizeY, groupSizeZ);
}

void ComputeContext::dispatchIndirect(RgIndirectBuffer buffer, std::uint64_t offset) {
    if (!buffer.valid() || buffer.passId() != m_passIndex) {
        m_exec->failRecord(
            core::ErrorCategory::InvalidArguments,
            "ComputeContext::dispatchIndirect received a cross-pass or invalid RgIndirectBuffer");
        return;
    }
    if (const auto* acc =
            m_exec->resolveBufferAccess(m_passIndex, buffer.accessIndex(), buffer.graphGen())) {
        m_exec->cmd->dispatchIndirect(m_exec->resolvedBuffers[acc->bufferId], offset);
    }
}

std::uint32_t ComputeContext::sampledSlot(RgSampledTexture token) {
    if (!token.valid() || token.passId() != m_passIndex) {
        m_exec->failRecord(
            core::ErrorCategory::InvalidArguments,
            "ComputeContext::sampledSlot received a cross-pass or invalid RgSampledTexture");
        return rhi::kBindlessDefaultSlot;
    }
    const auto* acc =
        m_exec->resolveTextureAccess(m_passIndex, token.accessIndex(), token.graphGen());
    return acc != nullptr
               ? m_exec->resolveTextureBindlessSlot(*acc, rhi::BindlessKind::SampledImage)
               : rhi::kBindlessDefaultSlot;
}

std::uint32_t ComputeContext::storageSlot(RgStorageTexture token) {
    if (!token.valid() || token.passId() != m_passIndex) {
        m_exec->failRecord(
            core::ErrorCategory::InvalidArguments,
            "ComputeContext::storageSlot received a cross-pass or invalid RgStorageTexture");
        return rhi::kBindlessDefaultSlot;
    }
    const auto* acc =
        m_exec->resolveTextureAccess(m_passIndex, token.accessIndex(), token.graphGen());
    return acc != nullptr
               ? m_exec->resolveTextureBindlessSlot(*acc, rhi::BindlessKind::StorageImage)
               : rhi::kBindlessDefaultSlot;
}

std::uint32_t ComputeContext::bufferSlot(RgBufferRead token) {
    if (!token.valid() || token.passId() != m_passIndex) {
        m_exec->failRecord(
            core::ErrorCategory::InvalidArguments,
            "ComputeContext::bufferSlot(read) received a cross-pass or invalid RgBufferRead");
        return rhi::kBindlessDefaultSlot;
    }
    const auto* acc =
        m_exec->resolveBufferAccess(m_passIndex, token.accessIndex(), token.graphGen());
    if (acc == nullptr) {
        return rhi::kBindlessDefaultSlot;
    }
    const auto kind = (acc->kind == detail::RgBufferAccessKind::UniformRead)
                          ? rhi::BindlessKind::UniformBuffer
                          : rhi::BindlessKind::StorageBuffer;
    return m_exec->resolveBufferBindlessSlot(*acc, kind);
}

std::uint32_t ComputeContext::bufferSlot(RgBufferWrite token) {
    if (!token.valid() || token.passId() != m_passIndex) {
        m_exec->failRecord(
            core::ErrorCategory::InvalidArguments,
            "ComputeContext::bufferSlot(write) received a cross-pass or invalid RgBufferWrite");
        return rhi::kBindlessDefaultSlot;
    }
    const auto* acc =
        m_exec->resolveBufferAccess(m_passIndex, token.accessIndex(), token.graphGen());
    return acc != nullptr
               ? m_exec->resolveBufferBindlessSlot(*acc, rhi::BindlessKind::StorageBuffer)
               : rhi::kBindlessDefaultSlot;
}

rhi::BufferView ComputeContext::bufferView(RgBufferRead token) {
    if (!token.valid() || token.passId() != m_passIndex) {
        m_exec->failRecord(
            core::ErrorCategory::InvalidArguments,
            "ComputeContext::bufferView(read) received a cross-pass or invalid RgBufferRead");
        return {};
    }
    const auto* acc =
        m_exec->resolveBufferAccess(m_passIndex, token.accessIndex(), token.graphGen());
    return acc != nullptr ? m_exec->resolveBufferView(*acc) : rhi::BufferView{};
}

rhi::BufferView ComputeContext::bufferView(RgBufferWrite token) {
    if (!token.valid() || token.passId() != m_passIndex) {
        m_exec->failRecord(
            core::ErrorCategory::InvalidArguments,
            "ComputeContext::bufferView(write) received a cross-pass or invalid RgBufferWrite");
        return {};
    }
    const auto* acc =
        m_exec->resolveBufferAccess(m_passIndex, token.accessIndex(), token.graphGen());
    return acc != nullptr ? m_exec->resolveBufferView(*acc) : rhi::BufferView{};
}

std::uint64_t ComputeContext::deviceAddress(RgBufferRead token) {
    if (!token.valid() || token.passId() != m_passIndex) {
        m_exec->failRecord(
            core::ErrorCategory::InvalidArguments,
            "ComputeContext::deviceAddress(read) received a cross-pass or invalid RgBufferRead");
        return 0u;
    }
    const auto* acc =
        m_exec->resolveBufferAccess(m_passIndex, token.accessIndex(), token.graphGen());
    return acc != nullptr ? m_exec->resolveBufferDeviceAddress(*acc) : 0u;
}

std::uint64_t ComputeContext::deviceAddress(RgBufferWrite token) {
    if (!token.valid() || token.passId() != m_passIndex) {
        m_exec->failRecord(
            core::ErrorCategory::InvalidArguments,
            "ComputeContext::deviceAddress(write) received a cross-pass or invalid RgBufferWrite");
        return 0u;
    }
    const auto* acc =
        m_exec->resolveBufferAccess(m_passIndex, token.accessIndex(), token.graphGen());
    return acc != nullptr ? m_exec->resolveBufferDeviceAddress(*acc) : 0u;
}

bool ComputeContext::validateFrameArrayOwner(RgGraphIdentity owner) {
    if (m_exec == nullptr || m_exec->graph == nullptr) {
        return false;
    }
    if (!owner.valid() || owner.instanceId != m_exec->graph->instanceId ||
        owner.generation != m_exec->graph->graphGen) {
        m_exec->failRecord(
            core::ErrorCategory::InvalidArguments,
            "ComputeContext::readArray received an uninitialized, stale, or cross-graph "
            "FrameArray");
        return false;
    }
    return true;
}

bool ComputeContext::isBindingTraceActive() const noexcept {
    return m_exec != nullptr && m_exec->bindingTrace != nullptr &&
           detail::bindingTraceMatchesPass(m_exec->bindingTrace, passLabel());
}

std::string_view ComputeContext::passLabel() const noexcept {
    if (m_exec == nullptr || m_exec->graph == nullptr ||
        m_passIndex >= m_exec->graph->passes.size()) {
        return {};
    }
    return m_exec->graph->passes[m_passIndex].label;
}

rhi::BindingBackend ComputeContext::bindingBackend() const noexcept {
    return (m_exec != nullptr && m_exec->device != nullptr) ? m_exec->device->binding().backend()
                                                            : rhi::BindingBackend::DescriptorSet13;
}

BindingTraceEntry ComputeContext::inspectSampledBinding(
    RgSampledTexture token,
    std::string_view fieldName,
    std::string_view resourceUsage,
    std::string_view debugAlias) const {
    if (m_exec == nullptr || !token.valid() || token.passId() != m_passIndex) {
        return {};
    }
    const auto* acc =
        m_exec->resolveTextureAccess(m_passIndex, token.accessIndex(), token.graphGen());
    return acc != nullptr
               ? m_exec->buildTextureTraceEntry(
                     *acc, rhi::BindlessKind::SampledImage, fieldName, resourceUsage, debugAlias)
               : BindingTraceEntry{};
}

BindingTraceEntry ComputeContext::inspectStorageBinding(
    RgStorageTexture token,
    std::string_view fieldName,
    std::string_view resourceUsage,
    std::string_view debugAlias) const {
    if (m_exec == nullptr || !token.valid() || token.passId() != m_passIndex) {
        return {};
    }
    const auto* acc =
        m_exec->resolveTextureAccess(m_passIndex, token.accessIndex(), token.graphGen());
    return acc != nullptr
               ? m_exec->buildTextureTraceEntry(
                     *acc, rhi::BindlessKind::StorageImage, fieldName, resourceUsage, debugAlias)
               : BindingTraceEntry{};
}

BindingTraceEntry ComputeContext::inspectBufferBinding(
    RgBufferRead token,
    std::string_view fieldName,
    std::string_view resourceUsage,
    std::string_view debugAlias) const {
    if (m_exec == nullptr || !token.valid() || token.passId() != m_passIndex) {
        return {};
    }
    const auto* acc =
        m_exec->resolveBufferAccess(m_passIndex, token.accessIndex(), token.graphGen());
    if (acc == nullptr) {
        return {};
    }
    const auto kind = (acc->kind == detail::RgBufferAccessKind::UniformRead)
                          ? rhi::BindlessKind::UniformBuffer
                          : rhi::BindlessKind::StorageBuffer;
    return m_exec->buildBufferTraceEntry(*acc, kind, fieldName, resourceUsage, debugAlias);
}

BindingTraceEntry ComputeContext::inspectBufferWriteBinding(
    RgBufferWrite token,
    std::string_view fieldName,
    std::string_view resourceUsage,
    std::string_view debugAlias) const {
    if (m_exec == nullptr || !token.valid() || token.passId() != m_passIndex) {
        return {};
    }
    const auto* acc =
        m_exec->resolveBufferAccess(m_passIndex, token.accessIndex(), token.graphGen());
    return acc != nullptr
               ? m_exec->buildBufferTraceEntry(
                     *acc, rhi::BindlessKind::StorageBuffer, fieldName, resourceUsage, debugAlias)
               : BindingTraceEntry{};
}

BindingTraceEntry ComputeContext::inspectSamplerBinding(
    std::uint32_t samplerSlot,
    std::string_view fieldName,
    std::string_view resourceUsage,
    std::string_view debugAlias) const {
    return m_exec != nullptr
               ? m_exec->buildSamplerTraceEntry(samplerSlot, fieldName, resourceUsage, debugAlias)
               : BindingTraceEntry{};
}

void ComputeContext::emitBindingTracePass(BindingTracePassSnapshot&& snapshot) {
    if (m_exec != nullptr && m_exec->bindingTrace != nullptr) {
        detail::bindingTraceRecordPass(m_exec->bindingTrace, std::move(snapshot));
    }
}

void TransferContext::copyBuffer(
    RgTransferBuffer src, RgTransferBuffer dst, std::span<const rhi::BufferCopyRegion> regions) {
    if (!src.valid() || src.passId() != m_passIndex || !dst.valid() ||
        dst.passId() != m_passIndex) {
        m_exec->failRecord(
            core::ErrorCategory::InvalidArguments,
            "TransferContext::copyBuffer received a cross-pass or invalid token");
        return;
    }
    const auto* srcAcc =
        m_exec->resolveBufferAccess(m_passIndex, src.accessIndex(), src.graphGen());
    const auto* dstAcc =
        m_exec->resolveBufferAccess(m_passIndex, dst.accessIndex(), dst.graphGen());
    if (srcAcc != nullptr && dstAcc != nullptr) {
        m_exec->cmd->copyBuffer(
            m_exec->resolvedBuffers[srcAcc->bufferId],
            m_exec->resolvedBuffers[dstAcc->bufferId],
            regions);
    }
}

void TransferContext::copyBufferToImage(
    RgTransferBuffer src,
    RgTransferTexture dst,
    std::span<const rhi::BufferImageCopyRegion> regions) {
    if (!src.valid() || src.passId() != m_passIndex || !dst.valid() ||
        dst.passId() != m_passIndex) {
        m_exec->failRecord(
            core::ErrorCategory::InvalidArguments,
            "TransferContext::copyBufferToImage received a cross-pass or invalid token");
        return;
    }
    const auto* srcAcc =
        m_exec->resolveBufferAccess(m_passIndex, src.accessIndex(), src.graphGen());
    const auto* dstAcc =
        m_exec->resolveTextureAccess(m_passIndex, dst.accessIndex(), dst.graphGen());
    if (srcAcc != nullptr && dstAcc != nullptr) {
        m_exec->cmd->copyBufferToImage(
            m_exec->resolvedBuffers[srcAcc->bufferId],
            m_exec->resolvedImages[dstAcc->textureId],
            rhi::ImageLayout::TransferDst,
            regions);
    }
}

void TransferContext::copyImageToBuffer(
    RgTransferTexture src,
    RgTransferBuffer dst,
    std::span<const rhi::BufferImageCopyRegion> regions) {
    if (!src.valid() || src.passId() != m_passIndex || !dst.valid() ||
        dst.passId() != m_passIndex) {
        m_exec->failRecord(
            core::ErrorCategory::InvalidArguments,
            "TransferContext::copyImageToBuffer received a cross-pass or invalid token");
        return;
    }
    const auto* srcAcc =
        m_exec->resolveTextureAccess(m_passIndex, src.accessIndex(), src.graphGen());
    const auto* dstAcc =
        m_exec->resolveBufferAccess(m_passIndex, dst.accessIndex(), dst.graphGen());
    if (srcAcc != nullptr && dstAcc != nullptr) {
        m_exec->cmd->copyImageToBuffer(
            m_exec->resolvedImages[srcAcc->textureId],
            rhi::ImageLayout::TransferSrc,
            m_exec->resolvedBuffers[dstAcc->bufferId],
            regions);
    }
}

void TransferContext::copyImage(
    RgTransferTexture src, RgTransferTexture dst, std::span<const rhi::ImageCopyRegion> regions) {
    if (!src.valid() || src.passId() != m_passIndex || !dst.valid() ||
        dst.passId() != m_passIndex) {
        m_exec->failRecord(
            core::ErrorCategory::InvalidArguments,
            "TransferContext::copyImage received a cross-pass or invalid token");
        return;
    }
    const auto* srcAcc =
        m_exec->resolveTextureAccess(m_passIndex, src.accessIndex(), src.graphGen());
    const auto* dstAcc =
        m_exec->resolveTextureAccess(m_passIndex, dst.accessIndex(), dst.graphGen());
    if (srcAcc != nullptr && dstAcc != nullptr) {
        m_exec->cmd->copyImage(
            m_exec->resolvedImages[srcAcc->textureId],
            rhi::ImageLayout::TransferSrc,
            m_exec->resolvedImages[dstAcc->textureId],
            rhi::ImageLayout::TransferDst,
            regions);
    }
}

void TransferContext::blitImage(
    RgTransferTexture src,
    RgTransferTexture dst,
    std::span<const rhi::ImageBlitRegion> regions,
    rhi::Filter filter) {
    if (!src.valid() || src.passId() != m_passIndex || !dst.valid() ||
        dst.passId() != m_passIndex) {
        m_exec->failRecord(
            core::ErrorCategory::InvalidArguments,
            "TransferContext::blitImage received a cross-pass or invalid token");
        return;
    }
    const auto* srcAcc =
        m_exec->resolveTextureAccess(m_passIndex, src.accessIndex(), src.graphGen());
    const auto* dstAcc =
        m_exec->resolveTextureAccess(m_passIndex, dst.accessIndex(), dst.graphGen());
    if (srcAcc != nullptr && dstAcc != nullptr) {
        m_exec->cmd->blitImage(
            m_exec->resolvedImages[srcAcc->textureId],
            rhi::ImageLayout::TransferSrc,
            m_exec->resolvedImages[dstAcc->textureId],
            rhi::ImageLayout::TransferDst,
            regions,
            filter);
    }
}

void TransferContext::fillBuffer(
    RgTransferBuffer dst, std::uint64_t offset, std::uint64_t size, std::uint32_t data) {
    if (!dst.valid() || dst.passId() != m_passIndex) {
        m_exec->failRecord(
            core::ErrorCategory::InvalidArguments,
            "TransferContext::fillBuffer received a cross-pass or invalid token");
        return;
    }
    if (const auto* dstAcc =
            m_exec->resolveBufferAccess(m_passIndex, dst.accessIndex(), dst.graphGen())) {
        m_exec->cmd->fillBuffer(m_exec->resolvedBuffers[dstAcc->bufferId], offset, size, data);
    }
}

void TransferContext::clearColorImage(
    RgTransferTexture dst, const rhi::ClearColorValue& color, const rhi::SubresourceRange& range) {
    if (!dst.valid() || dst.passId() != m_passIndex) {
        m_exec->failRecord(
            core::ErrorCategory::InvalidArguments,
            "TransferContext::clearColorImage received a cross-pass or invalid token");
        return;
    }
    if (const auto* dstAcc =
            m_exec->resolveTextureAccess(m_passIndex, dst.accessIndex(), dst.graphGen())) {
        m_exec->cmd->clearColorImage(
            m_exec->resolvedImages[dstAcc->textureId], rhi::ImageLayout::TransferDst, color, range);
    }
}

rhi::Extent3D TransferContext::textureExtent(RgTransferTexture token) {
    if (!token.valid() || token.passId() != m_passIndex) {
        m_exec->failRecord(
            core::ErrorCategory::InvalidArguments,
            "TransferContext::textureExtent received a cross-pass or invalid token");
        return {};
    }
    const auto* acc =
        m_exec->resolveTextureAccess(m_passIndex, token.accessIndex(), token.graphGen());
    if (acc == nullptr) {
        return {};
    }
    const auto& d = m_exec->graph->textures[acc->textureId].desc;
    return rhi::Extent3D{d.width, d.height, d.depth};
}

std::uint64_t TransferContext::bufferSize(RgTransferBuffer token) {
    if (!token.valid() || token.passId() != m_passIndex) {
        m_exec->failRecord(
            core::ErrorCategory::InvalidArguments,
            "TransferContext::bufferSize received a cross-pass or invalid token");
        return 0u;
    }
    const auto* acc =
        m_exec->resolveBufferAccess(m_passIndex, token.accessIndex(), token.graphGen());
    return acc != nullptr ? m_exec->graph->buffers[acc->bufferId].desc.size : 0u;
}

// ============================================================================
// RenderGraph::execute() & executeAndSubmit()
// ============================================================================

std::expected<RgExecutionReceipt, core::Error> RenderGraph::execute(
    rhi::Device& device, rhi::CommandContext& cmd, TransientBindingCache& bindingCache) {
    auto& st = *m_state;
    if (!st.compiled) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "RenderGraph::execute called before a successful RenderGraph::compile()"});
    }
    if (!cmd.isRecording()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Output,
                "RenderGraph::execute requires an actively recording rhi::CommandContext"});
    }

    std::uint64_t traceCaptureToken = 0u;
    std::shared_ptr<detail::BindingTraceState> activeTrace{};
    if (st.hasBindingTrace) [[unlikely]] {
        if (auto locked = st.bindingTrace.lock()) {
            traceCaptureToken = detail::bindingTraceBegin(locked, device.binding().backend());
            if (traceCaptureToken != 0u) {
                activeTrace = std::move(locked);
            }
        }
    }

    std::pmr::memory_resource* mr = &*st.arenaResource;
    detail::RgExecutionState exec{
        &st,
        &device,
        &cmd,
        &bindingCache,
        activeTrace,
        std::pmr::vector<rhi::ImageHandle>(st.textures.size(), rhi::ImageHandle{}, mr),
        std::pmr::vector<rhi::BufferHandle>(st.buffers.size(), rhi::BufferHandle{}, mr),
        std::pmr::vector<rhi::ImageLayout>(mr),
        std::nullopt};

    for (std::size_t t = 0u; t < st.textures.size(); ++t) {
        if (st.textures[t].imported) {
            exec.resolvedImages[t] = st.textures[t].physicalImage;
        }
    }
    for (std::size_t b = 0u; b < st.buffers.size(); ++b) {
        if (st.buffers[b].imported) {
            exec.resolvedBuffers[b] = st.buffers[b].physicalBuffer;
        }
    }

    // Released images retain their virtual owner so each inherited mip/layer frontier
    // can be consumed independently. Buffer synchronization remains whole-resource.
    struct ReleasedPhysImg {
        rhi::ImageHandle handle{};
        std::uint16_t owner = kInvalidRgResourceId;
    };
    struct ReleasedPhysBuf {
        rhi::BufferHandle handle{};
        RgReuseSourceScope last{};
    };
    std::pmr::vector<ReleasedPhysImg> releasedPhysImgs(mr);
    std::pmr::vector<ReleasedPhysBuf> releasedPhysBufs(mr);
    // Pending predecessor scopes are consumed at the first barrier of EACH subresource,
    // including first touches in later passes. Unused subresources survive an ownership chain.
    std::pmr::vector<RgReuseSourceScope> pendingImageSources(
        st.reuseSubresourceScopes.size(), RgReuseSourceScope{}, mr);
    std::pmr::vector<RgReuseSourceScope> physicalImageSources(
        st.reuseSubresourceScopes.begin(), st.reuseSubresourceScopes.end(), mr);

    RgExecutionReceipt receipt;
    receipt.m_device = &device;
    receipt.m_queueRole = cmd.queueType();
    if (traceCaptureToken != 0u) {
        receipt.m_bindingTrace = activeTrace;
        receipt.m_traceCaptureToken = traceCaptureToken;
    }
    std::pmr::vector<rhi::ImageBarrier> imgBarriers(mr);
    std::pmr::vector<rhi::BufferBarrier> bufBarriers(mr);
    imgBarriers.reserve(16u);
    bufBarriers.reserve(8u);

    auto abortAndFail = [&](core::Error err) -> std::expected<RgExecutionReceipt, core::Error> {
        receipt.abort(device);
        return std::unexpected(std::move(err));
    };

    for (std::uint32_t aliveIdx = 0u;
         aliveIdx < static_cast<std::uint32_t>(st.alivePassOrder.size());
         ++aliveIdx) {
        const std::uint16_t p = st.alivePassOrder[aliveIdx];
        const auto& pass = st.passes[p];

        // 1. Acquire transient textures & buffers whose lifetime begins at this pass.
        std::pmr::vector<std::pair<std::uint16_t, RgReuseSourceScope>> reusedBufs(mr);

        for (std::uint16_t t = 0u; t < static_cast<std::uint16_t>(st.textures.size()); ++t) {
            const auto& tex = st.textures[t];
            if (tex.imported || !tex.lifetime.alive || tex.lifetime.firstAlivePass != aliveIdx) {
                continue;
            }
            rhi::TransientImageRequest req{};
            req.desc.type = tex.desc.type;
            req.desc.format = tex.desc.format;
            req.desc.width = tex.desc.width;
            req.desc.height = tex.desc.height;
            req.desc.depth = tex.desc.depth;
            req.desc.mipLevels = tex.desc.mipLevels;
            req.desc.arrayLayers = tex.desc.arrayLayers;
            req.desc.samples = tex.desc.samples;
            req.desc.usage = tex.inferredUsage;
            req.desc.debugName = tex.label;
            req.allowSameFrameReuse = tex.desc.allowSameFrameReuse;

            auto acquired = device.transientImages().acquire(req);
            if (!acquired) {
                return abortAndFail(std::move(acquired.error()));
            }
            exec.resolvedImages[t] = *acquired;
            pushUniqueImage(receipt.m_uniqueImages, *acquired);

            for (auto it = releasedPhysImgs.begin(); it != releasedPhysImgs.end(); ++it) {
                if (it->handle == *acquired) {
                    const auto& previous = st.textures[it->owner];
                    for (std::uint32_t sub = 0; sub < tex.subresourceCount; ++sub) {
                        const auto inherited =
                            physicalImageSources[previous.initialStateOffset + sub];
                        const auto index = tex.initialStateOffset + sub;
                        pendingImageSources[index] = inherited;
                        if (physicalImageSources[index].stage == rhi::PipelineStage::None) {
                            physicalImageSources[index] = inherited;
                        }
                    }
                    releasedPhysImgs.erase(it);
                    break;
                }
            }
        }

        for (std::uint16_t b = 0u; b < static_cast<std::uint16_t>(st.buffers.size()); ++b) {
            const auto& buf = st.buffers[b];
            if (buf.imported || !buf.lifetime.alive || buf.lifetime.firstAlivePass != aliveIdx) {
                continue;
            }
            rhi::TransientBufferRequest req{};
            req.desc.size = buf.desc.size;
            req.desc.usage = buf.inferredUsage;
            req.desc.memory = buf.desc.memory;
            req.desc.debugName = buf.label;
            req.allowSameFrameReuse = buf.desc.allowSameFrameReuse;

            auto acquired = device.transientBuffers().acquire(req);
            if (!acquired) {
                return abortAndFail(std::move(acquired.error()));
            }
            exec.resolvedBuffers[b] = *acquired;
            pushUniqueBuffer(receipt.m_uniqueBuffers, *acquired);

            for (auto it = releasedPhysBufs.begin(); it != releasedPhysBufs.end(); ++it) {
                if (it->handle == *acquired) {
                    reusedBufs.emplace_back(b, it->last);
                    releasedPhysBufs.erase(it);
                    break;
                }
            }
        }

        // 2. Emit coalesced Sync2 barriers (patching physical handles & same-frame reuse sync).
        imgBarriers.clear();
        bufBarriers.clear();
        for (std::uint32_t i = 0u; i < pass.beforeImageBarrierCount; ++i) {
            const auto& cb = st.passImageBarriers[pass.beforeImageBarrierBegin + i];
            rhi::ImageBarrier ib{};
            ib.image = exec.resolvedImages[cb.textureId];
            ib.range = cb.range;
            ib.oldLayout = cb.oldLayout;
            ib.newLayout = cb.newLayout;
            ib.srcStage = cb.srcStage;
            ib.srcAccess = cb.srcAccess;
            ib.dstStage = cb.dstStage;
            ib.dstAccess = cb.dstAccess;

            const auto& texture = st.textures[cb.textureId];
            for (std::uint32_t mip = cb.range.baseMipLevel;
                 mip < cb.range.baseMipLevel + cb.range.levelCount;
                 ++mip) {
                for (std::uint32_t layer = cb.range.baseArrayLayer;
                     layer < cb.range.baseArrayLayer + cb.range.layerCount;
                     ++layer) {
                    auto& source = pendingImageSources
                        [texture.initialStateOffset + mip * texture.desc.arrayLayers + layer];
                    if (source.stage != rhi::PipelineStage::None) {
                        ib.srcStage = ib.srcStage == rhi::PipelineStage::TopOfPipe
                                          ? source.stage
                                          : ib.srcStage | source.stage;
                        ib.srcAccess |= source.access;
                        source = {};
                    }
                }
            }
            imgBarriers.push_back(ib);
        }

        for (std::uint32_t i = 0u; i < pass.beforeBufferBarrierCount; ++i) {
            const auto& cb = st.passBufferBarriers[pass.beforeBufferBarrierBegin + i];
            rhi::BufferBarrier bb{};
            bb.buffer = exec.resolvedBuffers[cb.bufferId];
            bb.offset = cb.offset;
            bb.size = cb.size;
            bb.srcStage = cb.srcStage;
            bb.srcAccess = cb.srcAccess;
            bb.dstStage = cb.dstStage;
            bb.dstAccess = cb.dstAccess;
            bufBarriers.push_back(bb);
        }

        // Merge the physical predecessor even if a virtual buffer barrier already exists.
        // Otherwise inject the missing first-access alias barrier.
        for (const auto& [reusedBufId, prevPhys] : reusedBufs) {
            bool alreadyCovered = false;
            for (auto& barrier : bufBarriers) {
                if (barrier.buffer == exec.resolvedBuffers[reusedBufId]) {
                    alreadyCovered = true;
                    if (prevPhys.stage != rhi::PipelineStage::None) {
                        barrier.srcStage = barrier.srcStage == rhi::PipelineStage::TopOfPipe
                                               ? prevPhys.stage
                                               : barrier.srcStage | prevPhys.stage;
                    }
                    barrier.srcAccess |= prevPhys.access;
                }
            }
            if (!alreadyCovered && (prevPhys.stage != rhi::PipelineStage::None ||
                                    prevPhys.access != rhi::AccessFlags::None)) {
                rhi::PipelineStage dstStage = rhi::PipelineStage::AllCommands;
                rhi::AccessFlags dstAccess =
                    rhi::AccessFlags::MemoryRead | rhi::AccessFlags::MemoryWrite;
                for (std::uint32_t i = 0u; i < pass.bufferAccessCount; ++i) {
                    const auto& acc = st.bufferAccesses[pass.bufferAccessBegin + i];
                    if (acc.bufferId == reusedBufId) {
                        const auto sync = detail::bufferAccessSync(acc.kind, acc.stages);
                        dstStage = sync.stage;
                        dstAccess = sync.access;
                        break;
                    }
                }
                bufBarriers.push_back(
                    rhi::BufferBarrier{
                        exec.resolvedBuffers[reusedBufId],
                        0u,
                        rhi::kWholeSize,
                        prevPhys.stage != rhi::PipelineStage::None ? prevPhys.stage
                                                                   : rhi::PipelineStage::TopOfPipe,
                        prevPhys.access,
                        dstStage,
                        dstAccess});
            }
        }

        if (!bufBarriers.empty() || !imgBarriers.empty()) {
            cmd.barrier(bufBarriers, imgBarriers);
        }

        // 3. Record pass wrapped in automatic DebugLabel + GpuPass (+ ScopedRendering for Raster).
        {
            const std::string_view labelName =
                pass.label.empty() ? std::string_view{"RgPass"} : pass.label;
            rhi::ScopedDebugLabel dbg(cmd, labelName, pass.debugColor);
            rhi::ScopedGpuPass gpuPass(cmd, pass.name, labelName);

            if (pass.type == RgPassType::Raster) {
                std::array<rhi::ColorAttachmentInfo, kMaxRgColorAttachments> colorSlots{};
                std::array<bool, kMaxRgColorAttachments> slotUsed{};
                std::uint32_t maxSlotPlusOne = 0u;
                std::optional<rhi::DepthAttachmentInfo> depthAtt;
                rhi::Rect2D area{};
                bool hasAutoArea = false;

                for (std::uint32_t i = 0u; i < pass.textureAccessCount; ++i) {
                    const auto& acc = st.textureAccesses[pass.textureAccessBegin + i];
                    if (acc.attachmentSlot == 0xFFu) {
                        continue;
                    }
                    const auto& tex = st.textures[acc.textureId];
                    auto view = resolveImageViewForRange(
                        device, exec.resolvedImages[acc.textureId], tex.desc, acc.range, true);
                    if (!view) {
                        return abortAndFail(std::move(view.error()));
                    }
                    if (!hasAutoArea) {
                        area = rhi::Rect2D{
                            {0, 0},
                            {(std::max)(1u, tex.desc.width >> acc.range.baseMipLevel),
                             (std::max)(1u, tex.desc.height >> acc.range.baseMipLevel)}};
                        hasAutoArea = true;
                    }
                    if (acc.attachmentSlot < kMaxRgColorAttachments) {
                        colorSlots[acc.attachmentSlot] = rhi::ColorAttachmentInfo{
                            *view,
                            rhi::ImageLayout::ColorAttachment,
                            acc.loadOp,
                            acc.storeOp,
                            acc.clearColor};
                        slotUsed[acc.attachmentSlot] = true;
                        maxSlotPlusOne =
                            (std::max)(maxSlotPlusOne,
                                       static_cast<std::uint32_t>(acc.attachmentSlot) + 1u);
                    } else if (acc.attachmentSlot == 0xFEu) {
                        const rhi::ImageLayout depthLayout =
                            (acc.kind == detail::RgTextureAccessKind::DepthAttachmentReadOnly)
                                ? rhi::ImageLayout::DepthStencilReadOnly
                                : rhi::ImageLayout::DepthStencilAttachment;
                        depthAtt = rhi::DepthAttachmentInfo{
                            *view, depthLayout, acc.loadOp, acc.storeOp, acc.clearDepth};
                    }
                }

                if (pass.customRenderArea.has_value()) {
                    area = *pass.customRenderArea;
                }

                std::array<rhi::ColorAttachmentInfo, kMaxRgColorAttachments> packedColors{};
                std::uint32_t colorCount = 0u;
                for (std::uint32_t s = 0u; s < maxSlotPlusOne; ++s) {
                    if (slotUsed[s]) {
                        packedColors[colorCount++] = colorSlots[s];
                    }
                }

                const bool openRendering = (colorCount > 0u) || depthAtt.has_value();
                RasterContext rctx(exec, p, area);
                if (openRendering) {
                    rhi::RenderingInfo ri{};
                    ri.renderArea = area;
                    ri.layerCount = 1u;
                    ri.colorAttachments =
                        std::span<const rhi::ColorAttachmentInfo>(packedColors.data(), colorCount);
                    ri.depthAttachment = depthAtt;
                    rhi::ScopedRendering rendering(cmd, ri);
                    cmd.setViewport(
                        rhi::Viewport{
                            static_cast<float>(area.offset.x),
                            static_cast<float>(area.offset.y),
                            static_cast<float>(area.extent.width),
                            static_cast<float>(area.extent.height),
                            0.0F,
                            1.0F});
                    cmd.setScissor(area);
                    pass.invokeFn(pass.fnStorage, &rctx, pass.passData);
                } else {
                    pass.invokeFn(pass.fnStorage, &rctx, pass.passData);
                }
            } else if (pass.type == RgPassType::Compute) {
                ComputeContext cctx(exec, p);
                pass.invokeFn(pass.fnStorage, &cctx, pass.passData);
            } else {
                TransferContext tctx(exec, p);
                pass.invokeFn(pass.fnStorage, &tctx, pass.passData);
            }
        }

        if (exec.recordError.has_value()) {
            return abortAndFail(std::move(*exec.recordError));
        }

        // 4. Release transient resources whose lifetime ends at this pass to permit same-frame
        // reuse.
        for (std::uint16_t t = 0u; t < static_cast<std::uint16_t>(st.textures.size()); ++t) {
            const auto& tex = st.textures[t];
            if (!tex.imported && tex.lifetime.alive && tex.lifetime.lastAlivePass == aliveIdx &&
                tex.desc.allowSameFrameReuse && exec.resolvedImages[t].valid()) {
                device.transientImages().release(exec.resolvedImages[t], rhi::SyncPoint{});
                releasedPhysImgs.push_back(ReleasedPhysImg{exec.resolvedImages[t], t});
            }
        }
        for (std::uint16_t b = 0u; b < static_cast<std::uint16_t>(st.buffers.size()); ++b) {
            const auto& buf = st.buffers[b];
            if (!buf.imported && buf.lifetime.alive && buf.lifetime.lastAlivePass == aliveIdx &&
                buf.desc.allowSameFrameReuse && exec.resolvedBuffers[b].valid()) {
                device.transientBuffers().release(exec.resolvedBuffers[b], rhi::SyncPoint{});
                releasedPhysBufs.push_back(
                    ReleasedPhysBuf{exec.resolvedBuffers[b], buf.reuseSource});
            }
        }
    }

    // 5. Emit epilogue barriers for exported external resources.
    imgBarriers.clear();
    bufBarriers.clear();
    for (const auto& cb : st.epilogueImageBarriers) {
        imgBarriers.push_back(
            rhi::ImageBarrier{
                exec.resolvedImages[cb.textureId],
                cb.range,
                cb.oldLayout,
                cb.newLayout,
                cb.srcStage,
                cb.srcAccess,
                cb.dstStage,
                cb.dstAccess});
    }
    for (const auto& cb : st.epilogueBufferBarriers) {
        bufBarriers.push_back(
            rhi::BufferBarrier{
                exec.resolvedBuffers[cb.bufferId],
                cb.offset,
                cb.size,
                cb.srcStage,
                cb.srcAccess,
                cb.dstStage,
                cb.dstAccess});
    }
    if (!bufBarriers.empty() || !imgBarriers.empty()) {
        cmd.barrier(bufBarriers, imgBarriers);
    }

    return receipt;
}

std::expected<rhi::SyncPoint, core::Error> RenderGraph::executeAndSubmit(
    rhi::Device& device,
    rhi::CommandContext& cmd,
    TransientBindingCache& bindingCache,
    std::span<const rhi::QueueWait> waits,
    rhi::Swapchain* presentSwapchain) {
    if (auto begun = cmd.begin(); !begun) {
        return std::unexpected(std::move(begun.error()));
    }

    auto receipt = execute(device, cmd, bindingCache);
    if (!receipt) {
        cmd.discard();
        return std::unexpected(std::move(receipt.error()));
    }

    auto submitted = cmd.submit(waits, presentSwapchain);
    if (!submitted) {
        cmd.discard();
        receipt->abort(device);
        return std::unexpected(std::move(submitted.error()));
    }

    receipt->commit(device, *submitted);
    return *submitted;
}

} // namespace ar::render
