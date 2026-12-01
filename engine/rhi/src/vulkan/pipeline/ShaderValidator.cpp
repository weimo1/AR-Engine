#include "vulkan/pipeline/ShaderValidator.h"

#include <algorithm>
#include <format>
#include <string>
#include <string_view>

namespace ar::rhi::detail {

namespace {

enum class VertexNumericKind : std::uint8_t {
    Invalid = 0u,
    Float,
    Uint,
    Sint,
};

struct VertexFormatTraits {
    VertexNumericKind numeric = VertexNumericKind::Invalid;
    std::uint32_t components = 0u;
    std::uint32_t shaderBits = 0u; // scalar width expected/delivered in vertex shader (16/32/64)
};

std::string_view numericKindLabel(VertexNumericKind kind) noexcept {
    switch (kind) {
    case VertexNumericKind::Float:
        return "float";
    case VertexNumericKind::Uint:
        return "uint";
    case VertexNumericKind::Sint:
        return "sint";
    case VertexNumericKind::Invalid:
    default:
        return "invalid";
    }
}

// Decodes SpvReflectFormat (= VkFormat numeric value) emitted into .armeta by ar_shader_reflect.
VertexFormatTraits describeSpvVertexFormat(std::uint32_t vkFormat) noexcept {
    switch (vkFormat) {
    // 16-bit shader scalar types
    case 74u:
        return {VertexNumericKind::Uint, 1u, 16u};
    case 75u:
        return {VertexNumericKind::Sint, 1u, 16u};
    case 76u:
        return {VertexNumericKind::Float, 1u, 16u};
    case 81u:
        return {VertexNumericKind::Uint, 2u, 16u};
    case 82u:
        return {VertexNumericKind::Sint, 2u, 16u};
    case 83u:
        return {VertexNumericKind::Float, 2u, 16u};
    case 88u:
        return {VertexNumericKind::Uint, 3u, 16u};
    case 89u:
        return {VertexNumericKind::Sint, 3u, 16u};
    case 90u:
        return {VertexNumericKind::Float, 3u, 16u};
    case 95u:
        return {VertexNumericKind::Uint, 4u, 16u};
    case 96u:
        return {VertexNumericKind::Sint, 4u, 16u};
    case 97u:
        return {VertexNumericKind::Float, 4u, 16u};
    // 32-bit shader scalar types
    case 98u:
        return {VertexNumericKind::Uint, 1u, 32u};
    case 99u:
        return {VertexNumericKind::Sint, 1u, 32u};
    case 100u:
        return {VertexNumericKind::Float, 1u, 32u};
    case 101u:
        return {VertexNumericKind::Uint, 2u, 32u};
    case 102u:
        return {VertexNumericKind::Sint, 2u, 32u};
    case 103u:
        return {VertexNumericKind::Float, 2u, 32u};
    case 104u:
        return {VertexNumericKind::Uint, 3u, 32u};
    case 105u:
        return {VertexNumericKind::Sint, 3u, 32u};
    case 106u:
        return {VertexNumericKind::Float, 3u, 32u};
    case 107u:
        return {VertexNumericKind::Uint, 4u, 32u};
    case 108u:
        return {VertexNumericKind::Sint, 4u, 32u};
    case 109u:
        return {VertexNumericKind::Float, 4u, 32u};
    // 64-bit shader scalar types
    case 110u:
        return {VertexNumericKind::Uint, 1u, 64u};
    case 111u:
        return {VertexNumericKind::Sint, 1u, 64u};
    case 112u:
        return {VertexNumericKind::Float, 1u, 64u};
    case 113u:
        return {VertexNumericKind::Uint, 2u, 64u};
    case 114u:
        return {VertexNumericKind::Sint, 2u, 64u};
    case 115u:
        return {VertexNumericKind::Float, 2u, 64u};
    case 116u:
        return {VertexNumericKind::Uint, 3u, 64u};
    case 117u:
        return {VertexNumericKind::Sint, 3u, 64u};
    case 118u:
        return {VertexNumericKind::Float, 3u, 64u};
    case 119u:
        return {VertexNumericKind::Uint, 4u, 64u};
    case 120u:
        return {VertexNumericKind::Sint, 4u, 64u};
    case 121u:
        return {VertexNumericKind::Float, 4u, 64u};
    default:
        return {};
    }
}

VertexFormatTraits describeRhiVertexFormat(Format fmt) noexcept {
    switch (fmt) {
    case Format::R8Unorm:
    case Format::R16Float:
    case Format::R32Float:
        return {VertexNumericKind::Float, 1u, 32u};
    case Format::Rg8Unorm:
    case Format::Rg16Float:
    case Format::Rg32Float:
        return {VertexNumericKind::Float, 2u, 32u};
    case Format::Rgb32Float:
    case Format::B10G11R11Ufloat:
        return {VertexNumericKind::Float, 3u, 32u};
    case Format::Rgba8Unorm:
    case Format::Rgba8Srgb:
    case Format::Bgra8Unorm:
    case Format::Bgra8Srgb:
    case Format::Rgba16Float:
    case Format::Rgba32Float:
    case Format::A2B10G10R10Unorm:
        return {VertexNumericKind::Float, 4u, 32u};
    case Format::R32Uint:
        return {VertexNumericKind::Uint, 1u, 32u};
    case Format::Rg32Uint:
        return {VertexNumericKind::Uint, 2u, 32u};
    case Format::Rgba32Uint:
        return {VertexNumericKind::Uint, 4u, 32u};
    case Format::Undefined:
    case Format::D16Unorm:
    case Format::D32Sfloat:
    case Format::D24UnormS8Uint:
    case Format::D32SfloatS8Uint:
    default:
        return {};
    }
}

std::string formatShaderLabel(const ShaderMeta& meta) {
    if (!meta.debugId.empty()) {
        return meta.debugId;
    }
    if (meta.id.valid()) {
        return std::format("ShaderId(0x{:016x})", meta.id.value);
    }
    return "<anonymous>";
}

std::string_view stageLabel(ShaderStage stage) noexcept {
    switch (stage) {
    case ShaderStage::Vertex:
        return "vertex";
    case ShaderStage::Fragment:
        return "fragment";
    case ShaderStage::Compute:
        return "compute";
    default:
        return "invalid";
    }
}

std::string_view bindingTypeLabel(ShaderBindingType type) noexcept {
    switch (type) {
    case ShaderBindingType::Sampler:
        return "sampler";
    case ShaderBindingType::CombinedImageSampler:
        return "combined_image_sampler";
    case ShaderBindingType::SampledImage:
        return "sampled_image";
    case ShaderBindingType::StorageImage:
        return "storage_image";
    case ShaderBindingType::UniformTexelBuffer:
        return "uniform_texel_buffer";
    case ShaderBindingType::StorageTexelBuffer:
        return "storage_texel_buffer";
    case ShaderBindingType::UniformBuffer:
        return "uniform_buffer";
    case ShaderBindingType::StorageBuffer:
        return "storage_buffer";
    case ShaderBindingType::UniformBufferDynamic:
        return "uniform_buffer_dynamic";
    case ShaderBindingType::StorageBufferDynamic:
        return "storage_buffer_dynamic";
    case ShaderBindingType::InputAttachment:
        return "input_attachment";
    case ShaderBindingType::Unknown:
    default:
        return "unknown";
    }
}

ShaderBindingType expectedTypeForBindlessSlot(std::uint32_t binding) noexcept {
    switch (binding) {
    case kBindlessSampledImageBinding:
        return ShaderBindingType::SampledImage;
    case kBindlessStorageImageBinding:
        return ShaderBindingType::StorageImage;
    case kBindlessStorageBufferBinding:
        return ShaderBindingType::StorageBuffer;
    case kBindlessUniformBufferBinding:
        return ShaderBindingType::UniformBuffer;
    case kBindlessSamplerBinding:
        return ShaderBindingType::Sampler;
    default:
        return ShaderBindingType::Unknown;
    }
}

std::uint32_t
capacityForBindlessSlot(std::uint32_t binding, const BindingPoolLimits& limits) noexcept {
    switch (binding) {
    case kBindlessSampledImageBinding:
        return limits.sampledImageCapacity;
    case kBindlessStorageImageBinding:
        return limits.storageImageCapacity;
    case kBindlessStorageBufferBinding:
        return limits.storageBufferCapacity;
    case kBindlessUniformBufferBinding:
        return limits.uniformBufferCapacity;
    case kBindlessSamplerBinding:
        return limits.samplerCapacity;
    default:
        return 0u;
    }
}

core::Error validationError(std::string message) {
    return core::Error{
        core::ErrorCategory::InvalidArguments, core::ErrorStage::Validation, std::move(message)};
}

} // namespace

std::expected<void, core::Error>
ShaderValidator::validateShaderBindings(const ShaderMeta& meta, const BindingSystem& binding) {
    const std::string label = formatShaderLabel(meta);
    const std::string_view stage = stageLabel(meta.stage);

    if (meta.entryPoint.empty()) {
        return std::unexpected(validationError(
            std::format("shader '{}' (stage={}) has empty entry point", label, stage)));
    }

    const BindingPoolLimits& limits = binding.limits();
    if (meta.pushConstantBytes > limits.maxPushDataBytes) {
        return std::unexpected(validationError(
            std::format(
                "shader '{}' (stage={}) pushConstantBytes ({}) exceeds device binding "
                "maxPushDataBytes ({})",
                label,
                stage,
                meta.pushConstantBytes,
                limits.maxPushDataBytes)));
    }

    for (const auto& b : meta.bindings) {
        if (b.set != kBindlessSetIndex) {
            return std::unexpected(validationError(
                std::format(
                    "shader '{}' (stage={}) binding '{}' uses unsupported descriptor set={} "
                    "binding={} (only Global Bindless set={} is supported)",
                    label,
                    stage,
                    b.name,
                    b.set,
                    b.binding,
                    kBindlessSetIndex)));
        }
        const ShaderBindingType expected = expectedTypeForBindlessSlot(b.binding);
        if (expected == ShaderBindingType::Unknown) {
            return std::unexpected(validationError(
                std::format(
                    "shader '{}' (stage={}) binding '{}' declares unsupported set={} "
                    "binding={} (valid Global Bindless bindings are 0..4)",
                    label,
                    stage,
                    b.name,
                    b.set,
                    b.binding)));
        }
        if (b.type != expected) {
            return std::unexpected(validationError(
                std::format(
                    "shader '{}' (stage={}) binding '{}' at set={} binding={} has type '{}' "
                    "but Global Bindless slot requires '{}'",
                    label,
                    stage,
                    b.name,
                    b.set,
                    b.binding,
                    bindingTypeLabel(b.type),
                    bindingTypeLabel(expected))));
        }
        if (!b.runtimeArray) {
            const std::uint32_t capacity = capacityForBindlessSlot(b.binding, limits);
            if (b.count > capacity) {
                return std::unexpected(validationError(
                    std::format(
                        "shader '{}' (stage={}) binding '{}' at set={} binding={} declares "
                        "fixed descriptor array count={} exceeding active Global Bindless "
                        "capacity={}",
                        label,
                        stage,
                        b.name,
                        b.set,
                        b.binding,
                        b.count,
                        capacity)));
            }
        }
    }

    return {};
}

std::expected<void, core::Error>
ShaderValidator::validateCompute(const ShaderMeta& computeMeta, const BindingSystem& binding) {
    if (computeMeta.stage != ShaderStage::Compute) {
        return std::unexpected(validationError(
            std::format(
                "shader '{}' expected stage=compute, got stage={}",
                formatShaderLabel(computeMeta),
                stageLabel(computeMeta.stage))));
    }
    return validateShaderBindings(computeMeta, binding);
}

std::expected<void, core::Error> ShaderValidator::validateGraphics(
    const ShaderMeta& vertMeta,
    const ShaderMeta* fragMeta,
    const GraphicsPipelineDesc& desc,
    const BindingSystem& binding) {
    if (desc.colorFormatCount > kMaxColorAttachments) {
        return std::unexpected(validationError(
            std::format(
                "GraphicsPipelineDesc::colorFormatCount ({}) exceeds kMaxColorAttachments ({})",
                desc.colorFormatCount,
                kMaxColorAttachments)));
    }

    if (vertMeta.stage != ShaderStage::Vertex) {
        return std::unexpected(validationError(
            std::format(
                "shader '{}' expected stage=vertex, got stage={}",
                formatShaderLabel(vertMeta),
                stageLabel(vertMeta.stage))));
    }
    if (auto ok = validateShaderBindings(vertMeta, binding); !ok) {
        return ok;
    }

    const std::string vertLabel = formatShaderLabel(vertMeta);
    for (const auto& vi : vertMeta.vertexInputs) {
        const auto attrIt = std::ranges::find_if(
            desc.vertexInput.attributes,
            [loc = vi.location](const VertexAttributeDesc& attr) { return attr.location == loc; });
        if (attrIt == desc.vertexInput.attributes.end()) {
            return std::unexpected(validationError(
                std::format(
                    "vertex shader '{}' requires vertex input location={} ('{}') not present "
                    "in GraphicsPipelineDesc::vertexInput.attributes",
                    vertLabel,
                    vi.location,
                    vi.name)));
        }

        const VertexFormatTraits attrTraits = describeRhiVertexFormat(attrIt->format);
        if (attrTraits.numeric == VertexNumericKind::Invalid) {
            return std::unexpected(validationError(
                std::format(
                    "vertex shader '{}' location={} ('{}') is paired with unsupported vertex "
                    "attribute Format={}",
                    vertLabel,
                    vi.location,
                    vi.name,
                    static_cast<std::uint32_t>(attrIt->format))));
        }

        if (vi.vkFormat != 0u) {
            const VertexFormatTraits shaderTraits = describeSpvVertexFormat(vi.vkFormat);
            if (shaderTraits.numeric == VertexNumericKind::Invalid) {
                return std::unexpected(validationError(
                    std::format(
                        "vertex shader '{}' location={} ('{}') declares unsupported reflected "
                        "VkFormat={}",
                        vertLabel,
                        vi.location,
                        vi.name,
                        vi.vkFormat)));
            }
            if (attrTraits.numeric != shaderTraits.numeric) {
                return std::unexpected(validationError(
                    std::format(
                        "vertex shader '{}' location={} ('{}') numeric type mismatch: shader "
                        "expects '{}', pipeline attribute provides '{}'",
                        vertLabel,
                        vi.location,
                        vi.name,
                        numericKindLabel(shaderTraits.numeric),
                        numericKindLabel(attrTraits.numeric))));
            }
            if (attrTraits.shaderBits != shaderTraits.shaderBits) {
                return std::unexpected(validationError(
                    std::format(
                        "vertex shader '{}' location={} ('{}') scalar bit-width mismatch: "
                        "shader expects {}-bit, pipeline attribute delivers {}-bit",
                        vertLabel,
                        vi.location,
                        vi.name,
                        shaderTraits.shaderBits,
                        attrTraits.shaderBits)));
            }
            if (attrTraits.components < shaderTraits.components) {
                return std::unexpected(validationError(
                    std::format(
                        "vertex shader '{}' location={} ('{}') component count mismatch: "
                        "shader expects {} components, pipeline attribute provides only {}",
                        vertLabel,
                        vi.location,
                        vi.name,
                        shaderTraits.components,
                        attrTraits.components)));
            }
        }
    }

    if (fragMeta != nullptr) {
        if (fragMeta->stage != ShaderStage::Fragment) {
            return std::unexpected(validationError(
                std::format(
                    "shader '{}' expected stage=fragment, got stage={}",
                    formatShaderLabel(*fragMeta),
                    stageLabel(fragMeta->stage))));
        }
        if (auto ok = validateShaderBindings(*fragMeta, binding); !ok) {
            return ok;
        }
        if (fragMeta->colorOutputCount > desc.colorFormatCount) {
            return std::unexpected(validationError(
                std::format(
                    "fragment shader '{}' writes colorOutputCount={} but GraphicsPipelineDesc "
                    "provides only colorFormatCount={}",
                    formatShaderLabel(*fragMeta),
                    fragMeta->colorOutputCount,
                    desc.colorFormatCount)));
        }
    }

    return {};
}

} // namespace ar::rhi::detail
