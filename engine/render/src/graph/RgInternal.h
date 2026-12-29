#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory_resource>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/Error.h"
#include "core/Memory.h"
#include "core/Uuid.h"
#include "render/graph/PassContext.h"
#include "render/graph/RenderGraph.h"
#include "render/graph/RenderGraphTypes.h"
#include "rhi/Binding.h"
#include "rhi/Buffer.h"
#include "rhi/CommandContext.h"
#include "rhi/Device.h"
#include "rhi/Handles.h"
#include "rhi/Image.h"
#include "rhi/Types.h"

namespace ar::render::detail {

// Exclusive internal factory capable of minting typed pass-local access tokens.
struct RgAccessTokenKey {
    template <typename Tag>
    [[nodiscard]] static constexpr RgAccessToken<Tag>
    make(std::uint16_t passId, std::uint16_t accessIndex, std::uint32_t graphGen) noexcept {
        return RgAccessToken<Tag>(passId, accessIndex, graphGen);
    }
};

enum class RgTextureAccessKind : std::uint8_t {
    SampledRead = 0u,
    StorageRead,
    StorageWrite,
    StorageReadWrite,
    ColorAttachmentWrite,
    ColorAttachmentReadWrite,
    DepthAttachmentWrite,
    DepthAttachmentReadWrite,
    DepthAttachmentReadOnly,
    TransferSrc,
    TransferDst,
};

enum class RgBufferAccessKind : std::uint8_t {
    UniformRead = 0u,
    StorageRead,
    StorageWrite,
    StorageReadWrite,
    VertexRead,
    IndexRead,
    IndirectRead,
    TransferSrc,
    TransferDst,
};

struct RgArenaDestructorNode {
    void* object = nullptr;
    void (*destroy)(void*) noexcept = nullptr;
    RgArenaDestructorNode* next = nullptr;
};

struct RgTextureRecord {
    core::NameId name{};
    std::string_view label{};
    RgTextureDesc desc{};
    bool imported = false;
    bool hasExternalExport = false;
    rhi::ImageHandle physicalImage{};
    rhi::ImageAspect primaryAspect = rhi::ImageAspect::Color;
    std::uint32_t initialStateOffset = 0u; // index into RgGraphState::initialSubresourceStates
    std::uint32_t subresourceCount = 0u;   // mipLevels * arrayLayers
    std::optional<rhi::ImageLayout> requiredFinalLayout;

    std::uint16_t currentVersion = 0u;
    rhi::ImageUsage inferredUsage = rhi::ImageUsage::None;
    RgResourceLifetime lifetime{};
};

struct RgBufferRecord {
    core::NameId name{};
    std::string_view label{};
    RgBufferDesc desc{};
    bool imported = false;
    bool hasExternalExport = false;
    rhi::BufferHandle physicalBuffer{};
    RgBufferSyncState initialState{};
    RgReuseSourceScope reuseSource{};
    std::optional<RgBufferSyncState> requiredFinalState;

    std::uint16_t currentVersion = 0u;
    rhi::BufferUsage inferredUsage = rhi::BufferUsage::None;
    RgResourceLifetime lifetime{};
};

struct RgBindlessGroupRecord {
    core::NameId name{};
    std::string_view label{};
    std::uint32_t memberOffset = 0u; // index into RgGraphState::bindlessGroupTextures
    std::uint32_t memberCount = 0u;
};

struct RgTextureAccessRecord {
    std::uint16_t passIndex = kInvalidRgResourceId;
    std::uint16_t textureId = kInvalidRgResourceId;
    std::uint16_t inputVersion = 0u;
    std::uint16_t outputVersion = 0u;
    RgTextureAccessKind kind = RgTextureAccessKind::SampledRead;
    rhi::ShaderStage stages = rhi::ShaderStage::None;
    rhi::SubresourceRange range{};
    std::uint8_t attachmentSlot = 0xFFu;
    rhi::LoadOp loadOp = rhi::LoadOp::Clear;
    rhi::StoreOp storeOp = rhi::StoreOp::Store;
    rhi::ClearColorValue clearColor{};
    rhi::ClearDepthStencilValue clearDepth{};
    bool isRead = false;
    bool isWrite = false;
    std::optional<rhi::ImageViewType> viewTypeOverride{};
};

struct RgBufferAccessRecord {
    std::uint16_t passIndex = kInvalidRgResourceId;
    std::uint16_t bufferId = kInvalidRgResourceId;
    std::uint16_t inputVersion = 0u;
    std::uint16_t outputVersion = 0u;
    RgBufferAccessKind kind = RgBufferAccessKind::StorageRead;
    rhi::ShaderStage stages = rhi::ShaderStage::None;
    bool isRead = false;
    bool isWrite = false;
};

struct RgPassBindlessRead {
    std::uint16_t passIndex = kInvalidRgResourceId;
    std::uint16_t groupId = kInvalidRgResourceId;
    rhi::ShaderStage stages = rhi::ShaderStage::Fragment;
};

struct RgPassRecord {
    core::NameId name{};
    std::string_view label{};
    RgPassType type = RgPassType::Raster;
    RgPassFlags flags = RgPassFlags::None;
    std::array<float, 4> debugColor{0.25F, 0.55F, 0.90F, 1.0F};
    std::optional<rhi::Rect2D> customRenderArea;

    const void* passData = nullptr;
    void* fnStorage = nullptr;
    void (*invokeFn)(void*, void*, const void*) = nullptr;

    std::uint32_t textureAccessBegin = 0u;
    std::uint32_t textureAccessCount = 0u;
    std::uint32_t bufferAccessBegin = 0u;
    std::uint32_t bufferAccessCount = 0u;
    std::uint32_t bindlessReadBegin = 0u;
    std::uint32_t bindlessReadCount = 0u;

    std::uint8_t colorAttachmentMask = 0u;
    bool hasDepthAttachment = false;

    bool culled = true;
    std::uint32_t aliveOrder = 0u;

    std::uint32_t beforeImageBarrierBegin = 0u;
    std::uint32_t beforeImageBarrierCount = 0u;
    std::uint32_t beforeBufferBarrierBegin = 0u;
    std::uint32_t beforeBufferBarrierCount = 0u;
};

struct RgSyncTuple {
    rhi::PipelineStage stage = rhi::PipelineStage::None;
    rhi::AccessFlags access = rhi::AccessFlags::None;
    rhi::ImageLayout layout = rhi::ImageLayout::Undefined;
};

// Arena-backed per-frame graph storage. All pmr containers are rebound to `arenaResource` on
// reset() so steady-state frame construction + compile() performs zero global heap allocations.
struct RgGraphState {
    core::FrameLinearArena* arena = nullptr;
    std::optional<core::ArenaMemoryResource> arenaResource;
    RgArenaDestructorNode* dtorHead = nullptr;
    std::uint64_t instanceId = 0u;
    std::uint32_t graphGen = 0u;
    std::size_t frameCopiedBytes = 0u;
    bool compiled = false;

    std::optional<core::Error> setupError;
    RgCompileStats stats{};
    std::weak_ptr<detail::BindingTraceState> bindingTrace{};
    bool hasBindingTrace = false;

    std::pmr::vector<RgTextureRecord> textures;
    std::pmr::vector<RgBufferRecord> buffers;
    std::pmr::vector<rhi::SubresourceState> initialSubresourceStates;
    std::pmr::vector<RgReuseSourceScope> reuseSubresourceScopes;
    std::pmr::vector<RgBindlessGroupRecord> bindlessGroups;
    std::pmr::vector<std::uint16_t> bindlessGroupTextures;

    std::pmr::vector<RgPassRecord> passes;
    std::pmr::vector<RgTextureAccessRecord> textureAccesses;
    std::pmr::vector<RgBufferAccessRecord> bufferAccesses;
    std::pmr::vector<RgPassBindlessRead> bindlessReads;
    std::pmr::vector<std::pair<std::uint16_t, std::uint16_t>> explicitDeps;

    std::pmr::vector<std::uint16_t> alivePassOrder;
    std::pmr::vector<RgCompiledImageBarrier> passImageBarriers;
    std::pmr::vector<RgCompiledBufferBarrier> passBufferBarriers;
    std::pmr::vector<RgCompiledImageBarrier> epilogueImageBarriers;
    std::pmr::vector<RgCompiledBufferBarrier> epilogueBufferBarriers;

    void destroyArenaObjects() noexcept;
    void rebindToArena(core::FrameLinearArena& newArena);
    void recordSetupError(
        core::ErrorCategory category,
        std::string message,
        core::ErrorStage stage = core::ErrorStage::Validation);
    [[nodiscard]] std::string_view internLabel(std::string_view label);

    [[nodiscard]] rhi::SubresourceRange
    expandRange(const RgTextureRecord& tex, const RgSubresourceRange& raw) const noexcept;
    [[nodiscard]] bool isValidTexture(RgTexture handle) const noexcept;
    [[nodiscard]] bool isValidBuffer(RgBuffer handle) const noexcept;
    [[nodiscard]] bool isValidBindlessGroup(RgBindlessGroup handle) const noexcept;
};

// Execution-scoped transient state borrowed by narrow Raster/Compute/Transfer contexts during
// RenderGraph::execute().
struct RgExecutionState {
    const RgGraphState* graph = nullptr;
    rhi::Device* device = nullptr;
    rhi::CommandContext* cmd = nullptr;
    TransientBindingCache* bindingCache = nullptr;
    std::shared_ptr<detail::BindingTraceState> bindingTrace{};

    std::pmr::vector<rhi::ImageHandle> resolvedImages;
    std::pmr::vector<rhi::BufferHandle> resolvedBuffers;
    std::pmr::vector<rhi::ImageLayout> accessResolvedLayouts;

    std::optional<core::Error> recordError;

    [[nodiscard]] const RgTextureAccessRecord* resolveTextureAccess(
        std::uint16_t passIndex, std::uint16_t accessIndex, std::uint32_t graphGen);
    [[nodiscard]] const RgBufferAccessRecord*
    resolveBufferAccess(std::uint16_t passIndex, std::uint16_t accessIndex, std::uint32_t graphGen);
    [[nodiscard]] std::uint32_t
    resolveTextureBindlessSlot(const RgTextureAccessRecord& access, rhi::BindlessKind kind);
    [[nodiscard]] std::uint32_t
    resolveBufferBindlessSlot(const RgBufferAccessRecord& access, rhi::BindlessKind kind);
    [[nodiscard]] BindingTraceEntry buildTextureTraceEntry(
        const RgTextureAccessRecord& access,
        rhi::BindlessKind kind,
        std::string_view fieldName,
        std::string_view resourceUsage,
        std::string_view debugAlias) const;
    [[nodiscard]] BindingTraceEntry buildBufferTraceEntry(
        const RgBufferAccessRecord& access,
        rhi::BindlessKind kind,
        std::string_view fieldName,
        std::string_view resourceUsage,
        std::string_view debugAlias) const;
    [[nodiscard]] BindingTraceEntry buildSamplerTraceEntry(
        std::uint32_t samplerSlot,
        std::string_view fieldName,
        std::string_view resourceUsage,
        std::string_view debugAlias) const;
    [[nodiscard]] rhi::BufferView resolveBufferView(const RgBufferAccessRecord& access);
    [[nodiscard]] std::uint64_t resolveBufferDeviceAddress(const RgBufferAccessRecord& access);
    void failRecord(core::ErrorCategory category, std::string message);
};

[[nodiscard]] RgSyncTuple
textureAccessSync(RgTextureAccessKind kind, rhi::ShaderStage stages) noexcept;
[[nodiscard]] rhi::ImageUsage textureAccessImageUsage(RgTextureAccessKind kind) noexcept;
[[nodiscard]] RgBufferSyncState
bufferAccessSync(RgBufferAccessKind kind, rhi::ShaderStage stages) noexcept;
[[nodiscard]] rhi::BufferUsage bufferAccessBufferUsage(RgBufferAccessKind kind) noexcept;
[[nodiscard]] bool isWriteAccessFlags(rhi::AccessFlags flags) noexcept;

} // namespace ar::render::detail
