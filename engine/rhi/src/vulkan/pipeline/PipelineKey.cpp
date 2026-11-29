#include "vulkan/pipeline/PipelineKey.h"

#include <algorithm>
#include <bit>

#include "core/Hash.h"

namespace ar::rhi::detail {

namespace {

float canonicalFloat(float v) noexcept {
    return (v == 0.0F) ? 0.0F : v;
}

void hashSpecs(core::HashBuilder& hb, std::span<const SpecializationEntry> specs) noexcept {
    hb.append(static_cast<std::uint32_t>(specs.size()));
    for (const auto& s : specs) {
        hb.append(s.constantId);
        hb.append(s.valueBits);
    }
}

VertexInputLayout normalizeVertexInput(const VertexInputLayout& src) {
    VertexInputLayout out = src;
    std::ranges::sort(out.bindings, {}, &VertexBindingDesc::binding);
    std::ranges::sort(out.attributes, {}, &VertexAttributeDesc::location);
    return out;
}

RasterState normalizeRasterState(const RasterState& src) noexcept {
    RasterState out = src;
    if (!out.depthBiasEnable || out.dynamicDepthBias) {
        out.depthBiasConstantFactor = 0.0F;
        out.depthBiasSlopeFactor = 0.0F;
    } else {
        out.depthBiasConstantFactor = canonicalFloat(out.depthBiasConstantFactor);
        out.depthBiasSlopeFactor = canonicalFloat(out.depthBiasSlopeFactor);
    }
    return out;
}

} // namespace

std::vector<SpecializationEntry> normalizeSpecs(std::span<const SpecializationEntry> src) {
    std::vector<SpecializationEntry> out(src.begin(), src.end());
    std::ranges::sort(out, {}, &SpecializationEntry::constantId);
    return out;
}

CanonicalComputeKey buildCanonicalComputeKey(
    std::uint64_t layoutHash,
    std::uint64_t shaderContentHash,
    std::string_view entryPoint,
    std::span<const SpecializationEntry> specs) {
    CanonicalComputeKey key{};
    key.layoutHash = layoutHash;
    key.shaderContentHash = shaderContentHash;
    key.entryPoint = std::string(entryPoint);
    key.specs = normalizeSpecs(specs);
    return key;
}

CanonicalGraphicsKey buildCanonicalGraphicsKey(
    std::uint64_t layoutHash,
    std::uint64_t vertContentHash,
    std::string_view vertEntry,
    std::uint64_t fragContentHash,
    std::string_view fragEntry,
    const GraphicsPipelineDesc& desc) {
    CanonicalGraphicsKey key{};
    key.layoutHash = layoutHash;
    key.vertContentHash = vertContentHash;
    key.vertEntry = std::string(vertEntry);
    key.fragContentHash = fragContentHash;
    key.fragEntry = std::string(fragEntry);
    key.vertSpecs = normalizeSpecs(desc.vertexSpecs);
    if (fragContentHash != 0u || !fragEntry.empty()) {
        key.fragSpecs = normalizeSpecs(desc.fragmentSpecs);
    }
    key.vertexInput = normalizeVertexInput(desc.vertexInput);
    key.topology = desc.topology;
    key.raster = normalizeRasterState(desc.raster);
    key.depthStencil = desc.depthStencil;
    const std::uint32_t count = (std::min)(desc.colorFormatCount, kMaxColorAttachments);
    key.colorFormatCount = count;
    for (std::uint32_t i = 0u; i < count; ++i) {
        key.colorFormats[i] = desc.colorFormats[i];
        key.colorBlends[i] = desc.colorBlends[i];
    }
    key.depthFormat = desc.depthFormat;
    key.stencilFormat = desc.stencilFormat;
    key.samples = desc.samples;
    key.viewMask = desc.viewMask;
    return key;
}

std::uint64_t hashComputeKey(const CanonicalComputeKey& key) noexcept {
    core::HashBuilder hb;
    hb.append(kPipelineKeySchemaVersion);
    hb.append(std::uint8_t{1u});
    hb.append(key.layoutHash);
    hb.append(key.shaderContentHash);
    hb.appendString(key.entryPoint);
    hashSpecs(hb, key.specs);
    return hb.finish();
}

std::uint64_t hashGraphicsKey(const CanonicalGraphicsKey& key) noexcept {
    core::HashBuilder hb;
    hb.append(kPipelineKeySchemaVersion);
    hb.append(std::uint8_t{2u});
    hb.append(key.layoutHash);
    hb.append(key.vertContentHash);
    hb.appendString(key.vertEntry);
    hb.append(key.fragContentHash);
    hb.appendString(key.fragEntry);
    hashSpecs(hb, key.vertSpecs);
    hashSpecs(hb, key.fragSpecs);
    hb.append(static_cast<std::uint32_t>(key.vertexInput.bindings.size()));
    for (const auto& b : key.vertexInput.bindings) {
        hb.append(b.binding);
        hb.append(b.stride);
        hb.append(static_cast<std::uint8_t>(b.inputRate));
    }
    hb.append(static_cast<std::uint32_t>(key.vertexInput.attributes.size()));
    for (const auto& a : key.vertexInput.attributes) {
        hb.append(a.location);
        hb.append(a.binding);
        hb.append(static_cast<std::uint16_t>(a.format));
        hb.append(a.offset);
    }
    hb.append(static_cast<std::uint8_t>(key.topology));
    hb.append(static_cast<std::uint8_t>(key.raster.cullMode));
    hb.append(static_cast<std::uint8_t>(key.raster.frontFace));
    hb.append(static_cast<std::uint8_t>(key.raster.polygonMode));
    hb.append(static_cast<std::uint8_t>(key.raster.depthClampEnable));
    hb.append(static_cast<std::uint8_t>(key.raster.depthBiasEnable));
    hb.append(static_cast<std::uint8_t>(key.raster.dynamicDepthBias));
    hb.append(std::bit_cast<std::uint32_t>(key.raster.depthBiasConstantFactor));
    hb.append(std::bit_cast<std::uint32_t>(key.raster.depthBiasSlopeFactor));
    hb.append(static_cast<std::uint8_t>(key.depthStencil.depthTestEnable));
    hb.append(static_cast<std::uint8_t>(key.depthStencil.depthWriteEnable));
    hb.append(static_cast<std::uint8_t>(key.depthStencil.depthCompare));
    hb.append(key.colorFormatCount);
    for (std::uint32_t i = 0u; i < key.colorFormatCount; ++i) {
        hb.append(static_cast<std::uint16_t>(key.colorFormats[i]));
        const auto& bl = key.colorBlends[i];
        hb.append(static_cast<std::uint8_t>(bl.enable));
        hb.append(static_cast<std::uint8_t>(bl.srcColor));
        hb.append(static_cast<std::uint8_t>(bl.dstColor));
        hb.append(static_cast<std::uint8_t>(bl.colorOp));
        hb.append(static_cast<std::uint8_t>(bl.srcAlpha));
        hb.append(static_cast<std::uint8_t>(bl.dstAlpha));
        hb.append(static_cast<std::uint8_t>(bl.alphaOp));
        hb.append(bl.colorWriteMask);
    }
    hb.append(static_cast<std::uint16_t>(key.depthFormat));
    hb.append(static_cast<std::uint16_t>(key.stencilFormat));
    hb.append(static_cast<std::uint8_t>(key.samples));
    hb.append(key.viewMask);
    return hb.finish();
}

} // namespace ar::rhi::detail
