#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "rhi/Pipeline.h"

namespace ar::rhi::detail {

inline constexpr std::uint32_t kPipelineKeySchemaVersion = 1u;

struct CanonicalComputeKey {
    std::uint64_t layoutHash = 0u;
    std::uint64_t shaderContentHash = 0u;
    std::string entryPoint;
    std::vector<SpecializationEntry> specs;

    bool operator==(const CanonicalComputeKey&) const noexcept = default;
};

struct CanonicalGraphicsKey {
    std::uint64_t layoutHash = 0u;
    std::uint64_t vertContentHash = 0u;
    std::string vertEntry;
    std::uint64_t fragContentHash = 0u;
    std::string fragEntry;
    std::vector<SpecializationEntry> vertSpecs;
    std::vector<SpecializationEntry> fragSpecs;
    VertexInputLayout vertexInput{};
    PrimitiveTopology topology = PrimitiveTopology::TriangleList;
    RasterState raster{};
    DepthStencilState depthStencil{};
    std::uint32_t colorFormatCount = 0u;
    std::array<Format, kMaxColorAttachments> colorFormats{};
    std::array<BlendState, kMaxColorAttachments> colorBlends{};
    Format depthFormat = Format::Undefined;
    Format stencilFormat = Format::Undefined;
    SampleCount samples = SampleCount::Count1;
    std::uint32_t viewMask = 0u;

    bool operator==(const CanonicalGraphicsKey&) const noexcept = default;
};

[[nodiscard]] std::vector<SpecializationEntry>
normalizeSpecs(std::span<const SpecializationEntry> src);

[[nodiscard]] CanonicalComputeKey buildCanonicalComputeKey(
    std::uint64_t layoutHash,
    std::uint64_t shaderContentHash,
    std::string_view entryPoint,
    std::span<const SpecializationEntry> specs);

[[nodiscard]] CanonicalGraphicsKey buildCanonicalGraphicsKey(
    std::uint64_t layoutHash,
    std::uint64_t vertContentHash,
    std::string_view vertEntry,
    std::uint64_t fragContentHash,
    std::string_view fragEntry,
    const GraphicsPipelineDesc& desc);

[[nodiscard]] std::uint64_t hashComputeKey(const CanonicalComputeKey& key) noexcept;
[[nodiscard]] std::uint64_t hashGraphicsKey(const CanonicalGraphicsKey& key) noexcept;

} // namespace ar::rhi::detail
