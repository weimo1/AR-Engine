#include "render/graph/PassContext.h"

#include <array>
#include <atomic>

#include "rhi/Device.h"

namespace ar::render {
namespace {

std::atomic<std::uint64_t> g_nextSharedSamplerEpoch{1u};

[[nodiscard]] std::uint64_t allocateSharedSamplerEpoch() noexcept {
    std::uint64_t epoch = g_nextSharedSamplerEpoch.fetch_add(1u, std::memory_order_relaxed);
    if (epoch == 0u) {
        epoch = g_nextSharedSamplerEpoch.fetch_add(1u, std::memory_order_relaxed);
    }
    return epoch;
}

} // namespace

const rhi::DeviceCaps& PassPrepareContext::caps() const noexcept {
    return m_device->caps();
}

rhi::FormatFeatures PassPrepareContext::formatFeatures(rhi::Format format) const noexcept {
    return m_device->formatFeatures(format);
}

std::expected<rhi::ImageFormatSupport, core::Error>
PassPrepareContext::queryImageFormatSupport(const rhi::ImageFormatQuery& query) const {
    return m_device->queryImageFormatSupport(query);
}

rhi::ShaderLibrary& PassPrepareContext::shaders() noexcept {
    return m_device->shaders();
}

rhi::PipelineCache& PassPrepareContext::pipelines() noexcept {
    return m_device->pipelines();
}

rhi::SamplerLibrary& PassPrepareContext::samplers() noexcept {
    return m_device->samplers();
}

rhi::BindingSystem& PassPrepareContext::binding() noexcept {
    return m_device->binding();
}

const rhi::BufferStore& PassPrepareContext::buffers() const noexcept {
    return m_device->buffers();
}

const rhi::ImageStore& PassPrepareContext::images() const noexcept {
    return m_device->images();
}

std::expected<void, core::Error> SharedSamplers::prepare(PassPrepareContext& ctx) {
    if (m_slots.valid()) {
        return {};
    }

    rhi::SamplerDesc shadowDesc{};
    const auto filtering =
        ctx.formatFeatures(rhi::Format::D32Sfloat) & rhi::FormatFeatures::SampledLinearFilter;
    shadowDesc.magFilter = shadowDesc.minFilter =
        filtering != rhi::FormatFeatures::None ? rhi::Filter::Linear : rhi::Filter::Nearest;
    shadowDesc.mipmapMode = rhi::SamplerMipmapMode::Nearest;
    shadowDesc.addressU = shadowDesc.addressV = shadowDesc.addressW =
        rhi::SamplerAddressMode::ClampToBorder;
    shadowDesc.borderColor = rhi::BorderColor::FloatOpaqueWhite;
    shadowDesc.compareEnable = true;
    shadowDesc.compareOp = rhi::CompareOp::LessOrEqual;
    shadowDesc.maxLod = 0.F;
    auto comparison = ctx.samplers().getOrCreate(shadowDesc);
    if (!comparison) {
        return std::unexpected(comparison.error());
    }

    const std::array<rhi::SamplerHandle, 5> handles{
        ctx.samplers().preset(rhi::SamplerPreset::PointRepeat),
        ctx.samplers().preset(rhi::SamplerPreset::LinearClamp),
        ctx.samplers().preset(rhi::SamplerPreset::LinearMipClamp),
        *comparison,
        ctx.samplers().preset(rhi::SamplerPreset::LinearAnisoRepeat)};

    SharedSamplers staged{};
    struct RollbackGuard {
        rhi::BindingSystem& binding;
        SharedSamplers& samplers;
        bool committed = false;
        ~RollbackGuard() {
            if (!committed) {
                samplers.release(binding);
            }
        }
    } guard{ctx.binding(), staged};

    for (std::size_t i = 0u; i < handles.size(); ++i) {
        if (!handles[i].valid()) {
            return std::unexpected(
                core::Error{
                    core::ErrorCategory::InitializationFailed,
                    core::ErrorStage::Capability,
                    "SharedSamplers failed to acquire sampler handle"});
        }
        auto reg = ctx.binding().registerSampler(handles[i]);
        if (!reg) {
            return std::unexpected(reg.error());
        }
        if (i == 0u) {
            staged.m_pointRepeat = reg->handle;
            staged.m_slots.pointRepeat = reg->shaderIndex;
        } else if (i == 1u) {
            staged.m_linearClamp = reg->handle;
            staged.m_slots.linearClamp = reg->shaderIndex;
        } else if (i == 2u) {
            staged.m_linearMipClamp = reg->handle;
            staged.m_slots.linearMipClamp = reg->shaderIndex;
        } else if (i == 3u) {
            staged.m_shadowComparison = reg->handle;
            staged.m_slots.shadowComparison = reg->shaderIndex;
        } else {
            staged.m_materialRepeat = reg->handle;
            staged.m_slots.materialRepeat = reg->shaderIndex;
        }
    }
    guard.committed = true;
    m_materialRepeat = staged.m_materialRepeat;
    m_pointRepeat = staged.m_pointRepeat;
    m_linearClamp = staged.m_linearClamp;
    m_linearMipClamp = staged.m_linearMipClamp;
    m_shadowComparison = staged.m_shadowComparison;
    staged.m_slots.bindingEpoch = allocateSharedSamplerEpoch();
    m_slots = staged.m_slots;
    return {};
}

void SharedSamplers::release(rhi::BindingSystem& binding) noexcept {
    const auto drop = [&](rhi::BindlessHandle& handle) {
        if (handle.valid()) {
            if (binding.resolve(handle).has_value()) {
                binding.unregister(handle);
            }
            handle = {};
        }
    };
    drop(m_materialRepeat);
    drop(m_shadowComparison);
    drop(m_linearMipClamp);
    drop(m_linearClamp);
    drop(m_pointRepeat);
    m_slots = {};
}

} // namespace ar::render
