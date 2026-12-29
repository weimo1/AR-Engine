#include "passes/transparency/TransparentBindings.h"
#include "InstanceGpu.h"

#include <string>

#include "FrameGpu.h"
#include "LightGpu.h"
#include "MaterialGpu.h"
#include "ShadowCascadeGpu.h"
#include "passes/common/PassInputContracts.h"
#include "render/scene/StaticSceneDrawData.h"

namespace ar::render {

std::expected<void, core::Error> validateTransparent(
    const RenderGraph& graph,
    const TransparentSource& source,
    std::size_t pipelineVariantCount,
    std::string_view passName) {
    const auto& geom = source.geometry;
    if (geom.instanceCount == 0u) {
        return std::unexpected(makeContractError(passName, "geometry.instanceCount", "> 0", "0"));
    }
    if (geom.vertexCount == 0u) {
        return std::unexpected(makeContractError(passName, "geometry.vertexCount", "> 0", "0"));
    }
    if (geom.indexCount == 0u) {
        return std::unexpected(makeContractError(passName, "geometry.indexCount", "> 0", "0"));
    }
    if (geom.materialCount == 0u) {
        return std::unexpected(makeContractError(passName, "geometry.materialCount", "> 0", "0"));
    }
    if (const auto ok = requireBufferElements<PackedStaticVertex>(
            graph, passName, "geometry.vertices", geom.vertices, geom.vertexCount);
        !ok) {
        return std::unexpected(ok.error());
    }
    if (const auto ok = requireBufferElements<std::uint32_t>(
            graph, passName, "geometry.indices", geom.indices, geom.indexCount);
        !ok) {
        return std::unexpected(ok.error());
    }
    if (const auto ok = requireBufferElements<gpu::InstanceGpu>(
            graph, passName, "geometry.instances", geom.instances, geom.instanceCount);
        !ok) {
        return std::unexpected(ok.error());
    }
    if (const auto ok = requireBufferElements<gpu::MaterialGpu>(
            graph, passName, "geometry.materials", geom.materials, geom.materialCount);
        !ok) {
        return std::unexpected(ok.error());
    }
    if (const auto ok =
            requireBufferElements<gpu::FrameGpu>(graph, passName, "geometry.frame", geom.frame);
        !ok) {
        return std::unexpected(ok.error());
    }
    if (!geom.materialTextures.valid()) {
        return std::unexpected(makeContractError(
            passName, "geometry.materialTextures", "valid bindless group", "invalid handle"));
    }
    if (const auto ok =
            requireBufferElements<gpu::LightGpu>(graph, passName, "light", source.light);
        !ok) {
        return std::unexpected(ok.error());
    }
    if (source.localLightCount > gpu::kMaxLocalLights) {
        return std::unexpected(makeContractError(
            passName,
            "localLightCount",
            "<= " + std::to_string(gpu::kMaxLocalLights),
            std::to_string(source.localLightCount)));
    }
    if (const auto ok =
            requireNonNegativeFinite(passName, "receiverDepthBias", source.receiverDepthBias);
        !ok) {
        return std::unexpected(ok.error());
    }
    if (const auto ok =
            requireNonNegativeFinite(passName, "pcfRadiusTexels", source.pcfRadiusTexels);
        !ok) {
        return std::unexpected(ok.error());
    }
    if (source.localLightCount > 0u) {
        if (const auto ok = requireBufferElements<gpu::LocalLightGpu>(
                graph, passName, "localLights", source.localLights, source.localLightCount);
            !ok) {
            return std::unexpected(ok.error());
        }
    }

    for (const auto& draw : source.draws) {
        const auto kindIdx = static_cast<std::size_t>(draw.pipeline);
        if (kindIdx >= pipelineVariantCount || draw.command.firstIndex > geom.indexCount ||
            draw.command.indexCount > geom.indexCount - draw.command.firstIndex ||
            draw.command.firstInstance > geom.instanceCount ||
            draw.command.instanceCount > geom.instanceCount - draw.command.firstInstance) {
            return std::unexpected(makeContractError(
                passName, "draws", "valid pipeline kind and draw range", "out of range"));
        }
    }

    if (source.shadow) {
        if (source.shadowCascades) {
            if (const auto ok = requireDepth2DArray(
                    graph,
                    passName,
                    "shadow",
                    *source.shadow,
                    source.shadowCascadeCount,
                    std::nullopt,
                    false);
                !ok) {
                return std::unexpected(ok.error());
            }
            if (const auto ok = requireBufferElements<gpu::ShadowCascadeGpu>(
                    graph, passName, "shadowCascades", *source.shadowCascades);
                !ok) {
                return std::unexpected(ok.error());
            }
        } else {
            if (const auto ok = requireImage2D(
                    graph,
                    passName,
                    "shadow",
                    *source.shadow,
                    rhi::Format::D32Sfloat,
                    std::nullopt,
                    false);
                !ok) {
                return std::unexpected(ok.error());
            }
        }
    }

    if (source.environment) {
        if (const auto ok = requireFinite(
                passName, "environment.rotationRadians", source.environment->rotationRadians);
            !ok) {
            return std::unexpected(ok.error());
        }
        if (const auto ok = requireColorCube(
                graph, passName, "environment.irradiance", source.environment->irradiance);
            !ok) {
            return std::unexpected(ok.error());
        }
        if (const auto ok = requireColorCube(
                graph, passName, "environment.specular", source.environment->specular);
            !ok) {
            return std::unexpected(ok.error());
        }
        if (const auto ok = requireColor2D(
                graph, passName, "environment.brdf", source.environment->brdf, std::nullopt, false);
            !ok) {
            return std::unexpected(ok.error());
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
    out.constants.hasShadowCascades =
        source.shadow.has_value() && source.shadowCascades.has_value();
    out.constants.visualizeCascades = out.constants.hasShadowCascades && source.visualizeCascades;
    out.constants.hasEnvironment = source.environment.has_value();
    out.constants.environmentRotation =
        source.environment.has_value() ? source.environment->rotationRadians : 0.F;

    if (source.localLightCount > 0u) {
        out.localLights = builder.readBuffer(source.localLights, rhi::ShaderStage::Fragment);
    }
    if (source.shadow) {
        const std::optional<rhi::ImageViewType> shadowViewType =
            source.shadowCascades.has_value()
                ? std::optional<rhi::ImageViewType>{rhi::ImageViewType::View2DArray}
                : std::nullopt;
        out.shadow = builder.readTexture(
            *source.shadow,
            rhi::ImageAspect::Depth,
            RgSubresourceRange::all(),
            rhi::ShaderStage::Fragment,
            shadowViewType);
        if (source.shadowCascades) {
            out.shadowCascades =
                builder.readBuffer(*source.shadowCascades, rhi::ShaderStage::Fragment);
        }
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
        push.flags |= gpu::kShadowFlagEnabled;
        push.shadowSlot = ctx.sampledSlot(*bindings.shadow);
        if (bindings.constants.hasShadowCascades && bindings.shadowCascades.has_value()) {
            push.flags |= gpu::kShadowFlagCsm;
            push.shadowCascadeSlot = ctx.bufferSlot(*bindings.shadowCascades);
            if (bindings.constants.visualizeCascades) {
                push.flags |= gpu::kShadowFlagVisualizeCascades;
            }
        }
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

void emitTransparentBindingTrace(
    RasterContext& ctx,
    const TransparentBindings& bindings,
    const TransparentSamplers& samplers,
    const gpu::RenderTransparentPushParams& push,
    std::string_view shaderId,
    std::string_view variantLabel) {
    BindingTracePassSnapshot snap{};
    snap.passName = std::string(ctx.passLabel());
    snap.shaderId = std::string(shaderId);
    snap.variantLabel = std::string(variantLabel);
    snap.backend = ctx.bindingBackend();
    const auto bytes = std::as_bytes(std::span{&push, 1u});
    snap.pushConstantBytes.assign(bytes.begin(), bytes.end());
    snap.pushSummary = "flags=0x" + std::to_string(push.flags) +
                       " localLights=" + std::to_string(push.localLightCount);
    snap.bindings.reserve(12u);
    snap.bindings.push_back(
        ctx.inspectBufferBinding(bindings.instances, "instancesSlot", "ReadBuffer"));
    snap.bindings.push_back(
        ctx.inspectBufferBinding(bindings.materials, "materialsSlot", "ReadBuffer"));
    snap.bindings.push_back(ctx.inspectBufferBinding(bindings.frame, "frameSlot", "ReadBuffer"));
    snap.bindings.push_back(ctx.inspectBufferBinding(bindings.light, "lightSlot", "ReadBuffer"));
    if (bindings.constants.localLightCount > 0u && bindings.localLights.has_value()) {
        snap.bindings.push_back(
            ctx.inspectBufferBinding(*bindings.localLights, "localLightsSlot", "ReadBuffer"));
    }
    if (bindings.constants.hasShadow && bindings.shadow.has_value()) {
        snap.bindings.push_back(ctx.inspectSampledBinding(
            *bindings.shadow,
            "shadowSlot",
            bindings.constants.hasShadowCascades ? "Depth2DArray" : "Depth2D"));
        if (bindings.constants.hasShadowCascades && bindings.shadowCascades.has_value()) {
            snap.bindings.push_back(ctx.inspectBufferBinding(
                *bindings.shadowCascades, "shadowCascadeSlot", "ReadBuffer"));
        }
    }
    if (bindings.constants.hasEnvironment && bindings.ibl.has_value()) {
        snap.bindings.push_back(
            ctx.inspectSampledBinding(bindings.ibl->irradiance, "irradianceSlot", "ColorCube"));
        snap.bindings.push_back(
            ctx.inspectSampledBinding(bindings.ibl->specular, "specularSlot", "ColorCube"));
        snap.bindings.push_back(
            ctx.inspectSampledBinding(bindings.ibl->brdf, "brdfSlot", "Color2D"));
    }
    snap.bindings.push_back(
        ctx.inspectSamplerBinding(samplers.material, "materialSampler", "Sampler"));
    snap.bindings.push_back(ctx.inspectSamplerBinding(samplers.linear, "linearSampler", "Sampler"));
    snap.bindings.push_back(ctx.inspectSamplerBinding(samplers.shadow, "shadowSampler", "Sampler"));
    ctx.emitBindingTracePass(std::move(snap));
}

} // namespace ar::render
