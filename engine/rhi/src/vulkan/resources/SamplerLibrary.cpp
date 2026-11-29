#include "vulkan/resources/SamplerLibrary.h"

#include <algorithm>
#include <cmath>
#include <utility>

#include "core/Hash.h"
#include "vulkan/VulkanResult.h"
#include "vulkan/resources/VulkanFormat.h"

namespace ar::rhi {

namespace {

core::Error samplerError(
    core::ErrorCategory category,
    core::ErrorStage stage,
    std::string message,
    std::optional<core::ErrorOrigin> origin = std::nullopt) {
    return core::Error{category, stage, std::move(message), std::move(origin)};
}

std::optional<core::ErrorOrigin> vkOrigin(VkResult result) {
    return core::ErrorOrigin{"vulkan", static_cast<std::int64_t>(result)};
}

float canonicalFloat(float v) noexcept {
    return (v == 0.0F) ? 0.0F : v;
}

std::expected<SamplerDesc, core::Error>
normalizeSamplerDesc(const SamplerDesc& raw, const DeviceCaps& caps) {
    if (!std::isfinite(raw.mipLodBias) || !std::isfinite(raw.maxAnisotropy) ||
        !std::isfinite(raw.minLod) || !std::isfinite(raw.maxLod)) {
        return std::unexpected(samplerError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "SamplerDesc floating-point parameters must be finite"));
    }
    if (raw.minLod > raw.maxLod) {
        return std::unexpected(samplerError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "SamplerDesc::minLod must be <= maxLod"));
    }
    if (raw.maxAnisotropy < 1.0F) {
        return std::unexpected(samplerError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "SamplerDesc::maxAnisotropy must be >= 1.0"));
    }

    SamplerDesc norm = raw;
    norm.mipLodBias = canonicalFloat(norm.mipLodBias);
    norm.minLod = canonicalFloat(norm.minLod);
    norm.maxLod = canonicalFloat(norm.maxLod);
    if (!norm.anisotropyEnable || !caps.supportsSamplerAnisotropy) {
        norm.anisotropyEnable = false;
        norm.maxAnisotropy = 1.0F;
    } else {
        norm.maxAnisotropy = canonicalFloat(
            (std::min)(norm.maxAnisotropy, (std::max)(1.0F, caps.maxSamplerAnisotropy)));
    }
    if (!norm.compareEnable) {
        norm.compareOp = CompareOp::Never;
    }
    const bool usesBorder =
        (norm.addressU == SamplerAddressMode::ClampToBorder ||
         norm.addressV == SamplerAddressMode::ClampToBorder ||
         norm.addressW == SamplerAddressMode::ClampToBorder);
    if (!usesBorder) {
        norm.borderColor = BorderColor::FloatTransparentBlack;
    }
    return norm;
}

std::uint64_t hashSamplerDesc(const SamplerDesc& d) noexcept {
    core::HashBuilder hb;
    hb.append(d.magFilter)
        .append(d.minFilter)
        .append(d.mipmapMode)
        .append(d.addressU)
        .append(d.addressV)
        .append(d.addressW)
        .append(d.mipLodBias)
        .append(static_cast<std::uint8_t>(d.anisotropyEnable ? 1u : 0u))
        .append(d.maxAnisotropy)
        .append(static_cast<std::uint8_t>(d.compareEnable ? 1u : 0u))
        .append(d.compareOp)
        .append(d.minLod)
        .append(d.maxLod)
        .append(d.borderColor);
    return hb.finish();
}

VkSamplerCreateInfo toVkSamplerCreateInfo(const SamplerDesc& d) noexcept {
    VkSamplerCreateInfo info{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    info.magFilter = detail::toVkFilter(d.magFilter);
    info.minFilter = detail::toVkFilter(d.minFilter);
    info.mipmapMode = detail::toVkSamplerMipmapMode(d.mipmapMode);
    info.addressModeU = detail::toVkSamplerAddressMode(d.addressU);
    info.addressModeV = detail::toVkSamplerAddressMode(d.addressV);
    info.addressModeW = detail::toVkSamplerAddressMode(d.addressW);
    info.mipLodBias = d.mipLodBias;
    info.anisotropyEnable = d.anisotropyEnable ? VK_TRUE : VK_FALSE;
    info.maxAnisotropy = d.maxAnisotropy;
    info.compareEnable = d.compareEnable ? VK_TRUE : VK_FALSE;
    info.compareOp = detail::toVkCompareOp(d.compareOp);
    info.minLod = d.minLod;
    info.maxLod = d.maxLod;
    info.borderColor = detail::toVkBorderColor(d.borderColor);
    info.unnormalizedCoordinates = VK_FALSE;
    return info;
}

SamplerDesc presetDesc(SamplerPreset preset) noexcept {
    SamplerDesc d{};
    switch (preset) {
    case SamplerPreset::PointClamp:
        d.magFilter = Filter::Nearest;
        d.minFilter = Filter::Nearest;
        d.mipmapMode = SamplerMipmapMode::Nearest;
        d.addressU = d.addressV = d.addressW = SamplerAddressMode::ClampToEdge;
        d.maxLod = 0.0F;
        break;
    case SamplerPreset::PointRepeat:
        d.magFilter = Filter::Nearest;
        d.minFilter = Filter::Nearest;
        d.mipmapMode = SamplerMipmapMode::Nearest;
        d.addressU = d.addressV = d.addressW = SamplerAddressMode::Repeat;
        d.maxLod = 0.0F;
        break;
    case SamplerPreset::LinearClamp:
        d.magFilter = Filter::Linear;
        d.minFilter = Filter::Linear;
        d.mipmapMode = SamplerMipmapMode::Nearest;
        d.addressU = d.addressV = d.addressW = SamplerAddressMode::ClampToEdge;
        d.maxLod = 0.0F;
        break;
    case SamplerPreset::LinearRepeat:
        d.magFilter = Filter::Linear;
        d.minFilter = Filter::Linear;
        d.mipmapMode = SamplerMipmapMode::Linear;
        d.addressU = d.addressV = d.addressW = SamplerAddressMode::Repeat;
        break;
    case SamplerPreset::LinearMipClamp:
        d.magFilter = Filter::Linear;
        d.minFilter = Filter::Linear;
        d.mipmapMode = SamplerMipmapMode::Linear;
        d.addressU = d.addressV = d.addressW = SamplerAddressMode::ClampToEdge;
        break;
    case SamplerPreset::LinearAnisoRepeat:
        d.magFilter = Filter::Linear;
        d.minFilter = Filter::Linear;
        d.mipmapMode = SamplerMipmapMode::Linear;
        d.addressU = d.addressV = d.addressW = SamplerAddressMode::Repeat;
        d.anisotropyEnable = true;
        d.maxAnisotropy = 16.0F;
        break;
    case SamplerPreset::ShadowCompareLinearClamp:
        d.magFilter = Filter::Linear;
        d.minFilter = Filter::Linear;
        d.mipmapMode = SamplerMipmapMode::Nearest;
        d.addressU = d.addressV = d.addressW = SamplerAddressMode::ClampToEdge;
        d.compareEnable = true;
        d.compareOp = CompareOp::LessOrEqual;
        d.maxLod = 0.0F;
        break;
    case SamplerPreset::LinearClampBorder0000:
        d.magFilter = Filter::Linear;
        d.minFilter = Filter::Linear;
        d.mipmapMode = SamplerMipmapMode::Linear;
        d.addressU = d.addressV = d.addressW = SamplerAddressMode::ClampToBorder;
        d.borderColor = BorderColor::FloatTransparentBlack;
        break;
    case SamplerPreset::Count:
        break;
    }
    return d;
}

} // namespace

std::expected<std::unique_ptr<SamplerLibrary>, core::Error>
SamplerLibrary::Impl::create(const detail::VulkanDevice& vulkan, RetireQueue& retireQueue) {
    auto impl = std::make_unique<SamplerLibrary::Impl>();
    impl->vulkan = &vulkan;
    impl->retireQueue = &retireQueue;
    auto lib = std::make_unique<SamplerLibrary>(std::move(impl));

    for (std::size_t i = 0u; i < static_cast<std::size_t>(SamplerPreset::Count); ++i) {
        const auto presetEnum = static_cast<SamplerPreset>(i);
        auto handle = lib->getOrCreate(presetDesc(presetEnum));
        if (!handle) {
            return std::unexpected(std::move(handle.error()));
        }
        lib->m_impl->presets[i] = *handle;
    }
    return lib;
}

std::optional<ResolvedSampler> SamplerLibrary::Impl::resolve(SamplerHandle handle) const noexcept {
    const Entry* entry = pool.tryGet(handle);
    if (entry == nullptr) {
        return std::nullopt;
    }
    return ResolvedSampler{
        entry->sampler, entry->createInfo, entry->normalizedDesc, entry->retireId};
}

SamplerLibrary::SamplerLibrary(std::unique_ptr<Impl> impl) noexcept : m_impl(std::move(impl)) {}

SamplerLibrary::~SamplerLibrary() = default;

SamplerHandle SamplerLibrary::preset(SamplerPreset preset) const noexcept {
    const auto idx = static_cast<std::size_t>(preset);
    if (idx >= static_cast<std::size_t>(SamplerPreset::Count)) {
        return SamplerHandle{};
    }
    return m_impl->presets[idx];
}

std::expected<SamplerHandle, core::Error> SamplerLibrary::getOrCreate(const SamplerDesc& desc) {
    m_impl->ownerThread.assertOwnerThread();
    auto normalized = normalizeSamplerDesc(desc, m_impl->vulkan->caps());
    if (!normalized) {
        return std::unexpected(std::move(normalized.error()));
    }
    const std::uint64_t hash = hashSamplerDesc(*normalized);
    if (const auto it = m_impl->hashBuckets.find(hash); it != m_impl->hashBuckets.end()) {
        for (const SamplerHandle existing : it->second) {
            const Impl::Entry* entry = m_impl->pool.tryGet(existing);
            if (entry != nullptr && entry->normalizedDesc == *normalized) {
                return existing;
            }
        }
    }

    const VkSamplerCreateInfo ci = toVkSamplerCreateInfo(*normalized);
    VkSampler vkSampler = VK_NULL_HANDLE;
    const VkResult res = m_impl->vulkan->table().vkCreateSampler(
        m_impl->vulkan->vkDevice(), &ci, nullptr, &vkSampler);
    if (res != VK_SUCCESS) {
        return std::unexpected(samplerError(
            core::ErrorCategory::InitializationFailed,
            core::ErrorStage::Capability,
            "vkCreateSampler failed: " + detail::vkResultName(res),
            vkOrigin(res)));
    }

    VkDevice device = m_impl->vulkan->vkDevice();
    PFN_vkDestroySampler destroyFn = m_impl->vulkan->table().vkDestroySampler;
    const RetireRecordId retireId = m_impl->retireQueue->track(
        RetireResourceKind::Sampler, [device, destroyFn, vkSampler]() noexcept {
            if (destroyFn != nullptr && vkSampler != VK_NULL_HANDLE) {
                destroyFn(device, vkSampler, nullptr);
            }
        });

    Impl::Entry entry;
    entry.sampler = vkSampler;
    entry.createInfo = ci;
    entry.normalizedDesc = *normalized;
    entry.retireId = retireId;

    const SamplerHandle handle = m_impl->pool.create(entry);
    if (!handle.valid()) {
        m_impl->retireQueue->retire(retireId);
        return std::unexpected(samplerError(
            core::ErrorCategory::InternalError,
            core::ErrorStage::Capability,
            "SamplerLibrary slot pool capacity exhausted"));
    }
    m_impl->hashBuckets[hash].push_back(handle);
    return handle;
}

bool SamplerLibrary::isValid(SamplerHandle handle) const noexcept {
    return m_impl->pool.tryGet(handle) != nullptr;
}

std::optional<SamplerDesc> SamplerLibrary::desc(SamplerHandle handle) const noexcept {
    const Impl::Entry* entry = m_impl->pool.tryGet(handle);
    return entry != nullptr ? std::optional<SamplerDesc>{entry->normalizedDesc} : std::nullopt;
}

std::size_t SamplerLibrary::liveCount() const noexcept {
    return m_impl->pool.size();
}

} // namespace ar::rhi
