#include "graph/RgInternal.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <string>
#include <utility>

#include "core/Assert.h"

namespace ar::render {

namespace detail {

namespace {

std::atomic<std::uint64_t> g_nextRgGraphInstanceId{1u};

[[nodiscard]] std::uint64_t allocateGraphInstanceId() noexcept {
    std::uint64_t id = g_nextRgGraphInstanceId.fetch_add(1u, std::memory_order_relaxed);
    if (id == 0u) {
        id = g_nextRgGraphInstanceId.fetch_add(1u, std::memory_order_relaxed);
    }
    return id;
}

template <typename T>
void rebindPmrVector(std::pmr::vector<T>& vec, std::pmr::memory_resource* mr, std::size_t reserve) {
    vec = std::pmr::vector<T>(mr);
    if (reserve > 0u) {
        vec.reserve(reserve);
    }
}

RgTextureAccessRecord& appendTextureAccess(
    RgGraphState& state,
    std::uint16_t passIndex,
    RgTexture texture,
    RgTextureAccessKind kind,
    rhi::ShaderStage stages,
    const RgSubresourceRange& subresource,
    bool isRead,
    bool isWrite,
    std::uint8_t attachmentSlot,
    rhi::LoadOp loadOp,
    rhi::StoreOp storeOp,
    rhi::ClearColorValue clearColor,
    rhi::ClearDepthStencilValue clearDepth,
    std::uint16_t& outAccessIndex,
    RgTexture& outUpdatedHandle) {
    static RgTextureAccessRecord dummy{};
    outAccessIndex = kInvalidRgResourceId;
    outUpdatedHandle = {};

    if (!state.isValidTexture(texture)) {
        state.recordSetupError(
            core::ErrorCategory::InvalidArguments,
            "RenderGraph pass referenced an invalid or stale RgTexture handle");
        return dummy;
    }

    auto& texRec = state.textures[texture.id];
    const rhi::SubresourceRange expanded = state.expandRange(texRec, subresource);
    if (expanded.levelCount == 0u || expanded.layerCount == 0u ||
        expanded.baseMipLevel + expanded.levelCount > texRec.desc.mipLevels ||
        expanded.baseArrayLayer + expanded.layerCount > texRec.desc.arrayLayers) {
        state.recordSetupError(
            core::ErrorCategory::InvalidArguments,
            "RenderGraph pass texture subresource range is out of bounds");
        return dummy;
    }

    const std::uint16_t inputVersion = texture.version;
    std::uint16_t outputVersion = inputVersion;
    if (isWrite) {
        outputVersion = static_cast<std::uint16_t>(texRec.currentVersion + 1u);
        texRec.currentVersion = outputVersion;
        outUpdatedHandle = RgTexture{texture.id, outputVersion, state.graphGen};
    } else {
        outUpdatedHandle = texture;
    }

    const auto& pass = state.passes[passIndex];
    const std::size_t globalIndex = state.textureAccesses.size();
    outAccessIndex = static_cast<std::uint16_t>(globalIndex - pass.textureAccessBegin);

    state.textureAccesses.push_back(
        RgTextureAccessRecord{
            passIndex,
            texture.id,
            inputVersion,
            outputVersion,
            kind,
            stages,
            expanded,
            attachmentSlot,
            loadOp,
            storeOp,
            clearColor,
            clearDepth,
            isRead,
            isWrite});
    return state.textureAccesses.back();
}

void appendBufferAccess(
    RgGraphState& state,
    std::uint16_t passIndex,
    RgBuffer buffer,
    RgBufferAccessKind kind,
    rhi::ShaderStage stages,
    bool isRead,
    bool isWrite,
    std::uint16_t& outAccessIndex,
    RgBuffer& outUpdatedHandle) {
    outAccessIndex = kInvalidRgResourceId;
    outUpdatedHandle = {};

    if (!state.isValidBuffer(buffer)) {
        state.recordSetupError(
            core::ErrorCategory::InvalidArguments,
            "RenderGraph pass referenced an invalid or stale RgBuffer handle");
        return;
    }

    auto& bufRec = state.buffers[buffer.id];
    const std::uint16_t inputVersion = buffer.version;
    std::uint16_t outputVersion = inputVersion;
    if (isWrite) {
        outputVersion = static_cast<std::uint16_t>(bufRec.currentVersion + 1u);
        bufRec.currentVersion = outputVersion;
        outUpdatedHandle = RgBuffer{buffer.id, outputVersion, state.graphGen};
    } else {
        outUpdatedHandle = buffer;
    }

    const auto& pass = state.passes[passIndex];
    const std::size_t globalIndex = state.bufferAccesses.size();
    outAccessIndex = static_cast<std::uint16_t>(globalIndex - pass.bufferAccessBegin);

    state.bufferAccesses.push_back(
        RgBufferAccessRecord{
            passIndex, buffer.id, inputVersion, outputVersion, kind, stages, isRead, isWrite});
}

} // namespace

void RgGraphState::destroyArenaObjects() noexcept {
    while (dtorHead != nullptr) {
        RgArenaDestructorNode* node = dtorHead;
        dtorHead = node->next;
        if (node->destroy != nullptr && node->object != nullptr) {
            node->destroy(node->object);
        }
    }
}

// Process-wide monotonic non-zero graph generation so two independent RenderGraph instances
// never collide on graphGen while keeping RgTexture/RgBuffer/RgAccessToken at 8 bytes.
std::uint32_t nextGlobalGraphGen() noexcept {
    static std::atomic<std::uint32_t> sNext{1u};
    std::uint32_t gen = sNext.fetch_add(1u, std::memory_order_relaxed);
    if (gen == 0u) {
        gen = sNext.fetch_add(1u, std::memory_order_relaxed);
    }
    return gen;
}

void RgGraphState::rebindToArena(core::FrameLinearArena& newArena) {
    destroyArenaObjects();
    arena = &newArena;
    arenaResource.emplace(newArena);
    graphGen = nextGlobalGraphGen();
    frameCopiedBytes = 0u;
    compiled = false;
    setupError.reset();
    stats = {};

    std::pmr::memory_resource* mr = &*arenaResource;
    const bool preReserve = newArena.maxBytes() == 0u;
    rebindPmrVector(textures, mr, preReserve ? 32u : 0u);
    rebindPmrVector(buffers, mr, preReserve ? 32u : 0u);
    rebindPmrVector(initialSubresourceStates, mr, preReserve ? 64u : 0u);
    rebindPmrVector(reuseSubresourceScopes, mr, preReserve ? 64u : 0u);
    rebindPmrVector(bindlessGroups, mr, preReserve ? 8u : 0u);
    rebindPmrVector(bindlessGroupTextures, mr, preReserve ? 32u : 0u);
    rebindPmrVector(passes, mr, preReserve ? 24u : 0u);
    rebindPmrVector(textureAccesses, mr, preReserve ? 96u : 0u);
    rebindPmrVector(bufferAccesses, mr, preReserve ? 64u : 0u);
    rebindPmrVector(bindlessReads, mr, preReserve ? 16u : 0u);
    rebindPmrVector(explicitDeps, mr, preReserve ? 16u : 0u);
    rebindPmrVector(alivePassOrder, mr, preReserve ? 24u : 0u);
    rebindPmrVector(passImageBarriers, mr, preReserve ? 64u : 0u);
    rebindPmrVector(passBufferBarriers, mr, preReserve ? 32u : 0u);
    rebindPmrVector(epilogueImageBarriers, mr, preReserve ? 8u : 0u);
    rebindPmrVector(epilogueBufferBarriers, mr, preReserve ? 8u : 0u);
}

void RgGraphState::recordSetupError(
    core::ErrorCategory category, std::string message, core::ErrorStage stage) {
    if (!setupError.has_value()) {
        setupError = core::Error{category, stage, std::move(message)};
    }
}

std::string_view RgGraphState::internLabel(std::string_view label) {
    if (label.empty() || arena == nullptr) {
        return {};
    }
    void* mem = arena->allocate(label.size(), 1u);
    if (mem == nullptr) {
        return {};
    }
    std::memcpy(mem, label.data(), label.size());
    return std::string_view(static_cast<const char*>(mem), label.size());
}

rhi::SubresourceRange RgGraphState::expandRange(
    const RgTextureRecord& tex, const RgSubresourceRange& raw) const noexcept {
    rhi::SubresourceRange out{};
    out.aspectMask =
        (raw.aspectMask == rhi::ImageAspect::None) ? tex.primaryAspect : raw.aspectMask;
    out.baseMipLevel = raw.baseMipLevel;
    out.levelCount =
        (raw.levelCount == rhi::kRemainingMipLevels)
            ? ((raw.baseMipLevel < tex.desc.mipLevels) ? (tex.desc.mipLevels - raw.baseMipLevel)
                                                       : 0u)
            : raw.levelCount;
    out.baseArrayLayer = raw.baseArrayLayer;
    out.layerCount = (raw.layerCount == rhi::kRemainingArrayLayers)
                         ? ((raw.baseArrayLayer < tex.desc.arrayLayers)
                                ? (tex.desc.arrayLayers - raw.baseArrayLayer)
                                : 0u)
                         : raw.layerCount;
    return out;
}

bool RgGraphState::isValidTexture(RgTexture handle) const noexcept {
    return handle.valid() && handle.graphGen == graphGen && handle.id < textures.size();
}

bool RgGraphState::isValidBuffer(RgBuffer handle) const noexcept {
    return handle.valid() && handle.graphGen == graphGen && handle.id < buffers.size();
}

bool RgGraphState::isValidBindlessGroup(RgBindlessGroup handle) const noexcept {
    return handle.valid() && handle.graphGen == graphGen && handle.id < bindlessGroups.size();
}

} // namespace detail

// ============================================================================
// RenderGraph resource creation, import, pass registration & inspection
// ============================================================================

RenderGraph::RenderGraph() : m_state(std::make_unique<detail::RgGraphState>()) {
    m_state->instanceId = detail::allocateGraphInstanceId();
}

RenderGraph::~RenderGraph() {
    if (m_state != nullptr) {
        m_state->destroyArenaObjects();
    }
}

RenderGraph::RenderGraph(RenderGraph&&) noexcept = default;
RenderGraph& RenderGraph::operator=(RenderGraph&&) noexcept = default;

void RenderGraph::reset(core::FrameLinearArena& arena) {
    m_state->rebindToArena(arena);
}

void RenderGraph::clear() noexcept {
    if (!m_state) {
        return;
    }
    m_state->destroyArenaObjects();
    m_state->textures.clear();
    m_state->buffers.clear();
    m_state->initialSubresourceStates.clear();
    m_state->reuseSubresourceScopes.clear();
    m_state->bindlessGroups.clear();
    m_state->bindlessGroupTextures.clear();
    m_state->passes.clear();
    m_state->textureAccesses.clear();
    m_state->bufferAccesses.clear();
    m_state->bindlessReads.clear();
    m_state->explicitDeps.clear();
    m_state->alivePassOrder.clear();
    m_state->passImageBarriers.clear();
    m_state->passBufferBarriers.clear();
    m_state->epilogueImageBarriers.clear();
    m_state->epilogueBufferBarriers.clear();
    m_state->compiled = false;
    m_state->setupError.reset();
    m_state->stats = {};
    m_state->frameCopiedBytes = 0u;
    m_state->arena = nullptr;
    m_state->graphGen = detail::nextGlobalGraphGen();
}

std::uint32_t RenderGraph::generation() const noexcept {
    return m_state != nullptr ? m_state->graphGen : 0u;
}

RgGraphIdentity RenderGraph::identity() const noexcept {
    if (m_state == nullptr || m_state->arena == nullptr) {
        return {};
    }
    return RgGraphIdentity{m_state->instanceId, m_state->graphGen};
}

std::size_t RenderGraph::frameCopiedBytes() const noexcept {
    return m_state != nullptr ? m_state->frameCopiedBytes : 0u;
}

bool RenderGraph::hasSetupError() const noexcept {
    return m_state != nullptr && m_state->setupError.has_value();
}

const std::optional<core::Error>& RenderGraph::setupError() const noexcept {
    static const std::optional<core::Error> kNoError{};
    return m_state != nullptr ? m_state->setupError : kNoError;
}

void RenderGraph::setBindingTrace(BindingTraceSession* session) noexcept {
    if (m_state != nullptr) {
        if (session != nullptr) {
            m_state->bindingTrace = session->weakState();
            m_state->hasBindingTrace = true;
        } else {
            m_state->bindingTrace.reset();
            m_state->hasBindingTrace = false;
        }
    }
}

bool RenderGraph::hasBindingTrace() const noexcept {
    return m_state != nullptr && m_state->hasBindingTrace && !m_state->bindingTrace.expired();
}

std::string_view RenderGraph::internFrameString(std::string_view text) {
    return m_state != nullptr ? m_state->internLabel(text) : std::string_view{};
}

std::optional<std::uint64_t> RenderGraph::bufferSize(RgBuffer buffer) const noexcept {
    if (!m_state || !m_state->isValidBuffer(buffer)) {
        return std::nullopt;
    }
    return m_state->buffers[buffer.id].desc.size;
}

std::optional<RgTextureDesc> RenderGraph::textureDesc(RgTexture texture) const noexcept {
    if (!m_state || !m_state->isValidTexture(texture)) {
        return std::nullopt;
    }
    return m_state->textures[texture.id].desc;
}

RgTexture RenderGraph::createTexture(RgName name, const RgTextureDesc& desc) {
    if (m_state->arena == nullptr) {
        m_state->recordSetupError(
            core::ErrorCategory::InvalidState,
            "RenderGraph::createTexture called before RenderGraph::reset()");
        return {};
    }
    if (desc.width == 0u || desc.height == 0u || desc.depth == 0u || desc.mipLevels == 0u ||
        desc.arrayLayers == 0u || desc.format == rhi::Format::Undefined) {
        m_state->recordSetupError(
            core::ErrorCategory::InvalidArguments,
            "RenderGraph::createTexture requires positive dimensions, mip/layer counts, and "
            "format");
        return {};
    }

    const auto id = static_cast<std::uint16_t>(m_state->textures.size());
    const std::uint32_t subCount = desc.mipLevels * desc.arrayLayers;
    const auto stateOffset = static_cast<std::uint32_t>(m_state->initialSubresourceStates.size());
    m_state->initialSubresourceStates.resize(stateOffset + subCount, rhi::SubresourceState{});

    detail::RgTextureRecord rec{};
    rec.name = name.id;
    rec.label = m_state->internLabel(name.label);
    rec.desc = desc;
    rec.imported = false;
    rec.hasExternalExport = false;
    rec.primaryAspect =
        rhi::isDepthFormat(desc.format) ? rhi::ImageAspect::Depth : rhi::ImageAspect::Color;
    rec.initialStateOffset = stateOffset;
    rec.subresourceCount = subCount;
    m_state->textures.push_back(rec);
    m_state->compiled = false;
    return RgTexture{id, 0u, m_state->graphGen};
}

RgBuffer RenderGraph::createBuffer(RgName name, const RgBufferDesc& desc) {
    if (m_state->arena == nullptr) {
        m_state->recordSetupError(
            core::ErrorCategory::InvalidState,
            "RenderGraph::createBuffer called before RenderGraph::reset()");
        return {};
    }
    if (desc.size == 0u) {
        m_state->recordSetupError(
            core::ErrorCategory::InvalidArguments,
            "RenderGraph::createBuffer requires positive byte size");
        return {};
    }
    const auto id = static_cast<std::uint16_t>(m_state->buffers.size());
    detail::RgBufferRecord rec{};
    rec.name = name.id;
    rec.label = m_state->internLabel(name.label);
    rec.desc = desc;
    rec.imported = false;
    rec.hasExternalExport = false;
    m_state->buffers.push_back(rec);
    m_state->compiled = false;
    return RgBuffer{id, 0u, m_state->graphGen};
}

RgTexture RenderGraph::importTexture(
    RgName name,
    const rhi::ImageStore& images,
    rhi::ImageHandle handle,
    std::optional<rhi::ImageLayout> requiredFinalLayout) {
    if (m_state->arena == nullptr) {
        m_state->recordSetupError(
            core::ErrorCategory::InvalidState,
            "RenderGraph::importTexture called before RenderGraph::reset()");
        return {};
    }
    const auto info = images.info(handle);
    if (!info.has_value()) {
        m_state->recordSetupError(
            core::ErrorCategory::InvalidArguments,
            "RenderGraph::importTexture received an invalid ImageHandle");
        return {};
    }

    RgTextureDesc desc{};
    desc.type = info->type;
    desc.format = info->format;
    desc.width = info->width;
    desc.height = info->height;
    desc.depth = info->depth;
    desc.mipLevels = info->mipLevels;
    desc.arrayLayers = info->arrayLayers;
    desc.samples = info->samples;
    desc.allowSameFrameReuse = false;

    const auto id = static_cast<std::uint16_t>(m_state->textures.size());
    const rhi::ImageAspect aspect =
        rhi::isDepthFormat(desc.format) ? rhi::ImageAspect::Depth : rhi::ImageAspect::Color;
    const std::uint32_t subCount = desc.mipLevels * desc.arrayLayers;
    const auto stateOffset = static_cast<std::uint32_t>(m_state->initialSubresourceStates.size());
    m_state->initialSubresourceStates.resize(stateOffset + subCount, rhi::SubresourceState{});

    // Zero-heap per-subresource import via ImageStore::querySubresourceState.
    for (std::uint32_t mip = 0u; mip < desc.mipLevels; ++mip) {
        for (std::uint32_t layer = 0u; layer < desc.arrayLayers; ++layer) {
            const auto queried = images.querySubresourceState(handle, aspect, mip, layer);
            if (queried.has_value()) {
                m_state->initialSubresourceStates[stateOffset + mip * desc.arrayLayers + layer] =
                    *queried;
            }
        }
    }

    detail::RgTextureRecord rec{};
    rec.name = name.id;
    rec.label = m_state->internLabel(name.label);
    rec.desc = desc;
    rec.imported = true;
    rec.hasExternalExport = requiredFinalLayout.has_value();
    rec.physicalImage = handle;
    rec.primaryAspect = aspect;
    rec.initialStateOffset = stateOffset;
    rec.subresourceCount = subCount;
    rec.requiredFinalLayout = requiredFinalLayout;
    m_state->textures.push_back(rec);
    m_state->compiled = false;
    return RgTexture{id, 0u, m_state->graphGen};
}

RgTexture RenderGraph::importTexture(
    RgName name,
    const RgTextureDesc& desc,
    rhi::ImageHandle handle,
    std::span<const rhi::SubresourceStateSpan> initialStates,
    std::optional<rhi::ImageLayout> requiredFinalLayout) {
    if (m_state->arena == nullptr) {
        m_state->recordSetupError(
            core::ErrorCategory::InvalidState,
            "RenderGraph::importTexture called before RenderGraph::reset()");
        return {};
    }
    if (desc.width == 0u || desc.height == 0u || desc.depth == 0u || desc.mipLevels == 0u ||
        desc.arrayLayers == 0u || desc.format == rhi::Format::Undefined) {
        m_state->recordSetupError(
            core::ErrorCategory::InvalidArguments,
            "RenderGraph::importTexture requires valid RgTextureDesc");
        return {};
    }

    const auto id = static_cast<std::uint16_t>(m_state->textures.size());
    const rhi::ImageAspect aspect =
        rhi::isDepthFormat(desc.format) ? rhi::ImageAspect::Depth : rhi::ImageAspect::Color;
    const std::uint32_t subCount = desc.mipLevels * desc.arrayLayers;
    const auto stateOffset = static_cast<std::uint32_t>(m_state->initialSubresourceStates.size());
    m_state->initialSubresourceStates.resize(stateOffset + subCount, rhi::SubresourceState{});

    for (const auto& span : initialStates) {
        const std::uint32_t levels = (span.range.levelCount == rhi::kRemainingMipLevels)
                                         ? ((span.range.baseMipLevel < desc.mipLevels)
                                                ? (desc.mipLevels - span.range.baseMipLevel)
                                                : 0u)
                                         : span.range.levelCount;
        const std::uint32_t layers = (span.range.layerCount == rhi::kRemainingArrayLayers)
                                         ? ((span.range.baseArrayLayer < desc.arrayLayers)
                                                ? (desc.arrayLayers - span.range.baseArrayLayer)
                                                : 0u)
                                         : span.range.layerCount;
        if (span.range.baseMipLevel + levels > desc.mipLevels ||
            span.range.baseArrayLayer + layers > desc.arrayLayers) {
            m_state->recordSetupError(
                core::ErrorCategory::InvalidArguments,
                "RenderGraph::importTexture initial subresource state exceeds mip/layer bounds");
            return {};
        }
        for (std::uint32_t m = 0u; m < levels; ++m) {
            for (std::uint32_t l = 0u; l < layers; ++l) {
                const std::uint32_t idx = (span.range.baseMipLevel + m) * desc.arrayLayers +
                                          (span.range.baseArrayLayer + l);
                m_state->initialSubresourceStates[stateOffset + idx] = span.state;
            }
        }
    }

    detail::RgTextureRecord rec{};
    rec.name = name.id;
    rec.label = m_state->internLabel(name.label);
    rec.desc = desc;
    rec.desc.allowSameFrameReuse = false;
    rec.imported = true;
    rec.hasExternalExport = requiredFinalLayout.has_value();
    rec.physicalImage = handle;
    rec.primaryAspect = aspect;
    rec.initialStateOffset = stateOffset;
    rec.subresourceCount = subCount;
    rec.requiredFinalLayout = requiredFinalLayout;
    m_state->textures.push_back(rec);
    m_state->compiled = false;
    return RgTexture{id, 0u, m_state->graphGen};
}

RgBuffer RenderGraph::importBuffer(
    RgName name,
    const rhi::BufferStore& buffers,
    rhi::BufferHandle handle,
    RgBufferSyncState initialState,
    std::optional<RgBufferSyncState> requiredFinalState) {
    if (m_state->arena == nullptr) {
        m_state->recordSetupError(
            core::ErrorCategory::InvalidState,
            "RenderGraph::importBuffer called before RenderGraph::reset()");
        return {};
    }
    const auto info = buffers.info(handle);
    if (!info.has_value()) {
        m_state->recordSetupError(
            core::ErrorCategory::InvalidArguments,
            "RenderGraph::importBuffer received an invalid BufferHandle");
        return {};
    }
    return importBuffer(
        name,
        RgBufferDesc{info->size, info->memory, false},
        handle,
        initialState,
        requiredFinalState);
}

RgBuffer RenderGraph::importBuffer(
    RgName name,
    const RgBufferDesc& desc,
    rhi::BufferHandle handle,
    RgBufferSyncState initialState,
    std::optional<RgBufferSyncState> requiredFinalState) {
    if (m_state->arena == nullptr) {
        m_state->recordSetupError(
            core::ErrorCategory::InvalidState,
            "RenderGraph::importBuffer called before RenderGraph::reset()");
        return {};
    }
    if (desc.size == 0u) {
        m_state->recordSetupError(
            core::ErrorCategory::InvalidArguments,
            "RenderGraph::importBuffer requires positive byte size");
        return {};
    }
    const auto id = static_cast<std::uint16_t>(m_state->buffers.size());
    detail::RgBufferRecord rec{};
    rec.name = name.id;
    rec.label = m_state->internLabel(name.label);
    rec.desc = desc;
    rec.desc.allowSameFrameReuse = false;
    rec.imported = true;
    rec.hasExternalExport = requiredFinalState.has_value();
    rec.physicalBuffer = handle;
    rec.initialState = initialState;
    rec.requiredFinalState = requiredFinalState;
    m_state->buffers.push_back(rec);
    m_state->compiled = false;
    return RgBuffer{id, 0u, m_state->graphGen};
}

RgBindlessGroup RenderGraph::importBindlessGroup(
    RgName name, const rhi::ImageStore& images, std::span<const rhi::ImageHandle> handles) {
    if (m_state->arena == nullptr) {
        m_state->recordSetupError(
            core::ErrorCategory::InvalidState,
            "RenderGraph::importBindlessGroup called before RenderGraph::reset()");
        return {};
    }
    const auto memberOffset = static_cast<std::uint32_t>(m_state->bindlessGroupTextures.size());
    for (const rhi::ImageHandle h : handles) {
        const RgTexture imported = importTexture(name, images, h, std::nullopt);
        if (!imported.valid()) {
            return {};
        }
        m_state->bindlessGroupTextures.push_back(imported.id);
    }
    const auto groupId = static_cast<std::uint16_t>(m_state->bindlessGroups.size());
    m_state->bindlessGroups.push_back(
        detail::RgBindlessGroupRecord{
            name.id,
            m_state->internLabel(name.label),
            memberOffset,
            static_cast<std::uint32_t>(handles.size())});
    m_state->compiled = false;
    return RgBindlessGroup{groupId, 0u, m_state->graphGen};
}

void RenderGraph::addDependency(std::uint16_t producerPass, std::uint16_t consumerPass) {
    if (m_state->arena == nullptr) {
        m_state->recordSetupError(
            core::ErrorCategory::InvalidState,
            "RenderGraph::addDependency called before RenderGraph::reset()");
        return;
    }
    if (producerPass >= m_state->passes.size() || consumerPass >= m_state->passes.size()) {
        m_state->recordSetupError(
            core::ErrorCategory::InvalidArguments,
            "RenderGraph::addDependency received an out-of-range pass index");
        return;
    }
    m_state->explicitDeps.emplace_back(producerPass, consumerPass);
    m_state->compiled = false;
}

void* RenderGraph::allocateArenaRaw(std::size_t bytes, std::size_t alignment) {
    if (m_state == nullptr || m_state->arena == nullptr) {
        if (m_state != nullptr) {
            m_state->recordSetupError(
                core::ErrorCategory::InvalidState,
                "RenderGraph::addPass called before RenderGraph::reset()");
        }
        return nullptr;
    }
    void* mem = m_state->arena->tryAllocate(bytes, alignment);
    if (mem == nullptr) {
        m_state->recordSetupError(
            core::ErrorCategory::OutputFailed,
            "RenderGraph frame arena exhausted while allocating " + std::to_string(bytes) +
                " bytes for pass storage",
            core::ErrorStage::Output);
    }
    return mem;
}

namespace {

[[nodiscard]] std::string formatFrameCopyPrefix(std::string_view ownerLabel) {
    if (ownerLabel.empty()) {
        return "RenderGraph::copyToFrame";
    }
    std::string prefix;
    prefix.reserve(26u + ownerLabel.size());
    prefix.append("RenderGraph::copyToFrame(");
    prefix.append(ownerLabel);
    prefix.push_back(')');
    return prefix;
}

} // namespace

std::expected<void, core::Error>
RenderGraph::validateCopyToFrameState(std::string_view ownerLabel) {
    if (m_state == nullptr || m_state->arena == nullptr) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                formatFrameCopyPrefix(ownerLabel) +
                    " called on a graph that is not reset/registrable"});
    }
    if (m_state->setupError.has_value()) {
        return std::unexpected(*m_state->setupError);
    }
    return {};
}

core::Error RenderGraph::recordFrameCopyOverflow(
    std::string_view ownerLabel, std::size_t count, std::size_t elemBytes) {
    core::Error err{
        core::ErrorCategory::InvalidArguments,
        core::ErrorStage::Validation,
        formatFrameCopyPrefix(ownerLabel) + " byte size overflow (" + std::to_string(count) +
            " * " + std::to_string(elemBytes) + " bytes)"};
    if (m_state != nullptr) {
        m_state->recordSetupError(err.category, err.message, err.stage);
    }
    return err;
}

std::expected<void*, core::Error> RenderGraph::allocateFrameCopyBytes(
    std::size_t bytes, std::size_t alignment, std::string_view ownerLabel) {
    if (m_state == nullptr || m_state->arena == nullptr) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                formatFrameCopyPrefix(ownerLabel) +
                    " called on a graph that is not reset/registrable"});
    }
    void* mem = m_state->arena->tryAllocate(bytes, alignment);
    if (mem == nullptr) {
        core::Error err{
            core::ErrorCategory::OutputFailed,
            core::ErrorStage::Output,
            formatFrameCopyPrefix(ownerLabel) + " frame arena exhausted while requesting " +
                std::to_string(bytes) + " bytes"};
        m_state->recordSetupError(err.category, err.message, err.stage);
        return std::unexpected(std::move(err));
    }
    m_state->frameCopiedBytes += bytes;
    return mem;
}

void RenderGraph::registerArenaDestructor(void* obj, ArenaDestroyFn dtor) {
    if (m_state->arena == nullptr || obj == nullptr || dtor == nullptr) {
        return;
    }
    auto* node = m_state->arena->make<detail::RgArenaDestructorNode>();
    node->object = obj;
    node->destroy = dtor;
    node->next = m_state->dtorHead;
    m_state->dtorHead = node;
}

std::uint16_t RenderGraph::beginPassEntry(
    RgName name,
    RgPassType type,
    RgPassFlags flags,
    const void* passData,
    void* fnStorage,
    RecordInvokeFn invokeFn) {
    if (m_state->arena == nullptr) {
        return kInvalidRgResourceId;
    }
    const auto passIndex = static_cast<std::uint16_t>(m_state->passes.size());
    detail::RgPassRecord rec{};
    rec.name = name.id;
    rec.label = m_state->internLabel(name.label);
    rec.type = type;
    rec.flags = flags;
    rec.passData = passData;
    rec.fnStorage = fnStorage;
    rec.invokeFn = invokeFn;
    rec.textureAccessBegin = static_cast<std::uint32_t>(m_state->textureAccesses.size());
    rec.bufferAccessBegin = static_cast<std::uint32_t>(m_state->bufferAccesses.size());
    rec.bindlessReadBegin = static_cast<std::uint32_t>(m_state->bindlessReads.size());
    m_state->passes.push_back(rec);
    m_state->compiled = false;
    return passIndex;
}

void RenderGraph::finishPassEntry(std::uint16_t passIndex) {
    if (passIndex >= m_state->passes.size()) {
        return;
    }
    auto& rec = m_state->passes[passIndex];
    rec.textureAccessCount =
        static_cast<std::uint32_t>(m_state->textureAccesses.size()) - rec.textureAccessBegin;
    rec.bufferAccessCount =
        static_cast<std::uint32_t>(m_state->bufferAccesses.size()) - rec.bufferAccessBegin;
    rec.bindlessReadCount =
        static_cast<std::uint32_t>(m_state->bindlessReads.size()) - rec.bindlessReadBegin;
}

// ============================================================================
// Setup Builders
// ============================================================================

RgTexture RasterPassBuilder::writeColor(
    std::uint32_t slot,
    RgTexture target,
    rhi::LoadOp loadOp,
    rhi::StoreOp storeOp,
    rhi::ClearColorValue clearValue,
    RgSubresourceRange subresource) {
    if (slot >= kMaxRgColorAttachments) {
        m_state->recordSetupError(
            core::ErrorCategory::InvalidArguments,
            "RasterPassBuilder::writeColor attachment slot exceeds kMaxRgColorAttachments");
        return {};
    }
    auto& pass = m_state->passes[m_passIndex];
    const std::uint8_t slotBit = static_cast<std::uint8_t>(1u << slot);
    if ((pass.colorAttachmentMask & slotBit) != 0u) {
        m_state->recordSetupError(
            core::ErrorCategory::InvalidArguments,
            "RasterPassBuilder::writeColor duplicate color attachment slot in single pass");
        return {};
    }
    pass.colorAttachmentMask |= slotBit;

    const bool readsPrior = (loadOp == rhi::LoadOp::Load);
    const auto kind = readsPrior ? detail::RgTextureAccessKind::ColorAttachmentReadWrite
                                 : detail::RgTextureAccessKind::ColorAttachmentWrite;
    std::uint16_t accessIdx = 0u;
    RgTexture outTex{};
    static_cast<void>(detail::appendTextureAccess(
        *m_state,
        m_passIndex,
        target,
        kind,
        rhi::ShaderStage::Fragment,
        subresource,
        readsPrior,
        true,
        static_cast<std::uint8_t>(slot),
        loadOp,
        storeOp,
        clearValue,
        rhi::ClearDepthStencilValue{},
        accessIdx,
        outTex));
    return outTex;
}

RgTexture RasterPassBuilder::writeDepth(
    RgTexture target,
    rhi::LoadOp loadOp,
    rhi::StoreOp storeOp,
    rhi::ClearDepthStencilValue clearValue,
    RgSubresourceRange subresource) {
    auto& pass = m_state->passes[m_passIndex];
    if (pass.hasDepthAttachment) {
        m_state->recordSetupError(
            core::ErrorCategory::InvalidArguments,
            "RasterPassBuilder::writeDepth duplicate depth attachment in single pass");
        return {};
    }
    pass.hasDepthAttachment = true;

    const bool readsPrior = (loadOp == rhi::LoadOp::Load);
    const auto kind = readsPrior ? detail::RgTextureAccessKind::DepthAttachmentReadWrite
                                 : detail::RgTextureAccessKind::DepthAttachmentWrite;
    if (subresource.aspectMask == rhi::ImageAspect::None) {
        subresource.aspectMask = rhi::ImageAspect::Depth;
    }
    std::uint16_t accessIdx = 0u;
    RgTexture outTex{};
    static_cast<void>(detail::appendTextureAccess(
        *m_state,
        m_passIndex,
        target,
        kind,
        rhi::ShaderStage::Fragment,
        subresource,
        readsPrior,
        true,
        0xFEu,
        loadOp,
        storeOp,
        rhi::ClearColorValue{},
        clearValue,
        accessIdx,
        outTex));
    return outTex;
}

RgTexture RasterPassBuilder::readDepthAttachment(RgTexture target, RgSubresourceRange subresource) {
    auto& pass = m_state->passes[m_passIndex];
    if (pass.hasDepthAttachment) {
        m_state->recordSetupError(
            core::ErrorCategory::InvalidArguments,
            "RasterPassBuilder::readDepthAttachment duplicate depth attachment in single pass");
        return {};
    }
    pass.hasDepthAttachment = true;
    if (subresource.aspectMask == rhi::ImageAspect::None) {
        subresource.aspectMask = rhi::ImageAspect::Depth;
    }
    std::uint16_t accessIdx = 0u;
    RgTexture outTex{};
    static_cast<void>(detail::appendTextureAccess(
        *m_state,
        m_passIndex,
        target,
        detail::RgTextureAccessKind::DepthAttachmentReadOnly,
        rhi::ShaderStage::Fragment,
        subresource,
        true,
        false,
        0xFEu,
        rhi::LoadOp::Load,
        rhi::StoreOp::None,
        rhi::ClearColorValue{},
        rhi::ClearDepthStencilValue{},
        accessIdx,
        outTex));
    return outTex;
}

RgSampledTexture RasterPassBuilder::readTexture(
    RgTexture texture,
    rhi::ImageAspect aspect,
    RgSubresourceRange subresource,
    rhi::ShaderStage stages,
    std::optional<rhi::ImageViewType> viewTypeOverride) {
    if (aspect != rhi::ImageAspect::None) {
        subresource.aspectMask = aspect;
    }
    std::uint16_t accessIdx = 0u;
    RgTexture outTex{};
    auto& rec = detail::appendTextureAccess(
        *m_state,
        m_passIndex,
        texture,
        detail::RgTextureAccessKind::SampledRead,
        stages,
        subresource,
        true,
        false,
        0xFFu,
        rhi::LoadOp::Load,
        rhi::StoreOp::DontCare,
        rhi::ClearColorValue{},
        rhi::ClearDepthStencilValue{},
        accessIdx,
        outTex);
    if (accessIdx == kInvalidRgResourceId) {
        return {};
    }
    rec.viewTypeOverride = viewTypeOverride;
    return detail::RgAccessTokenKey::make<RgSampledTextureTag>(
        m_passIndex, accessIdx, m_state->graphGen);
}

RgBufferRead
RasterPassBuilder::readBuffer(RgBuffer buffer, rhi::ShaderStage stages, bool isUniform) {
    std::uint16_t accessIdx = 0u;
    RgBuffer outBuf{};
    detail::appendBufferAccess(
        *m_state,
        m_passIndex,
        buffer,
        isUniform ? detail::RgBufferAccessKind::UniformRead
                  : detail::RgBufferAccessKind::StorageRead,
        stages,
        true,
        false,
        accessIdx,
        outBuf);
    if (accessIdx == kInvalidRgResourceId) {
        return {};
    }
    return detail::RgAccessTokenKey::make<RgBufferReadTag>(
        m_passIndex, accessIdx, m_state->graphGen);
}

RgVertexBuffer RasterPassBuilder::useVertexBuffer(RgBuffer buffer) {
    std::uint16_t accessIdx = 0u;
    RgBuffer outBuf{};
    detail::appendBufferAccess(
        *m_state,
        m_passIndex,
        buffer,
        detail::RgBufferAccessKind::VertexRead,
        rhi::ShaderStage::Vertex,
        true,
        false,
        accessIdx,
        outBuf);
    if (accessIdx == kInvalidRgResourceId) {
        return {};
    }
    return detail::RgAccessTokenKey::make<RgVertexBufferTag>(
        m_passIndex, accessIdx, m_state->graphGen);
}

RgIndexBuffer RasterPassBuilder::useIndexBuffer(RgBuffer buffer) {
    std::uint16_t accessIdx = 0u;
    RgBuffer outBuf{};
    detail::appendBufferAccess(
        *m_state,
        m_passIndex,
        buffer,
        detail::RgBufferAccessKind::IndexRead,
        rhi::ShaderStage::Vertex,
        true,
        false,
        accessIdx,
        outBuf);
    if (accessIdx == kInvalidRgResourceId) {
        return {};
    }
    return detail::RgAccessTokenKey::make<RgIndexBufferTag>(
        m_passIndex, accessIdx, m_state->graphGen);
}

RgIndirectBuffer RasterPassBuilder::useIndirectBuffer(RgBuffer buffer) {
    std::uint16_t accessIdx = 0u;
    RgBuffer outBuf{};
    detail::appendBufferAccess(
        *m_state,
        m_passIndex,
        buffer,
        detail::RgBufferAccessKind::IndirectRead,
        rhi::ShaderStage::Vertex,
        true,
        false,
        accessIdx,
        outBuf);
    if (accessIdx == kInvalidRgResourceId) {
        return {};
    }
    return detail::RgAccessTokenKey::make<RgIndirectBufferTag>(
        m_passIndex, accessIdx, m_state->graphGen);
}

void RasterPassBuilder::readBindlessGroup(RgBindlessGroup group, rhi::ShaderStage stages) {
    if (!m_state->isValidBindlessGroup(group)) {
        m_state->recordSetupError(
            core::ErrorCategory::InvalidArguments,
            "RasterPassBuilder::readBindlessGroup received an invalid or stale handle");
        return;
    }
    m_state->bindlessReads.push_back(detail::RgPassBindlessRead{m_passIndex, group.id, stages});
}

void RasterPassBuilder::setRenderArea(rhi::Rect2D area) noexcept {
    m_state->passes[m_passIndex].customRenderArea = area;
}

void RasterPassBuilder::setDebugColor(std::array<float, 4> rgba) noexcept {
    m_state->passes[m_passIndex].debugColor = rgba;
}

void RasterPassBuilder::markSideEffect() noexcept {
    m_state->passes[m_passIndex].flags |= RgPassFlags::SideEffect;
}

RgSampledTexture ComputePassBuilder::readTexture(
    RgTexture texture,
    rhi::ImageAspect aspect,
    RgSubresourceRange subresource,
    std::optional<rhi::ImageViewType> viewTypeOverride) {
    if (aspect != rhi::ImageAspect::None) {
        subresource.aspectMask = aspect;
    }
    std::uint16_t accessIdx = 0u;
    RgTexture outTex{};
    auto& rec = detail::appendTextureAccess(
        *m_state,
        m_passIndex,
        texture,
        detail::RgTextureAccessKind::SampledRead,
        rhi::ShaderStage::Compute,
        subresource,
        true,
        false,
        0xFFu,
        rhi::LoadOp::Load,
        rhi::StoreOp::DontCare,
        rhi::ClearColorValue{},
        rhi::ClearDepthStencilValue{},
        accessIdx,
        outTex);
    if (accessIdx == kInvalidRgResourceId) {
        return {};
    }
    rec.viewTypeOverride = viewTypeOverride;
    return detail::RgAccessTokenKey::make<RgSampledTextureTag>(
        m_passIndex, accessIdx, m_state->graphGen);
}

RgStorageTexture
ComputePassBuilder::readStorageTexture(RgTexture texture, RgSubresourceRange subresource) {
    std::uint16_t accessIdx = 0u;
    RgTexture outTex{};
    static_cast<void>(detail::appendTextureAccess(
        *m_state,
        m_passIndex,
        texture,
        detail::RgTextureAccessKind::StorageRead,
        rhi::ShaderStage::Compute,
        subresource,
        true,
        false,
        0xFFu,
        rhi::LoadOp::Load,
        rhi::StoreOp::DontCare,
        rhi::ClearColorValue{},
        rhi::ClearDepthStencilValue{},
        accessIdx,
        outTex));
    if (accessIdx == kInvalidRgResourceId) {
        return {};
    }
    return detail::RgAccessTokenKey::make<RgStorageTextureTag>(
        m_passIndex, accessIdx, m_state->graphGen);
}

RgStorageTextureWriteResult
ComputePassBuilder::writeStorageTexture(RgTexture texture, RgSubresourceRange subresource) {
    std::uint16_t accessIdx = 0u;
    RgTexture outTex{};
    static_cast<void>(detail::appendTextureAccess(
        *m_state,
        m_passIndex,
        texture,
        detail::RgTextureAccessKind::StorageWrite,
        rhi::ShaderStage::Compute,
        subresource,
        false,
        true,
        0xFFu,
        rhi::LoadOp::DontCare,
        rhi::StoreOp::Store,
        rhi::ClearColorValue{},
        rhi::ClearDepthStencilValue{},
        accessIdx,
        outTex));
    if (accessIdx == kInvalidRgResourceId) {
        return {};
    }
    return RgStorageTextureWriteResult{
        outTex,
        detail::RgAccessTokenKey::make<RgStorageTextureTag>(
            m_passIndex, accessIdx, m_state->graphGen)};
}

RgStorageTextureWriteResult
ComputePassBuilder::readWriteStorageTexture(RgTexture texture, RgSubresourceRange subresource) {
    std::uint16_t accessIdx = 0u;
    RgTexture outTex{};
    static_cast<void>(detail::appendTextureAccess(
        *m_state,
        m_passIndex,
        texture,
        detail::RgTextureAccessKind::StorageReadWrite,
        rhi::ShaderStage::Compute,
        subresource,
        true,
        true,
        0xFFu,
        rhi::LoadOp::Load,
        rhi::StoreOp::Store,
        rhi::ClearColorValue{},
        rhi::ClearDepthStencilValue{},
        accessIdx,
        outTex));
    if (accessIdx == kInvalidRgResourceId) {
        return {};
    }
    return RgStorageTextureWriteResult{
        outTex,
        detail::RgAccessTokenKey::make<RgStorageTextureTag>(
            m_passIndex, accessIdx, m_state->graphGen)};
}

RgBufferRead ComputePassBuilder::readBuffer(RgBuffer buffer, bool isUniform) {
    std::uint16_t accessIdx = 0u;
    RgBuffer outBuf{};
    detail::appendBufferAccess(
        *m_state,
        m_passIndex,
        buffer,
        isUniform ? detail::RgBufferAccessKind::UniformRead
                  : detail::RgBufferAccessKind::StorageRead,
        rhi::ShaderStage::Compute,
        true,
        false,
        accessIdx,
        outBuf);
    if (accessIdx == kInvalidRgResourceId) {
        return {};
    }
    return detail::RgAccessTokenKey::make<RgBufferReadTag>(
        m_passIndex, accessIdx, m_state->graphGen);
}

RgBufferWriteResult ComputePassBuilder::writeBuffer(RgBuffer buffer) {
    std::uint16_t accessIdx = 0u;
    RgBuffer outBuf{};
    detail::appendBufferAccess(
        *m_state,
        m_passIndex,
        buffer,
        detail::RgBufferAccessKind::StorageWrite,
        rhi::ShaderStage::Compute,
        false,
        true,
        accessIdx,
        outBuf);
    if (accessIdx == kInvalidRgResourceId) {
        return {};
    }
    return RgBufferWriteResult{
        outBuf,
        detail::RgAccessTokenKey::make<RgBufferWriteTag>(
            m_passIndex, accessIdx, m_state->graphGen)};
}

RgBufferWriteResult ComputePassBuilder::readWriteBuffer(RgBuffer buffer) {
    std::uint16_t accessIdx = 0u;
    RgBuffer outBuf{};
    detail::appendBufferAccess(
        *m_state,
        m_passIndex,
        buffer,
        detail::RgBufferAccessKind::StorageReadWrite,
        rhi::ShaderStage::Compute,
        true,
        true,
        accessIdx,
        outBuf);
    if (accessIdx == kInvalidRgResourceId) {
        return {};
    }
    return RgBufferWriteResult{
        outBuf,
        detail::RgAccessTokenKey::make<RgBufferWriteTag>(
            m_passIndex, accessIdx, m_state->graphGen)};
}

RgIndirectBuffer ComputePassBuilder::useIndirectBuffer(RgBuffer buffer) {
    std::uint16_t accessIdx = 0u;
    RgBuffer outBuf{};
    detail::appendBufferAccess(
        *m_state,
        m_passIndex,
        buffer,
        detail::RgBufferAccessKind::IndirectRead,
        rhi::ShaderStage::Compute,
        true,
        false,
        accessIdx,
        outBuf);
    if (accessIdx == kInvalidRgResourceId) {
        return {};
    }
    return detail::RgAccessTokenKey::make<RgIndirectBufferTag>(
        m_passIndex, accessIdx, m_state->graphGen);
}

void ComputePassBuilder::readBindlessGroup(RgBindlessGroup group) {
    if (!m_state->isValidBindlessGroup(group)) {
        m_state->recordSetupError(
            core::ErrorCategory::InvalidArguments,
            "ComputePassBuilder::readBindlessGroup received an invalid or stale handle");
        return;
    }
    m_state->bindlessReads.push_back(
        detail::RgPassBindlessRead{m_passIndex, group.id, rhi::ShaderStage::Compute});
}

void ComputePassBuilder::setDebugColor(std::array<float, 4> rgba) noexcept {
    m_state->passes[m_passIndex].debugColor = rgba;
}

void ComputePassBuilder::markSideEffect() noexcept {
    m_state->passes[m_passIndex].flags |= RgPassFlags::SideEffect;
}

RgTransferTexture
TransferPassBuilder::readTexture(RgTexture texture, RgSubresourceRange subresource) {
    std::uint16_t accessIdx = 0u;
    RgTexture outTex{};
    static_cast<void>(detail::appendTextureAccess(
        *m_state,
        m_passIndex,
        texture,
        detail::RgTextureAccessKind::TransferSrc,
        rhi::ShaderStage::None,
        subresource,
        true,
        false,
        0xFFu,
        rhi::LoadOp::Load,
        rhi::StoreOp::DontCare,
        rhi::ClearColorValue{},
        rhi::ClearDepthStencilValue{},
        accessIdx,
        outTex));
    if (accessIdx == kInvalidRgResourceId) {
        return {};
    }
    return detail::RgAccessTokenKey::make<RgTransferTextureTag>(
        m_passIndex, accessIdx, m_state->graphGen);
}

RgTransferTextureWriteResult
TransferPassBuilder::writeTexture(RgTexture texture, RgSubresourceRange subresource) {
    std::uint16_t accessIdx = 0u;
    RgTexture outTex{};
    static_cast<void>(detail::appendTextureAccess(
        *m_state,
        m_passIndex,
        texture,
        detail::RgTextureAccessKind::TransferDst,
        rhi::ShaderStage::None,
        subresource,
        false,
        true,
        0xFFu,
        rhi::LoadOp::DontCare,
        rhi::StoreOp::Store,
        rhi::ClearColorValue{},
        rhi::ClearDepthStencilValue{},
        accessIdx,
        outTex));
    if (accessIdx == kInvalidRgResourceId) {
        return {};
    }
    return RgTransferTextureWriteResult{
        outTex,
        detail::RgAccessTokenKey::make<RgTransferTextureTag>(
            m_passIndex, accessIdx, m_state->graphGen)};
}

RgTransferBuffer TransferPassBuilder::readBuffer(RgBuffer buffer) {
    std::uint16_t accessIdx = 0u;
    RgBuffer outBuf{};
    detail::appendBufferAccess(
        *m_state,
        m_passIndex,
        buffer,
        detail::RgBufferAccessKind::TransferSrc,
        rhi::ShaderStage::None,
        true,
        false,
        accessIdx,
        outBuf);
    if (accessIdx == kInvalidRgResourceId) {
        return {};
    }
    return detail::RgAccessTokenKey::make<RgTransferBufferTag>(
        m_passIndex, accessIdx, m_state->graphGen);
}

RgTransferBufferWriteResult TransferPassBuilder::writeBuffer(RgBuffer buffer) {
    std::uint16_t accessIdx = 0u;
    RgBuffer outBuf{};
    detail::appendBufferAccess(
        *m_state,
        m_passIndex,
        buffer,
        detail::RgBufferAccessKind::TransferDst,
        rhi::ShaderStage::None,
        false,
        true,
        accessIdx,
        outBuf);
    if (accessIdx == kInvalidRgResourceId) {
        return {};
    }
    return RgTransferBufferWriteResult{
        outBuf,
        detail::RgAccessTokenKey::make<RgTransferBufferTag>(
            m_passIndex, accessIdx, m_state->graphGen)};
}

void TransferPassBuilder::setDebugColor(std::array<float, 4> rgba) noexcept {
    m_state->passes[m_passIndex].debugColor = rgba;
}

void TransferPassBuilder::markSideEffect() noexcept {
    m_state->passes[m_passIndex].flags |= RgPassFlags::SideEffect;
}

// ============================================================================
// Read-only compiled inspection API
// ============================================================================

bool RenderGraph::isCompiled() const noexcept {
    return m_state->compiled;
}

RgCompileStats RenderGraph::compileStats() const noexcept {
    return m_state->stats;
}

bool RenderGraph::isPassCulled(std::uint16_t passIndex) const noexcept {
    if (!m_state->compiled || passIndex >= m_state->passes.size()) {
        return true;
    }
    return m_state->passes[passIndex].culled;
}

std::span<const std::uint16_t> RenderGraph::alivePassOrder() const noexcept {
    if (!m_state->compiled) {
        return {};
    }
    return m_state->alivePassOrder;
}

rhi::ImageUsage RenderGraph::inferredImageUsage(RgTexture texture) const noexcept {
    if (!m_state->compiled || !m_state->isValidTexture(texture)) {
        return rhi::ImageUsage::None;
    }
    return m_state->textures[texture.id].inferredUsage;
}

rhi::BufferUsage RenderGraph::inferredBufferUsage(RgBuffer buffer) const noexcept {
    if (!m_state->compiled || !m_state->isValidBuffer(buffer)) {
        return rhi::BufferUsage::None;
    }
    return m_state->buffers[buffer.id].inferredUsage;
}

RgResourceLifetime RenderGraph::textureLifetime(RgTexture texture) const noexcept {
    if (!m_state->compiled || !m_state->isValidTexture(texture)) {
        return {};
    }
    return m_state->textures[texture.id].lifetime;
}

RgResourceLifetime RenderGraph::bufferLifetime(RgBuffer buffer) const noexcept {
    if (!m_state->compiled || !m_state->isValidBuffer(buffer)) {
        return {};
    }
    return m_state->buffers[buffer.id].lifetime;
}

std::span<const RgReuseSourceScope>
RenderGraph::textureReuseSources(RgTexture texture) const noexcept {
    if (!m_state->compiled || !m_state->isValidTexture(texture)) {
        return {};
    }
    const auto& tex = m_state->textures[texture.id];
    return std::span<const RgReuseSourceScope>{m_state->reuseSubresourceScopes}.subspan(
        tex.initialStateOffset, tex.subresourceCount);
}
RgReuseSourceScope RenderGraph::bufferReuseSource(RgBuffer buffer) const noexcept {
    if (!m_state->compiled || !m_state->isValidBuffer(buffer)) {
        return {};
    }
    return m_state->buffers[buffer.id].reuseSource;
}

std::span<const RgCompiledImageBarrier>
RenderGraph::passImageBarriers(std::uint16_t passIndex) const noexcept {
    if (!m_state->compiled || passIndex >= m_state->passes.size()) {
        return {};
    }
    const auto& p = m_state->passes[passIndex];
    if (p.beforeImageBarrierCount == 0u) {
        return {};
    }
    return std::span<const RgCompiledImageBarrier>(
        m_state->passImageBarriers.data() + p.beforeImageBarrierBegin, p.beforeImageBarrierCount);
}

std::span<const RgCompiledBufferBarrier>
RenderGraph::passBufferBarriers(std::uint16_t passIndex) const noexcept {
    if (!m_state->compiled || passIndex >= m_state->passes.size()) {
        return {};
    }
    const auto& p = m_state->passes[passIndex];
    if (p.beforeBufferBarrierCount == 0u) {
        return {};
    }
    return std::span<const RgCompiledBufferBarrier>(
        m_state->passBufferBarriers.data() + p.beforeBufferBarrierBegin,
        p.beforeBufferBarrierCount);
}

std::span<const RgCompiledImageBarrier> RenderGraph::epilogueImageBarriers() const noexcept {
    if (!m_state->compiled) {
        return {};
    }
    return m_state->epilogueImageBarriers;
}

std::span<const RgCompiledBufferBarrier> RenderGraph::epilogueBufferBarriers() const noexcept {
    if (!m_state->compiled) {
        return {};
    }
    return m_state->epilogueBufferBarriers;
}

} // namespace ar::render
