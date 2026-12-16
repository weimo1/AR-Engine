#include "graph/RgInternal.h"

#include <algorithm>
#include <array>
#include <bit>
#include <limits>
#include <string>
#include <utility>

namespace ar::render {

namespace detail {

namespace {

rhi::PipelineStage shaderStageToPipelineStage(rhi::ShaderStage stages) noexcept {
    rhi::PipelineStage out = rhi::PipelineStage::None;
    if (core::hasAny(stages, rhi::ShaderStage::Vertex)) {
        out |= rhi::PipelineStage::VertexShader;
    }
    if (core::hasAny(stages, rhi::ShaderStage::Fragment)) {
        out |= rhi::PipelineStage::FragmentShader;
    }
    if (core::hasAny(stages, rhi::ShaderStage::Compute)) {
        out |= rhi::PipelineStage::ComputeShader;
    }
    return out != rhi::PipelineStage::None ? out : rhi::PipelineStage::FragmentShader;
}

rhi::PipelineStage finalLayoutToStage(rhi::ImageLayout layout) noexcept {
    switch (layout) {
    case rhi::ImageLayout::PresentSrc:
        return rhi::PipelineStage::BottomOfPipe;
    case rhi::ImageLayout::ShaderReadOnly:
        return rhi::PipelineStage::FragmentShader | rhi::PipelineStage::ComputeShader;
    case rhi::ImageLayout::DepthStencilReadOnly:
        return rhi::PipelineStage::EarlyFragmentTests | rhi::PipelineStage::FragmentShader;
    case rhi::ImageLayout::ColorAttachment:
        return rhi::PipelineStage::ColorAttachmentOutput;
    case rhi::ImageLayout::DepthStencilAttachment:
        return rhi::PipelineStage::EarlyFragmentTests | rhi::PipelineStage::LateFragmentTests;
    case rhi::ImageLayout::TransferSrc:
    case rhi::ImageLayout::TransferDst:
        return rhi::PipelineStage::Transfer;
    case rhi::ImageLayout::General:
        return rhi::PipelineStage::ComputeShader;
    case rhi::ImageLayout::Undefined:
    default:
        return rhi::PipelineStage::BottomOfPipe;
    }
}

rhi::AccessFlags finalLayoutToAccess(rhi::ImageLayout layout) noexcept {
    switch (layout) {
    case rhi::ImageLayout::PresentSrc:
        return rhi::AccessFlags::None;
    case rhi::ImageLayout::ShaderReadOnly:
        return rhi::AccessFlags::ShaderSampledRead;
    case rhi::ImageLayout::DepthStencilReadOnly:
        return rhi::AccessFlags::DepthStencilAttachmentRead | rhi::AccessFlags::ShaderSampledRead;
    case rhi::ImageLayout::ColorAttachment:
        return rhi::AccessFlags::ColorAttachmentRead | rhi::AccessFlags::ColorAttachmentWrite;
    case rhi::ImageLayout::DepthStencilAttachment:
        return rhi::AccessFlags::DepthStencilAttachmentRead |
               rhi::AccessFlags::DepthStencilAttachmentWrite;
    case rhi::ImageLayout::TransferSrc:
        return rhi::AccessFlags::TransferRead;
    case rhi::ImageLayout::TransferDst:
        return rhi::AccessFlags::TransferWrite;
    case rhi::ImageLayout::General:
        return rhi::AccessFlags::ShaderStorageRead | rhi::AccessFlags::ShaderStorageWrite;
    case rhi::ImageLayout::Undefined:
    default:
        return rhi::AccessFlags::None;
    }
}

core::Error compileError(core::ErrorCategory cat, std::string msg) {
    return core::Error{cat, core::ErrorStage::Validation, std::move(msg)};
}

std::string nameText(std::string_view label, core::NameId id, std::uint32_t index) {
    if (!label.empty()) {
        return std::string(label);
    }
    if (id.valid()) {
        return "0x" + std::to_string(id.value);
    }
    return "#" + std::to_string(index);
}

void pushCoalescedImageBarrier(
    std::pmr::vector<RgCompiledImageBarrier>& out, const RgCompiledImageBarrier& b) {
    if (!out.empty()) {
        auto& prev = out.back();
        const bool sameMeta =
            prev.textureId == b.textureId && prev.physicalImage == b.physicalImage &&
            prev.range.aspectMask == b.range.aspectMask && prev.oldLayout == b.oldLayout &&
            prev.newLayout == b.newLayout && prev.srcStage == b.srcStage &&
            prev.srcAccess == b.srcAccess && prev.dstStage == b.dstStage &&
            prev.dstAccess == b.dstAccess && prev.discardContents == b.discardContents;
        if (sameMeta) {
            if (prev.range.baseMipLevel == b.range.baseMipLevel &&
                prev.range.levelCount == b.range.levelCount &&
                prev.range.baseArrayLayer + prev.range.layerCount == b.range.baseArrayLayer) {
                prev.range.layerCount += b.range.layerCount;
                return;
            }
            if (prev.range.baseArrayLayer == b.range.baseArrayLayer &&
                prev.range.layerCount == b.range.layerCount &&
                prev.range.baseMipLevel + prev.range.levelCount == b.range.baseMipLevel) {
                prev.range.levelCount += b.range.levelCount;
                return;
            }
        }
    }
    out.push_back(b);
}

struct Edge {
    std::uint16_t from = 0u;
    std::uint16_t to = 0u;
    bool dataDependency = false;
};

void addUniqueEdge(std::pmr::vector<Edge>& edges, std::uint16_t from, std::uint16_t to, bool data) {
    if (from == to) {
        return;
    }
    for (auto& e : edges) {
        if (e.from == from && e.to == to) {
            e.dataDependency = e.dataDependency || data;
            return;
        }
    }
    edges.push_back(Edge{from, to, data});
}

// Visibility provenance is distinct from the WAR/reuse frontier. A prior write remains
// relevant when a new reader scope appears, even after an earlier reader consumed it.
struct WriteVisibility {
    rhi::PipelineStage stages = rhi::PipelineStage::None;
    rhi::AccessFlags access = rhi::AccessFlags::None;
    rhi::PipelineStage visibleStages = rhi::PipelineStage::None;
    // Each access bit has its own set of destination stages. Independent unions would
    // incorrectly infer (Fragment,StorageRead) from (Fragment,UniformRead)+(Vertex,StorageRead).
    static constexpr auto kAccessBits =
        std::bit_width(static_cast<std::uint64_t>(rhi::AccessFlags::MemoryWrite));
    std::array<rhi::PipelineStage, kAccessBits> visibleByAccess{};
    bool extends(rhi::PipelineStage nextStage, rhi::AccessFlags nextAccess) const noexcept {
        if (stages == rhi::PipelineStage::None) {
            return false;
        }
        if ((nextStage & visibleStages) != nextStage) {
            return true;
        }
        auto remaining = static_cast<std::uint64_t>(nextAccess);
        while (remaining != 0u) {
            const auto bit = static_cast<std::size_t>(std::countr_zero(remaining));
            // Future access bits conservatively require a dependency until tracked here.
            if (bit >= visibleByAccess.size() || (nextStage & visibleByAccess[bit]) != nextStage) {
                return true;
            }
            remaining &= remaining - 1u;
        }
        return false;
    }
    void read(rhi::PipelineStage stage, rhi::AccessFlags flags) noexcept {
        visibleStages |= stage;
        auto remaining = static_cast<std::uint64_t>(flags);
        while (remaining != 0u) {
            const auto bit = static_cast<std::size_t>(std::countr_zero(remaining));
            if (bit < visibleByAccess.size()) {
                visibleByAccess[bit] |= stage;
            }
            remaining &= remaining - 1u;
        }
    }
    void write(rhi::PipelineStage stage, rhi::AccessFlags flags, bool preserves) noexcept {
        stages = preserves ? stages | stage : stage;
        access = preserves ? access | flags : flags;
        visibleStages = rhi::PipelineStage::None;
        visibleByAccess.fill(rhi::PipelineStage::None);
    }
};

struct SubStateTrack {
    WriteVisibility visibility{};
    rhi::ImageLayout layout = rhi::ImageLayout::Undefined;
    rhi::PipelineStage lastWriteStage = rhi::PipelineStage::None;
    rhi::AccessFlags lastWriteAccess = rhi::AccessFlags::None;
    rhi::PipelineStage readStages = rhi::PipelineStage::None;
    std::uint16_t lastWriterPass = kInvalidRgResourceId;
    bool initialized = false;
};

struct BufStateTrack {
    WriteVisibility visibility{};
    rhi::PipelineStage lastWriteStage = rhi::PipelineStage::None;
    rhi::AccessFlags lastWriteAccess = rhi::AccessFlags::None;
    rhi::PipelineStage readStages = rhi::PipelineStage::None;
    std::uint16_t lastWriterPass = kInvalidRgResourceId;
    bool initialized = false;
};

} // namespace

bool isWriteAccessFlags(rhi::AccessFlags flags) noexcept {
    constexpr rhi::AccessFlags kWriteMask =
        rhi::AccessFlags::ShaderWrite | rhi::AccessFlags::ShaderStorageWrite |
        rhi::AccessFlags::ColorAttachmentWrite | rhi::AccessFlags::DepthStencilAttachmentWrite |
        rhi::AccessFlags::TransferWrite | rhi::AccessFlags::HostWrite |
        rhi::AccessFlags::MemoryWrite;
    return core::hasAny(flags, kWriteMask);
}

RgSyncTuple textureAccessSync(RgTextureAccessKind kind, rhi::ShaderStage stages) noexcept {
    switch (kind) {
    case RgTextureAccessKind::SampledRead:
        return {
            shaderStageToPipelineStage(stages),
            rhi::AccessFlags::ShaderSampledRead,
            rhi::ImageLayout::ShaderReadOnly};
    case RgTextureAccessKind::StorageRead:
        return {
            rhi::PipelineStage::ComputeShader,
            rhi::AccessFlags::ShaderStorageRead,
            rhi::ImageLayout::General};
    case RgTextureAccessKind::StorageWrite:
        return {
            rhi::PipelineStage::ComputeShader,
            rhi::AccessFlags::ShaderStorageWrite,
            rhi::ImageLayout::General};
    case RgTextureAccessKind::StorageReadWrite:
        return {
            rhi::PipelineStage::ComputeShader,
            rhi::AccessFlags::ShaderStorageRead | rhi::AccessFlags::ShaderStorageWrite,
            rhi::ImageLayout::General};
    case RgTextureAccessKind::ColorAttachmentWrite:
        return {
            rhi::PipelineStage::ColorAttachmentOutput,
            rhi::AccessFlags::ColorAttachmentWrite,
            rhi::ImageLayout::ColorAttachment};
    case RgTextureAccessKind::ColorAttachmentReadWrite:
        return {
            rhi::PipelineStage::ColorAttachmentOutput,
            rhi::AccessFlags::ColorAttachmentRead | rhi::AccessFlags::ColorAttachmentWrite,
            rhi::ImageLayout::ColorAttachment};
    case RgTextureAccessKind::DepthAttachmentWrite:
        return {
            rhi::PipelineStage::EarlyFragmentTests | rhi::PipelineStage::LateFragmentTests,
            rhi::AccessFlags::DepthStencilAttachmentWrite,
            rhi::ImageLayout::DepthStencilAttachment};
    case RgTextureAccessKind::DepthAttachmentReadWrite:
        return {
            rhi::PipelineStage::EarlyFragmentTests | rhi::PipelineStage::LateFragmentTests,
            rhi::AccessFlags::DepthStencilAttachmentRead |
                rhi::AccessFlags::DepthStencilAttachmentWrite,
            rhi::ImageLayout::DepthStencilAttachment};
    case RgTextureAccessKind::DepthAttachmentReadOnly:
        return {
            rhi::PipelineStage::EarlyFragmentTests | rhi::PipelineStage::LateFragmentTests,
            rhi::AccessFlags::DepthStencilAttachmentRead,
            rhi::ImageLayout::DepthStencilReadOnly};
    case RgTextureAccessKind::TransferSrc:
        return {
            rhi::PipelineStage::Transfer,
            rhi::AccessFlags::TransferRead,
            rhi::ImageLayout::TransferSrc};
    case RgTextureAccessKind::TransferDst:
        return {
            rhi::PipelineStage::Transfer,
            rhi::AccessFlags::TransferWrite,
            rhi::ImageLayout::TransferDst};
    default:
        return {};
    }
}

rhi::ImageUsage textureAccessImageUsage(RgTextureAccessKind kind) noexcept {
    switch (kind) {
    case RgTextureAccessKind::SampledRead:
        return rhi::ImageUsage::Sampled;
    case RgTextureAccessKind::StorageRead:
    case RgTextureAccessKind::StorageWrite:
    case RgTextureAccessKind::StorageReadWrite:
        return rhi::ImageUsage::Storage;
    case RgTextureAccessKind::ColorAttachmentWrite:
    case RgTextureAccessKind::ColorAttachmentReadWrite:
        return rhi::ImageUsage::ColorAttachment;
    case RgTextureAccessKind::DepthAttachmentWrite:
    case RgTextureAccessKind::DepthAttachmentReadWrite:
    case RgTextureAccessKind::DepthAttachmentReadOnly:
        return rhi::ImageUsage::DepthStencilAttachment;
    case RgTextureAccessKind::TransferSrc:
        return rhi::ImageUsage::TransferSrc;
    case RgTextureAccessKind::TransferDst:
        return rhi::ImageUsage::TransferDst;
    default:
        return rhi::ImageUsage::None;
    }
}

RgBufferSyncState bufferAccessSync(RgBufferAccessKind kind, rhi::ShaderStage stages) noexcept {
    switch (kind) {
    case RgBufferAccessKind::UniformRead:
        return {shaderStageToPipelineStage(stages), rhi::AccessFlags::UniformRead};
    case RgBufferAccessKind::StorageRead:
        return {shaderStageToPipelineStage(stages), rhi::AccessFlags::ShaderStorageRead};
    case RgBufferAccessKind::StorageWrite:
        return {shaderStageToPipelineStage(stages), rhi::AccessFlags::ShaderStorageWrite};
    case RgBufferAccessKind::StorageReadWrite:
        return {
            shaderStageToPipelineStage(stages),
            rhi::AccessFlags::ShaderStorageRead | rhi::AccessFlags::ShaderStorageWrite};
    case RgBufferAccessKind::VertexRead:
        return {rhi::PipelineStage::VertexInput, rhi::AccessFlags::VertexAttributeRead};
    case RgBufferAccessKind::IndexRead:
        return {rhi::PipelineStage::VertexInput, rhi::AccessFlags::IndexRead};
    case RgBufferAccessKind::IndirectRead:
        return {rhi::PipelineStage::DrawIndirect, rhi::AccessFlags::IndirectCommandRead};
    case RgBufferAccessKind::TransferSrc:
        return {rhi::PipelineStage::Transfer, rhi::AccessFlags::TransferRead};
    case RgBufferAccessKind::TransferDst:
        return {rhi::PipelineStage::Transfer, rhi::AccessFlags::TransferWrite};
    default:
        return {};
    }
}

rhi::BufferUsage bufferAccessBufferUsage(RgBufferAccessKind kind) noexcept {
    switch (kind) {
    case RgBufferAccessKind::UniformRead:
        return rhi::BufferUsage::UniformBuffer;
    case RgBufferAccessKind::StorageRead:
    case RgBufferAccessKind::StorageWrite:
    case RgBufferAccessKind::StorageReadWrite:
        return rhi::BufferUsage::StorageBuffer;
    case RgBufferAccessKind::VertexRead:
        return rhi::BufferUsage::VertexBuffer;
    case RgBufferAccessKind::IndexRead:
        return rhi::BufferUsage::IndexBuffer;
    case RgBufferAccessKind::IndirectRead:
        return rhi::BufferUsage::IndirectBuffer;
    case RgBufferAccessKind::TransferSrc:
        return rhi::BufferUsage::TransferSrc;
    case RgBufferAccessKind::TransferDst:
        return rhi::BufferUsage::TransferDst;
    default:
        return rhi::BufferUsage::None;
    }
}

} // namespace detail

std::expected<RgCompileStats, core::Error> RenderGraph::compile() {
    auto& st = *m_state;
    if (st.arena == nullptr || !st.arenaResource.has_value()) {
        return std::unexpected(
            detail::compileError(
                core::ErrorCategory::InvalidState,
                "RenderGraph::compile called before RenderGraph::reset()"));
    }
    if (st.setupError.has_value()) {
        return std::unexpected(*st.setupError);
    }

    st.compiled = false;
    st.alivePassOrder.clear();
    st.passImageBarriers.clear();
    st.passBufferBarriers.clear();
    st.epilogueImageBarriers.clear();
    st.epilogueBufferBarriers.clear();

    std::pmr::memory_resource* mr = &*st.arenaResource;
    const std::size_t passCount = st.passes.size();
    const std::size_t texCount = st.textures.size();
    const std::size_t bufCount = st.buffers.size();
    const std::size_t totalSubresources = st.initialSubresourceStates.size();

    // ------------------------------------------------------------------------
    // Step 1: Validate per-pass subresource conflicts, attachment dimensions,
    //         and build dependency DAG edges (RAW / WAR / WAW + explicit deps).
    // ------------------------------------------------------------------------
    std::pmr::vector<detail::Edge> edges(mr);
    edges.reserve(st.textureAccesses.size() + st.bufferAccesses.size() + st.explicitDeps.size());

    for (const auto& [prod, cons] : st.explicitDeps) {
        if (prod == cons) {
            return std::unexpected(
                detail::compileError(
                    core::ErrorCategory::InvalidState,
                    "RenderGraph dependency cycle: self-dependency on pass " +
                        detail::nameText(st.passes[prod].label, st.passes[prod].name, prod)));
        }
        detail::addUniqueEdge(edges, prod, cons, true);
    }

    // Track last writer and ALL active readers per subresource / buffer during declaration scan
    // (arena-allocated linked list keeps steady-state zero-heap while preventing missed WAR edges).
    struct ActiveReaderNode {
        std::uint16_t passId = kInvalidRgResourceId;
        std::uint32_t next = UINT32_MAX;
    };
    std::pmr::vector<ActiveReaderNode> readerNodes(mr);
    readerNodes.reserve(totalSubresources + bufCount + 64u);
    auto pushActiveReader = [&](std::pmr::vector<std::uint32_t>& heads,
                                std::size_t idx,
                                std::uint16_t passId) {
        const std::uint32_t head = heads[idx];
        if (head != UINT32_MAX && readerNodes[head].passId == passId) {
            return;
        }
        const auto nodeIdx = static_cast<std::uint32_t>(readerNodes.size());
        readerNodes.push_back(ActiveReaderNode{passId, head});
        heads[idx] = nodeIdx;
    };
    auto addWarEdgesFromReaders =
        [&](const std::pmr::vector<std::uint32_t>& heads, std::size_t idx, std::uint16_t writer) {
            for (std::uint32_t cur = heads[idx]; cur != UINT32_MAX; cur = readerNodes[cur].next) {
                if (readerNodes[cur].passId != writer) {
                    detail::addUniqueEdge(edges, readerNodes[cur].passId, writer, false);
                }
            }
        };

    std::pmr::vector<std::uint16_t> subLastWriter(totalSubresources, kInvalidRgResourceId, mr);
    std::pmr::vector<std::uint8_t> subInitialized(totalSubresources, 0u, mr);
    std::pmr::vector<std::uint32_t> subReadersHead(totalSubresources, UINT32_MAX, mr);
    for (std::size_t t = 0u; t < texCount; ++t) {
        const auto& tex = st.textures[t];
        if (tex.imported) {
            for (std::uint32_t s = 0u; s < tex.subresourceCount; ++s) {
                const auto& init = st.initialSubresourceStates[tex.initialStateOffset + s];
                if (init.layout != rhi::ImageLayout::Undefined) {
                    subInitialized[tex.initialStateOffset + s] = 1u;
                }
            }
        }
    }

    std::pmr::vector<std::uint16_t> bufLastWriter(bufCount, kInvalidRgResourceId, mr);
    std::pmr::vector<std::uint8_t> bufInitialized(bufCount, 0u, mr);
    std::pmr::vector<std::uint32_t> bufReadersHead(bufCount, UINT32_MAX, mr);
    for (std::size_t b = 0u; b < bufCount; ++b) {
        if (st.buffers[b].imported) {
            bufInitialized[b] = 1u;
        }
    }

    // Per-pass scratch markers to detect intra-pass conflicts in O(accesses).
    std::pmr::vector<std::uint8_t> passSubMask(
        totalSubresources, 0u, mr); // bit0=read, bit1=write, bit2=depthRO
    std::pmr::vector<std::uint32_t> passSubTouched(mr);
    passSubTouched.reserve(32u);
    std::pmr::vector<std::uint8_t> passBufMask(bufCount, 0u, mr); // bit0=read, bit1=write
    std::pmr::vector<std::uint16_t> passBufTouched(mr);
    passBufTouched.reserve(16u);

    for (std::uint16_t p = 0u; p < static_cast<std::uint16_t>(passCount); ++p) {
        const auto& pass = st.passes[p];
        passSubTouched.clear();
        passBufTouched.clear();

        if (pass.colorAttachmentMask != 0u) {
            const std::uint8_t m = pass.colorAttachmentMask;
            if ((m & static_cast<std::uint8_t>(m + 1u)) != 0u) {
                return std::unexpected(
                    detail::compileError(
                        core::ErrorCategory::InvalidArguments,
                        "RenderGraph pass '" + detail::nameText(pass.label, pass.name, p) +
                            "' has non-contiguous color attachment slots"));
            }
        }

        bool hasAttExtent = false;
        rhi::Extent2D attExtent{};

        for (std::uint32_t i = 0u; i < pass.textureAccessCount; ++i) {
            const auto& acc = st.textureAccesses[pass.textureAccessBegin + i];
            const auto& tex = st.textures[acc.textureId];

            if (acc.attachmentSlot != 0xFFu) {
                const std::uint32_t mipW = (std::max)(1u, tex.desc.width >> acc.range.baseMipLevel);
                const std::uint32_t mipH =
                    (std::max)(1u, tex.desc.height >> acc.range.baseMipLevel);
                if (!hasAttExtent) {
                    attExtent = {mipW, mipH};
                    hasAttExtent = true;
                } else if (attExtent.width != mipW || attExtent.height != mipH) {
                    return std::unexpected(
                        detail::compileError(
                            core::ErrorCategory::InvalidArguments,
                            "RenderGraph pass '" + detail::nameText(pass.label, pass.name, p) +
                                "' attachment '" +
                                detail::nameText(tex.label, tex.name, acc.textureId) +
                                "' dimensions do not match other attachments"));
                }
            }

            const bool isDepthRO =
                (acc.kind == detail::RgTextureAccessKind::DepthAttachmentReadOnly);
            const std::uint8_t accBit = static_cast<std::uint8_t>(
                (acc.isRead ? 1u : 0u) | (acc.isWrite ? 2u : 0u) | (isDepthRO ? 4u : 0u));

            for (std::uint32_t m = 0u; m < acc.range.levelCount; ++m) {
                for (std::uint32_t l = 0u; l < acc.range.layerCount; ++l) {
                    const std::uint32_t subIdx =
                        tex.initialStateOffset +
                        (acc.range.baseMipLevel + m) * tex.desc.arrayLayers +
                        (acc.range.baseArrayLayer + l);

                    const std::uint8_t prevMask = passSubMask[subIdx];
                    if (prevMask == 0u) {
                        passSubTouched.push_back(subIdx);
                    } else {
                        const bool conflictWrite = ((prevMask & 2u) != 0u) || ((accBit & 2u) != 0u);
                        if (conflictWrite) {
                            return std::unexpected(
                                detail::compileError(
                                    core::ErrorCategory::InvalidArguments,
                                    "RenderGraph pass '" +
                                        detail::nameText(pass.label, pass.name, p) +
                                        "' has conflicting accesses on texture '" +
                                        detail::nameText(tex.label, tex.name, acc.textureId) +
                                        "'"));
                        }
                    }
                    passSubMask[subIdx] |= accBit;

                    if (acc.isRead && subInitialized[subIdx] == 0u) {
                        return std::unexpected(
                            detail::compileError(
                                core::ErrorCategory::InvalidState,
                                "RenderGraph pass '" + detail::nameText(pass.label, pass.name, p) +
                                    "' reads uninitialized transient texture '" +
                                    detail::nameText(tex.label, tex.name, acc.textureId) + "'"));
                    }
                    if (acc.isRead && subLastWriter[subIdx] != kInvalidRgResourceId) {
                        detail::addUniqueEdge(edges, subLastWriter[subIdx], p, true);
                    }
                    if (acc.isWrite) {
                        if (subLastWriter[subIdx] != kInvalidRgResourceId) {
                            detail::addUniqueEdge(edges, subLastWriter[subIdx], p, acc.isRead);
                        }
                        addWarEdgesFromReaders(subReadersHead, subIdx, p);
                    }
                }
            }
        }

        // Bindless read groups add read dependencies on all member textures.
        for (std::uint32_t i = 0u; i < pass.bindlessReadCount; ++i) {
            const auto& br = st.bindlessReads[pass.bindlessReadBegin + i];
            const auto& grp = st.bindlessGroups[br.groupId];
            for (std::uint32_t m = 0u; m < grp.memberCount; ++m) {
                const std::uint16_t texId = st.bindlessGroupTextures[grp.memberOffset + m];
                const auto& tex = st.textures[texId];
                for (std::uint32_t s = 0u; s < tex.subresourceCount; ++s) {
                    const std::uint32_t subIdx = tex.initialStateOffset + s;
                    if (subInitialized[subIdx] == 0u) {
                        return std::unexpected(
                            detail::compileError(
                                core::ErrorCategory::InvalidState,
                                "RenderGraph pass '" + detail::nameText(pass.label, pass.name, p) +
                                    "' reads uninitialized texture inside bindless group '" +
                                    detail::nameText(grp.label, grp.name, br.groupId) + "'"));
                    }
                    if ((passSubMask[subIdx] & 2u) != 0u) {
                        return std::unexpected(
                            detail::compileError(
                                core::ErrorCategory::InvalidArguments,
                                "RenderGraph pass '" + detail::nameText(pass.label, pass.name, p) +
                                    "' writes a texture also read via bindless group '" +
                                    detail::nameText(grp.label, grp.name, br.groupId) + "'"));
                    }
                    if (subLastWriter[subIdx] != kInvalidRgResourceId) {
                        detail::addUniqueEdge(edges, subLastWriter[subIdx], p, true);
                    }
                    pushActiveReader(subReadersHead, subIdx, p);
                }
            }
        }

        // Commit texture subresource reader/writer updates for pass `p`.
        for (std::uint32_t i = 0u; i < pass.textureAccessCount; ++i) {
            const auto& acc = st.textureAccesses[pass.textureAccessBegin + i];
            const auto& tex = st.textures[acc.textureId];
            for (std::uint32_t m = 0u; m < acc.range.levelCount; ++m) {
                for (std::uint32_t l = 0u; l < acc.range.layerCount; ++l) {
                    const std::uint32_t subIdx =
                        tex.initialStateOffset +
                        (acc.range.baseMipLevel + m) * tex.desc.arrayLayers +
                        (acc.range.baseArrayLayer + l);
                    if (acc.isWrite) {
                        subLastWriter[subIdx] = p;
                        subReadersHead[subIdx] = UINT32_MAX;
                        subInitialized[subIdx] = 1u;
                    } else if (acc.isRead) {
                        pushActiveReader(subReadersHead, subIdx, p);
                    }
                }
            }
        }
        for (const std::uint32_t subIdx : passSubTouched) {
            passSubMask[subIdx] = 0u;
        }

        // Buffer accesses for pass `p`.
        for (std::uint32_t i = 0u; i < pass.bufferAccessCount; ++i) {
            const auto& acc = st.bufferAccesses[pass.bufferAccessBegin + i];
            const auto& buf = st.buffers[acc.bufferId];
            const std::uint8_t accBit =
                static_cast<std::uint8_t>((acc.isRead ? 1u : 0u) | (acc.isWrite ? 2u : 0u));

            const std::uint8_t prevMask = passBufMask[acc.bufferId];
            if (prevMask == 0u) {
                passBufTouched.push_back(acc.bufferId);
            } else if (((prevMask & 2u) != 0u) || ((accBit & 2u) != 0u)) {
                return std::unexpected(
                    detail::compileError(
                        core::ErrorCategory::InvalidArguments,
                        "RenderGraph pass '" + detail::nameText(pass.label, pass.name, p) +
                            "' has conflicting accesses on buffer '" +
                            detail::nameText(buf.label, buf.name, acc.bufferId) + "'"));
            }
            passBufMask[acc.bufferId] |= accBit;

            if (acc.isRead && bufInitialized[acc.bufferId] == 0u) {
                return std::unexpected(
                    detail::compileError(
                        core::ErrorCategory::InvalidState,
                        "RenderGraph pass '" + detail::nameText(pass.label, pass.name, p) +
                            "' reads uninitialized transient buffer '" +
                            detail::nameText(buf.label, buf.name, acc.bufferId) + "'"));
            }
            if (acc.isRead && bufLastWriter[acc.bufferId] != kInvalidRgResourceId) {
                detail::addUniqueEdge(edges, bufLastWriter[acc.bufferId], p, true);
            }
            if (acc.isWrite) {
                if (bufLastWriter[acc.bufferId] != kInvalidRgResourceId) {
                    detail::addUniqueEdge(edges, bufLastWriter[acc.bufferId], p, acc.isRead);
                }
                addWarEdgesFromReaders(bufReadersHead, acc.bufferId, p);
            }
        }
        for (std::uint32_t i = 0u; i < pass.bufferAccessCount; ++i) {
            const auto& acc = st.bufferAccesses[pass.bufferAccessBegin + i];
            if (acc.isWrite) {
                bufLastWriter[acc.bufferId] = p;
                bufReadersHead[acc.bufferId] = UINT32_MAX;
                bufInitialized[acc.bufferId] = 1u;
            } else if (acc.isRead) {
                pushActiveReader(bufReadersHead, acc.bufferId, p);
            }
        }
        for (const std::uint16_t bId : passBufTouched) {
            passBufMask[bId] = 0u;
        }
    }

    // ------------------------------------------------------------------------
    // Step 2: Deterministic Kahn topological sort + cycle detection.
    // ------------------------------------------------------------------------
    std::pmr::vector<std::uint32_t> indegree(passCount, 0u, mr);
    for (const auto& e : edges) {
        ++indegree[e.to];
    }
    std::pmr::vector<std::uint16_t> topoOrder(mr);
    topoOrder.reserve(passCount);
    std::pmr::vector<std::uint8_t> emitted(passCount, 0u, mr);
    for (std::size_t step = 0u; step < passCount; ++step) {
        std::uint16_t nextPass = kInvalidRgResourceId;
        for (std::uint16_t p = 0u; p < static_cast<std::uint16_t>(passCount); ++p) {
            if (emitted[p] == 0u && indegree[p] == 0u) {
                nextPass = p;
                break;
            }
        }
        if (nextPass == kInvalidRgResourceId) {
            for (std::uint16_t p = 0u; p < static_cast<std::uint16_t>(passCount); ++p) {
                if (emitted[p] == 0u) {
                    return std::unexpected(
                        detail::compileError(
                            core::ErrorCategory::InvalidState,
                            "RenderGraph dependency cycle detected involving pass '" +
                                detail::nameText(st.passes[p].label, st.passes[p].name, p) + "'"));
                }
            }
        }
        emitted[nextPass] = 1u;
        topoOrder.push_back(nextPass);
        for (const auto& e : edges) {
            if (e.from == nextPass && indegree[e.to] > 0u) {
                --indegree[e.to];
            }
        }
    }

    // ------------------------------------------------------------------------
    // Step 3: Reverse reachability dead-pass culling along data-consumption edges.
    // ------------------------------------------------------------------------
    std::pmr::vector<std::uint8_t> passAlive(passCount, 0u, mr);
    std::pmr::vector<std::uint16_t> workQueue(mr);
    workQueue.reserve(passCount);

    auto markRoot = [&](std::uint16_t passId) {
        if (passId < passCount && passAlive[passId] == 0u) {
            passAlive[passId] = 1u;
            workQueue.push_back(passId);
        }
    };

    for (std::uint16_t p = 0u; p < static_cast<std::uint16_t>(passCount); ++p) {
        if (core::hasAny(st.passes[p].flags, RgPassFlags::SideEffect)) {
            markRoot(p);
        }
    }
    for (std::size_t t = 0u; t < texCount; ++t) {
        const auto& tex = st.textures[t];
        if (!tex.hasExternalExport) {
            continue;
        }
        for (std::uint32_t s = 0u; s < tex.subresourceCount; ++s) {
            const std::uint16_t writer = subLastWriter[tex.initialStateOffset + s];
            if (writer != kInvalidRgResourceId) {
                markRoot(writer);
            }
        }
    }
    for (std::size_t b = 0u; b < bufCount; ++b) {
        if (!st.buffers[b].hasExternalExport) {
            continue;
        }
        if (bufLastWriter[b] != kInvalidRgResourceId) {
            markRoot(bufLastWriter[b]);
        }
    }

    std::size_t qHead = 0u;
    while (qHead < workQueue.size()) {
        const std::uint16_t consumer = workQueue[qHead++];
        for (const auto& e : edges) {
            if (e.to == consumer && e.dataDependency && passAlive[e.from] == 0u) {
                passAlive[e.from] = 1u;
                workQueue.push_back(e.from);
            }
        }
    }

    for (auto& pass : st.passes) {
        pass.culled = true;
        pass.aliveOrder = 0u;
        pass.beforeImageBarrierBegin = 0u;
        pass.beforeImageBarrierCount = 0u;
        pass.beforeBufferBarrierBegin = 0u;
        pass.beforeBufferBarrierCount = 0u;
    }
    for (const std::uint16_t p : topoOrder) {
        if (passAlive[p] != 0u) {
            const auto order = static_cast<std::uint32_t>(st.alivePassOrder.size());
            st.passes[p].culled = false;
            st.passes[p].aliveOrder = order;
            st.alivePassOrder.push_back(p);
        }
    }

    // ------------------------------------------------------------------------
    // Step 4: Usage inference & physical resource lifetime intervals.
    // ------------------------------------------------------------------------
    for (auto& tex : st.textures) {
        tex.inferredUsage = rhi::ImageUsage::None;
        tex.lifetime = {};
    }
    for (auto& buf : st.buffers) {
        buf.inferredUsage = rhi::BufferUsage::None;
        buf.lifetime = {};
    }

    auto touchTexLifetime = [&](std::uint16_t texId, std::uint32_t order) {
        auto& lt = st.textures[texId].lifetime;
        if (!lt.alive) {
            lt.alive = true;
            lt.firstAlivePass = order;
            lt.lastAlivePass = order;
        } else {
            lt.firstAlivePass = (std::min)(lt.firstAlivePass, order);
            lt.lastAlivePass = (std::max)(lt.lastAlivePass, order);
        }
    };
    auto touchBufLifetime = [&](std::uint16_t bufId, std::uint32_t order) {
        auto& lt = st.buffers[bufId].lifetime;
        if (!lt.alive) {
            lt.alive = true;
            lt.firstAlivePass = order;
            lt.lastAlivePass = order;
        } else {
            lt.firstAlivePass = (std::min)(lt.firstAlivePass, order);
            lt.lastAlivePass = (std::max)(lt.lastAlivePass, order);
        }
    };

    for (std::uint32_t order = 0u; order < static_cast<std::uint32_t>(st.alivePassOrder.size());
         ++order) {
        const auto& pass = st.passes[st.alivePassOrder[order]];
        for (std::uint32_t i = 0u; i < pass.textureAccessCount; ++i) {
            const auto& acc = st.textureAccesses[pass.textureAccessBegin + i];
            st.textures[acc.textureId].inferredUsage |= detail::textureAccessImageUsage(acc.kind);
            touchTexLifetime(acc.textureId, order);
        }
        for (std::uint32_t i = 0u; i < pass.bindlessReadCount; ++i) {
            const auto& br = st.bindlessReads[pass.bindlessReadBegin + i];
            const auto& grp = st.bindlessGroups[br.groupId];
            for (std::uint32_t m = 0u; m < grp.memberCount; ++m) {
                const std::uint16_t texId = st.bindlessGroupTextures[grp.memberOffset + m];
                st.textures[texId].inferredUsage |= rhi::ImageUsage::Sampled;
                touchTexLifetime(texId, order);
            }
        }
        for (std::uint32_t i = 0u; i < pass.bufferAccessCount; ++i) {
            const auto& acc = st.bufferAccesses[pass.bufferAccessBegin + i];
            st.buffers[acc.bufferId].inferredUsage |= detail::bufferAccessBufferUsage(acc.kind);
            touchBufLifetime(acc.bufferId, order);
        }
    }

    // ------------------------------------------------------------------------
    // Step 5: Subresource-level Sync2 barrier state machine & epilogue barriers.
    // ------------------------------------------------------------------------
    std::pmr::vector<detail::SubStateTrack> subStates(
        totalSubresources, detail::SubStateTrack{}, mr);
    for (std::size_t t = 0u; t < texCount; ++t) {
        const auto& tex = st.textures[t];
        for (std::uint32_t s = 0u; s < tex.subresourceCount; ++s) {
            auto& track = subStates[tex.initialStateOffset + s];
            if (tex.imported) {
                const auto& init = st.initialSubresourceStates[tex.initialStateOffset + s];
                track.layout = init.layout;
                track.initialized = (init.layout != rhi::ImageLayout::Undefined);
                if (detail::isWriteAccessFlags(init.access)) {
                    track.lastWriteStage = init.stage;
                    track.lastWriteAccess = init.access;
                    track.visibility.write(init.stage, init.access, false);
                } else if (init.stage != rhi::PipelineStage::None) {
                    track.readStages = init.stage;
                }
            }
        }
    }

    std::pmr::vector<detail::BufStateTrack> bufStates(bufCount, detail::BufStateTrack{}, mr);
    for (std::size_t b = 0u; b < bufCount; ++b) {
        if (st.buffers[b].imported) {
            const auto& init = st.buffers[b].initialState;
            bufStates[b].initialized = true;
            if (detail::isWriteAccessFlags(init.access)) {
                bufStates[b].lastWriteStage = init.stage;
                bufStates[b].lastWriteAccess = init.access;
                bufStates[b].visibility.write(init.stage, init.access, false);
            } else if (init.stage != rhi::PipelineStage::None) {
                bufStates[b].readStages = init.stage;
            }
        }
    }

    auto applyImageSubresourceTransition =
        [&](std::pmr::vector<RgCompiledImageBarrier>& outBarriers,
            std::uint16_t texId,
            rhi::ImageAspect aspect,
            std::uint32_t mip,
            std::uint32_t layer,
            const detail::RgSyncTuple& dst,
            bool isRead,
            bool isWrite) {
            const auto& tex = st.textures[texId];
            const std::uint32_t subIdx =
                tex.initialStateOffset + mip * tex.desc.arrayLayers + layer;
            auto& cur = subStates[subIdx];

            if (!isWrite) {
                const bool needBarrier = cur.visibility.extends(dst.stage, dst.access) ||
                                         (cur.layout != dst.layout) ||
                                         (cur.lastWriteStage != rhi::PipelineStage::None) ||
                                         (cur.lastWriteAccess != rhi::AccessFlags::None);
                if (needBarrier) {
                    rhi::PipelineStage srcStage =
                        cur.lastWriteStage | cur.readStages | cur.visibility.stages;
                    if (srcStage == rhi::PipelineStage::None) {
                        srcStage = rhi::PipelineStage::TopOfPipe;
                    }
                    RgCompiledImageBarrier b{};
                    b.textureId = texId;
                    b.physicalImage = tex.physicalImage;
                    b.range = rhi::SubresourceRange{aspect, mip, 1u, layer, 1u};
                    b.oldLayout = cur.layout;
                    b.newLayout = dst.layout;
                    b.srcStage = srcStage;
                    b.srcAccess = cur.lastWriteAccess | cur.visibility.access;
                    b.dstStage = dst.stage;
                    b.dstAccess = dst.access;
                    b.discardContents = false;
                    detail::pushCoalescedImageBarrier(outBarriers, b);

                    cur.layout = dst.layout;
                    cur.lastWriteStage = rhi::PipelineStage::None;
                    cur.lastWriteAccess = rhi::AccessFlags::None;
                    cur.readStages |= dst.stage;
                } else {
                    cur.readStages |= dst.stage;
                }
                cur.visibility.read(dst.stage, dst.access);
            } else {
                const bool discard = !isRead;
                const bool needBarrier = (cur.layout != dst.layout) ||
                                         (cur.lastWriteStage != rhi::PipelineStage::None) ||
                                         (cur.lastWriteAccess != rhi::AccessFlags::None) ||
                                         (cur.readStages != rhi::PipelineStage::None);
                if (needBarrier) {
                    rhi::PipelineStage srcStage =
                        cur.lastWriteStage | cur.readStages |
                        (isRead ? cur.visibility.stages : rhi::PipelineStage::None);
                    if (srcStage == rhi::PipelineStage::None) {
                        srcStage = rhi::PipelineStage::TopOfPipe;
                    }
                    RgCompiledImageBarrier b{};
                    b.textureId = texId;
                    b.physicalImage = tex.physicalImage;
                    b.range = rhi::SubresourceRange{aspect, mip, 1u, layer, 1u};
                    b.oldLayout = discard ? rhi::ImageLayout::Undefined : cur.layout;
                    b.newLayout = dst.layout;
                    b.srcStage = srcStage;
                    b.srcAccess = cur.lastWriteAccess |
                                  (isRead ? cur.visibility.access : rhi::AccessFlags::None);
                    b.dstStage = dst.stage;
                    b.dstAccess = dst.access;
                    b.discardContents = discard;
                    detail::pushCoalescedImageBarrier(outBarriers, b);
                }
                cur.layout = dst.layout;
                cur.visibility.write(dst.stage, dst.access, isRead);
                cur.lastWriteStage = cur.visibility.stages;
                cur.lastWriteAccess = cur.visibility.access;
                cur.readStages = rhi::PipelineStage::None;
                cur.initialized = true;
            }
        };

    for (const std::uint16_t p : st.alivePassOrder) {
        auto& pass = st.passes[p];
        pass.beforeImageBarrierBegin = static_cast<std::uint32_t>(st.passImageBarriers.size());
        pass.beforeBufferBarrierBegin = static_cast<std::uint32_t>(st.passBufferBarriers.size());

        // Detect depth-readonly + sampled-read on same depth subresource in the same pass so both
        // use DepthStencilReadOnly layout seamlessly.
        for (std::uint32_t i = 0u; i < pass.textureAccessCount; ++i) {
            const auto& acc = st.textureAccesses[pass.textureAccessBegin + i];
            detail::RgSyncTuple dst = detail::textureAccessSync(acc.kind, acc.stages);
            if (acc.kind == detail::RgTextureAccessKind::SampledRead &&
                rhi::isDepthFormat(st.textures[acc.textureId].desc.format)) {
                for (std::uint32_t j = 0u; j < pass.textureAccessCount; ++j) {
                    const auto& other = st.textureAccesses[pass.textureAccessBegin + j];
                    if (other.textureId == acc.textureId &&
                        other.kind == detail::RgTextureAccessKind::DepthAttachmentReadOnly) {
                        dst.layout = rhi::ImageLayout::DepthStencilReadOnly;
                        dst.stage |= rhi::PipelineStage::EarlyFragmentTests |
                                     rhi::PipelineStage::LateFragmentTests;
                        dst.access |= rhi::AccessFlags::DepthStencilAttachmentRead;
                        break;
                    }
                }
            }

            for (std::uint32_t m = 0u; m < acc.range.levelCount; ++m) {
                for (std::uint32_t l = 0u; l < acc.range.layerCount; ++l) {
                    applyImageSubresourceTransition(
                        st.passImageBarriers,
                        acc.textureId,
                        acc.range.aspectMask,
                        acc.range.baseMipLevel + m,
                        acc.range.baseArrayLayer + l,
                        dst,
                        acc.isRead,
                        acc.isWrite);
                }
            }
        }

        for (std::uint32_t i = 0u; i < pass.bindlessReadCount; ++i) {
            const auto& br = st.bindlessReads[pass.bindlessReadBegin + i];
            const auto& grp = st.bindlessGroups[br.groupId];
            const detail::RgSyncTuple dst =
                detail::textureAccessSync(detail::RgTextureAccessKind::SampledRead, br.stages);
            for (std::uint32_t k = 0u; k < grp.memberCount; ++k) {
                const std::uint16_t texId = st.bindlessGroupTextures[grp.memberOffset + k];
                const auto& tex = st.textures[texId];
                for (std::uint32_t m = 0u; m < tex.desc.mipLevels; ++m) {
                    for (std::uint32_t l = 0u; l < tex.desc.arrayLayers; ++l) {
                        applyImageSubresourceTransition(
                            st.passImageBarriers, texId, tex.primaryAspect, m, l, dst, true, false);
                    }
                }
            }
        }

        for (std::uint32_t i = 0u; i < pass.bufferAccessCount; ++i) {
            const auto& acc = st.bufferAccesses[pass.bufferAccessBegin + i];
            const auto& buf = st.buffers[acc.bufferId];
            auto& cur = bufStates[acc.bufferId];
            const RgBufferSyncState dst = detail::bufferAccessSync(acc.kind, acc.stages);

            if (!acc.isWrite) {
                if (cur.visibility.extends(dst.stage, dst.access) ||
                    cur.lastWriteStage != rhi::PipelineStage::None ||
                    cur.lastWriteAccess != rhi::AccessFlags::None) {
                    RgCompiledBufferBarrier b{};
                    b.bufferId = acc.bufferId;
                    b.physicalBuffer = buf.physicalBuffer;
                    b.offset = 0u;
                    b.size = rhi::kWholeSize;
                    b.srcStage = cur.lastWriteStage | cur.visibility.stages;
                    b.srcAccess = cur.lastWriteAccess | cur.visibility.access;
                    b.dstStage = dst.stage;
                    b.dstAccess = dst.access;
                    st.passBufferBarriers.push_back(b);

                    cur.lastWriteStage = rhi::PipelineStage::None;
                    cur.lastWriteAccess = rhi::AccessFlags::None;
                    cur.readStages |= dst.stage;
                } else {
                    cur.readStages |= dst.stage;
                }
                cur.visibility.read(dst.stage, dst.access);
            } else {
                const rhi::PipelineStage srcStage =
                    cur.lastWriteStage | cur.readStages |
                    (acc.isRead ? cur.visibility.stages : rhi::PipelineStage::None);
                if (srcStage != rhi::PipelineStage::None ||
                    cur.lastWriteAccess != rhi::AccessFlags::None) {
                    RgCompiledBufferBarrier b{};
                    b.bufferId = acc.bufferId;
                    b.physicalBuffer = buf.physicalBuffer;
                    b.offset = 0u;
                    b.size = rhi::kWholeSize;
                    b.srcStage = srcStage != rhi::PipelineStage::None
                                     ? srcStage
                                     : rhi::PipelineStage::TopOfPipe;
                    b.srcAccess = cur.lastWriteAccess |
                                  (acc.isRead ? cur.visibility.access : rhi::AccessFlags::None);
                    b.dstStage = dst.stage;
                    b.dstAccess = dst.access;
                    st.passBufferBarriers.push_back(b);
                }
                cur.visibility.write(dst.stage, dst.access, acc.isRead);
                cur.lastWriteStage = cur.visibility.stages;
                cur.lastWriteAccess = cur.visibility.access;
                cur.readStages = rhi::PipelineStage::None;
                cur.initialized = true;
            }
        }

        pass.beforeImageBarrierCount =
            static_cast<std::uint32_t>(st.passImageBarriers.size()) - pass.beforeImageBarrierBegin;
        pass.beforeBufferBarrierCount = static_cast<std::uint32_t>(st.passBufferBarriers.size()) -
                                        pass.beforeBufferBarrierBegin;
    }

    // Snapshot the current dependency frontier, before external epilogue transitions.
    // Reader stages accumulate only until a dependency replaces them; writes consumed by
    // an intervening read/write are absent. Layouts remain owned by the subresource planner.
    st.reuseSubresourceScopes.resize(totalSubresources);
    for (std::size_t sub = 0; sub < subStates.size(); ++sub) {
        const auto& current = subStates[sub];
        st.reuseSubresourceScopes[sub] = {
            current.lastWriteStage | current.readStages, current.lastWriteAccess};
    }
    for (std::size_t b = 0; b < bufStates.size(); ++b) {
        const auto& current = bufStates[b];
        st.buffers[b].reuseSource = {
            current.lastWriteStage | current.readStages, current.lastWriteAccess};
    }

    // Epilogue barriers for exported external textures & buffers.
    for (std::size_t t = 0u; t < texCount; ++t) {
        const auto& tex = st.textures[t];
        if (!tex.imported || !tex.requiredFinalLayout.has_value()) {
            continue;
        }
        const rhi::ImageLayout targetLayout = *tex.requiredFinalLayout;
        const detail::RgSyncTuple dst{
            detail::finalLayoutToStage(targetLayout),
            detail::finalLayoutToAccess(targetLayout),
            targetLayout};
        for (std::uint32_t m = 0u; m < tex.desc.mipLevels; ++m) {
            for (std::uint32_t l = 0u; l < tex.desc.arrayLayers; ++l) {
                const std::uint32_t subIdx = tex.initialStateOffset + m * tex.desc.arrayLayers + l;
                const auto& cur = subStates[subIdx];
                if (cur.layout != targetLayout || cur.lastWriteAccess != rhi::AccessFlags::None) {
                    applyImageSubresourceTransition(
                        st.epilogueImageBarriers,
                        static_cast<std::uint16_t>(t),
                        tex.primaryAspect,
                        m,
                        l,
                        dst,
                        true,
                        false);
                }
            }
        }
    }

    for (std::size_t b = 0u; b < bufCount; ++b) {
        const auto& buf = st.buffers[b];
        if (!buf.imported || !buf.requiredFinalState.has_value()) {
            continue;
        }
        const auto& cur = bufStates[b];
        const auto& dst = *buf.requiredFinalState;
        if (cur.visibility.extends(dst.stage, dst.access) ||
            (detail::isWriteAccessFlags(dst.access) &&
             cur.readStages != rhi::PipelineStage::None) ||
            cur.lastWriteStage != rhi::PipelineStage::None ||
            cur.lastWriteAccess != rhi::AccessFlags::None) {
            RgCompiledBufferBarrier bar{};
            bar.bufferId = static_cast<std::uint16_t>(b);
            bar.physicalBuffer = buf.physicalBuffer;
            bar.offset = 0u;
            bar.size = rhi::kWholeSize;
            bar.srcStage = cur.lastWriteStage | cur.visibility.stages | cur.readStages;
            bar.srcAccess = cur.lastWriteAccess | cur.visibility.access;
            bar.dstStage = dst.stage;
            bar.dstAccess = dst.access;
            st.epilogueBufferBarriers.push_back(bar);
        }
    }

    // Populate compile statistics.
    RgCompileStats stats{};
    stats.totalPasses = static_cast<std::uint32_t>(passCount);
    stats.alivePasses = static_cast<std::uint32_t>(st.alivePassOrder.size());
    stats.culledPasses = stats.totalPasses - stats.alivePasses;
    stats.totalTextures = static_cast<std::uint32_t>(texCount);
    for (const auto& tex : st.textures) {
        if (tex.lifetime.alive) {
            ++stats.aliveTextures;
        }
    }
    stats.totalBuffers = static_cast<std::uint32_t>(bufCount);
    for (const auto& buf : st.buffers) {
        if (buf.lifetime.alive) {
            ++stats.aliveBuffers;
        }
    }
    stats.imageBarrierCount = static_cast<std::uint32_t>(st.passImageBarriers.size());
    stats.bufferBarrierCount = static_cast<std::uint32_t>(st.passBufferBarriers.size());
    stats.epilogueImageBarrierCount = static_cast<std::uint32_t>(st.epilogueImageBarriers.size());
    stats.epilogueBufferBarrierCount = static_cast<std::uint32_t>(st.epilogueBufferBarriers.size());
    stats.arenaBytesUsed = st.arena->usedBytes();
    stats.frameCopiedBytes = st.frameCopiedBytes;

    st.stats = stats;
    st.compiled = true;
    return stats;
}

} // namespace ar::render
