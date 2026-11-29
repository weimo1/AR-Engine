#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>

#include "core/Error.h"
#include "rhi/Handles.h"
#include "rhi/Types.h"

namespace ar::rhi {

namespace detail {
struct RhiAccess;
}

struct SamplerDesc {
    Filter magFilter = Filter::Linear;
    Filter minFilter = Filter::Linear;
    SamplerMipmapMode mipmapMode = SamplerMipmapMode::Linear;
    SamplerAddressMode addressU = SamplerAddressMode::Repeat;
    SamplerAddressMode addressV = SamplerAddressMode::Repeat;
    SamplerAddressMode addressW = SamplerAddressMode::Repeat;
    float mipLodBias = 0.0F;
    bool anisotropyEnable = false;
    float maxAnisotropy = 1.0F;
    bool compareEnable = false;
    CompareOp compareOp = CompareOp::Never;
    float minLod = 0.0F;
    float maxLod = 1000.0F;
    BorderColor borderColor = BorderColor::FloatTransparentBlack;

    constexpr bool operator==(const SamplerDesc&) const noexcept = default;
};

enum class SamplerPreset : std::uint8_t {
    PointClamp = 0u,
    PointRepeat = 1u,
    LinearClamp = 2u,
    LinearRepeat = 3u,
    LinearMipClamp = 4u,
    LinearAnisoRepeat = 5u,
    ShadowCompareLinearClamp = 6u,
    LinearClampBorder0000 = 7u,
    Count = 8u,
};

// Hash-deduplicated VkSampler cache with 8 built-in presets materialized at Device::create().
// All cached samplers are owned by the library and released through RetireQueue on Device::close().
// Threading: device owner thread only.
class SamplerLibrary {
public:
    struct Impl;

    explicit SamplerLibrary(std::unique_ptr<Impl> impl) noexcept;
    ~SamplerLibrary();

    SamplerLibrary(const SamplerLibrary&) = delete;
    SamplerLibrary& operator=(const SamplerLibrary&) = delete;

    [[nodiscard]] SamplerHandle preset(SamplerPreset preset) const noexcept;
    [[nodiscard]] std::expected<SamplerHandle, core::Error> getOrCreate(const SamplerDesc& desc);

    [[nodiscard]] bool isValid(SamplerHandle handle) const noexcept;
    [[nodiscard]] std::optional<SamplerDesc> desc(SamplerHandle handle) const noexcept;
    [[nodiscard]] std::size_t liveCount() const noexcept;

private:
    friend struct detail::RhiAccess;

    [[nodiscard]] Impl& impl() noexcept {
        return *m_impl;
    }
    [[nodiscard]] const Impl& impl() const noexcept {
        return *m_impl;
    }

    std::unique_ptr<Impl> m_impl;
};

} // namespace ar::rhi
