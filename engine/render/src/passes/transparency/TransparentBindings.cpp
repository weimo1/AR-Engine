#include "passes/transparency/TransparentBindings.h"
#include "InstanceGpu.h"

#include <cmath>
#include <limits>
#include <string>

#include "FrameGpu.h"
#include "LightGpu.h"
#include "MaterialGpu.h"
#include "render/scene/StaticSceneDrawData.h"

namespace ar::render {
namespace {

[[nodiscard]] std::optional<std::uint64_t>
checkedByteSize(std::uint64_t count, std::uint64_t stride) noexcept {
    if (stride != 0u && count > (std::numeric_limits<std::uint64_t>::max)() / stride) {
        return std::nullopt;
    }
    return count * stride;
}

[[nodiscard]] bool hasBytesChecked(
    const RenderGraph& graph, RgBuffer buffer, std::uint64_t count, std::uint64_t stride) {
    const auto required = checkedByteSize(count, stride);
    if (!required) {
        return false;
    }
    const auto size = graph.bufferSize(buffer);
    return size.has_value() && *size >= *required;
}

} // namespace

std::expected<void, core::Error> validateTransparent(
    const RenderGraph& graph,
    const TransparentSource& source,
    std::size_t pipelineVariantCount,
    std::string_view passName) {
    const auto invalid = [&](std::string_view detail) {
        std::string message;
        message.reserve(passName.size() + 1u + detail.size());
        message.append(passName);
        message.push_back(' ');
        message.append(detail);
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                std::move(message)});
    };

    const auto& geom = source.geometry;
    if (geom.instanceCount == 0u || geom.vertexCount == 0u || geom.indexCount == 0u ||
        geom.materialCount == 0u ||
        !hasBytesChecked(graph, geom.vertices, geom.vertexCount, sizeof(PackedStaticVertex)) ||
        !hasBytesChecked(graph, geom.indices, geom.indexCount, sizeof(std::uint32_t)) ||
        !hasBytesChecked(graph, geom.instances, geom.instanceCount, sizeof(gpu::InstanceGpu)) ||
        !hasBytesChecked(graph, geom.materials, geom.materialCount, sizeof(gpu::MaterialGpu)) ||
        !hasBytesChecked(graph, geom.frame, 1u, sizeof(gpu::FrameGpu)) ||
        !geom.materialTextures.valid() ||
        !hasBytesChecked(graph, source.light, 1u, sizeof(gpu::LightGpu)) ||
        source.localLightCount > gpu::kMaxLocalLights || !std::isfinite(source.receiverDepthBias) ||
        source.receiverDepthBias < 0.F || !std::isfinite(source.pcfRadiusTexels) ||
        source.pcfRadiusTexels < 0.F) {
        return invalid("geometry, frame, or light parameters are invalid");
    }

    if (source.localLightCount > 0u &&
        !hasBytesChecked(
            graph, source.localLights, source.localLightCount, sizeof(gpu::LocalLightGpu))) {
        return invalid("localLights buffer is missing or too small");
    }

    for (const auto& draw : source.draws) {
        const auto kindIdx = static_cast<std::size_t>(draw.pipeline);
        if (kindIdx >= pipelineVariantCount || draw.command.firstIndex > geom.indexCount ||
            draw.command.indexCount > geom.indexCount - draw.command.firstIndex ||
            draw.command.firstInstance > geom.instanceCount ||
            draw.command.instanceCount > geom.instanceCount - draw.command.firstInstance) {
            return invalid("draw range or pipeline kind is invalid");
        }
    }

    if (source.shadow) {
        const auto d = graph.textureDesc(*source.shadow);
        if (!d || d->type != rhi::ImageType::Image2D || d->format != rhi::Format::D32Sfloat ||
            d->arrayLayers != 1u || d->samples != rhi::SampleCount::Count1) {
            return invalid("invalid shadow texture");
        }
    }

    if (source.environment) {
        if (!std::isfinite(source.environment->rotationRadians)) {
            return invalid("invalid environment rotation");
        }
        for (auto texture : {source.environment->irradiance, source.environment->specular}) {
            const auto d = graph.textureDesc(texture);
            if (!d || d->type != rhi::ImageType::ImageCube || d->arrayLayers != 6u ||
                d->samples != rhi::SampleCount::Count1 || rhi::isDepthFormat(d->format)) {
                return invalid("requires environment cubes");
            }
        }
        const auto lut = graph.textureDesc(source.environment->brdf);
        if (!lut || lut->type != rhi::ImageType::Image2D || lut->arrayLayers != 1u ||
            lut->samples != rhi::SampleCount::Count1 || rhi::isDepthFormat(lut->format)) {
            return invalid("invalid BRDF LUT");
        }
    }

    return {};
}

TransparentBindings
declareTransparent(RasterPassBuilder& builder, const TransparentSource& source) {
    TransparentBindings out{};
    const auto& geom = source.geometry;
    out.vertices = builder.useVertexBuffer(geom.vertices);
    out.indices = builder.useIndexBuffer(geom.indices);
    out.instances = builder.readBuffer(geom.instances, rhi::ShaderStage::Vertex);
    out.materials = builder.readBuffer(geom.materials, rhi::ShaderStage::Fragment);
    out.frame =
        builder.readBuffer(geom.frame, rhi::ShaderStage::Vertex | rhi::ShaderStage::Fragment);
    builder.readBindlessGroup(geom.materialTextures);
    out.light = builder.readBuffer(source.light, rhi::ShaderStage::Fragment);

    out.constants.localLightCount = source.localLightCount;
    out.constants.receiverDepthBias = source.receiverDepthBias;
    out.constants.pcfRadiusTexels = source.pcfRadiusTexels;
    out.constants.hasShadow = source.shadow.has_value();
    out.constants.hasEnvironment = source.environment.has_value();
    out.constants.environmentRotation =
        source.environment.has_value() ? source.environment->rotationRadians : 0.F;

    if (source.localLightCount > 0u) {
        out.localLights = builder.readBuffer(source.localLights, rhi::ShaderStage::Fragment);
    }
    if (source.shadow) {
        out.shadow = builder.readTexture(*source.shadow, rhi::ImageAspect::Depth);
    }
    if (source.environment) {
        out.ibl = TransparentEnvironmentTokens{
            builder.readTexture(source.environment->irradiance),
            builder.readTexture(source.environment->specular),
            builder.readTexture(source.environment->brdf),
        };
    }
    return out;
}

gpu::RenderTransparentPushParams resolveTransparent(
    RasterContext& ctx, const TransparentBindings& bindings, const TransparentSamplers& samplers) {
    gpu::RenderTransparentPushParams push{};
    push.instancesSlot = ctx.bufferSlot(bindings.instances);
    push.materialsSlot = ctx.bufferSlot(bindings.materials);
    push.frameSlot = ctx.bufferSlot(bindings.frame);
    push.lightSlot = ctx.bufferSlot(bindings.light);
    push.localLightCount = bindings.constants.localLightCount;
    push.localLightsSlot =
        (bindings.constants.localLightCount > 0u && bindings.localLights.has_value())
            ? ctx.bufferSlot(*bindings.localLights)
            : 0u;
    push.materialSampler = samplers.material;
    push.linearSampler = samplers.linear;
    push.shadowSampler = samplers.shadow;
    push.depthBias = bindings.constants.receiverDepthBias;
    push.pcfRadius = bindings.constants.pcfRadiusTexels;
    if (bindings.constants.hasShadow && bindings.shadow.has_value()) {
        push.flags |= 1u;
        push.shadowSlot = ctx.sampledSlot(*bindings.shadow);
    }
    if (bindings.constants.hasEnvironment && bindings.ibl.has_value()) {
        push.flags |= 2u;
        push.irradianceSlot = ctx.sampledSlot(bindings.ibl->irradiance);
        push.specularSlot = ctx.sampledSlot(bindings.ibl->specular);
        push.brdfSlot = ctx.sampledSlot(bindings.ibl->brdf);
        push.environmentRotation = bindings.constants.environmentRotation;
    }
    return push;
}

} // namespace ar::render
