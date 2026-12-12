#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include "core/Error.h"
#include "render/PassContext.h"
#include "render/RenderGraph.h"
#include "render/RenderGraphTypes.h"
#include "rhi/Handles.h"
#include "rhi/Types.h"

namespace ar::render {

// Strongly-named input/output handles for EffectPass authors (eliminates numeric index lookups).
using TextureInput = RgSampledTexture;
using BufferInput = RgBufferRead;
using StorageTextureAccess = RgStorageTexture;
using StorageBufferAccess = RgBufferWrite;

// Grouped per-frame resource blackboard (inspired by Flower GBufferTextures/RenderHistoryInfo and
// UE5 SceneTextures). Separates current-frame G-Buffer, shadow maps, previous-frame history, and
// lighting/post-processing outputs so depth/color sources are unambiguous.
struct FrameBlackboard {
    struct GBuffer {
        RgTexture sceneDepth{};        // Current-frame main camera depth (Reverse-Z, D32F).
        RgTexture baseColor{};         // Current-frame albedo.
        RgTexture viewNormal{};        // Current-frame view-space normal.
        RgTexture metallicRoughness{}; // Current-frame metallic/roughness.
        RgTexture emissiveAo{};        // Current-frame emissive + baked material AO.
    } gbuffer;

    struct Shadow {
        RgTexture directionalDepth{}; // Directional light shadow depth map.
    } shadow;

    struct History {
        RgTexture prevSceneDepth{};  // Previous-frame main camera depth.
        RgTexture prevHzbFurthest{}; // Previous-frame furthest HZB pyramid.
        RgTexture prevHzbClosest{};  // Previous-frame closest HZB pyramid.
        RgTexture prevHdrColor{};    // Previous-frame HDR scene color (TAA/SSR).
    } history;

    struct Post {
        RgTexture screenSpaceAo{}; // Screen-space AO (GTAO/SSAO) output.
        RgTexture hdrSceneColor{}; // HDR color after lighting + skybox.
        RgTexture bloom{};         // Multi-mip bloom contribution.
        RgTexture ldrTonemapped{}; // Tone-mapped LDR output.
    } post;

    RgBuffer frameCameraUbo{};
    RgBuffer lightUbo{};
    SharedSamplerSlots samplers{};
};

// Setup helper for FullscreenEffectPass (hides RasterPassBuilder details).
class FullscreenPassSetup {
public:
    explicit FullscreenPassSetup(RasterPassBuilder& builder) noexcept : m_builder(builder) {}

    [[nodiscard]] TextureInput read(RgTexture texture) {
        return m_builder.readTexture(texture);
    }
    [[nodiscard]] TextureInput readDepth(RgTexture depthTexture) {
        return m_builder.readTexture(depthTexture, rhi::ImageAspect::Depth);
    }
    [[nodiscard]] BufferInput readBuffer(RgBuffer buffer, bool isUniform = false) {
        return m_builder.readBuffer(buffer, rhi::ShaderStage::Fragment, isUniform);
    }

    // Declares color attachment 0 and updates the passed RgTexture handle to its new SSA version.
    void writeColor(
        RgTexture& target,
        rhi::LoadOp loadOp = rhi::LoadOp::DontCare,
        rhi::ClearColorValue clearValue = {}) {
        target = m_builder.writeColor(0u, target, loadOp, rhi::StoreOp::Store, clearValue);
    }

    void setDebugColor(std::array<float, 4> rgba) noexcept {
        m_builder.setDebugColor(rgba);
    }
    void markSideEffect() noexcept {
        m_builder.markSideEffect();
    }

private:
    RasterPassBuilder& m_builder;
};

// Execution helper for FullscreenEffectPass (resolves named handles and draws fullscreen triangle).
class FullscreenPassExec {
public:
    FullscreenPassExec(
        RasterContext& ctx, rhi::PipelineHandle pso, const SharedSamplerSlots& samplers) noexcept
        : m_ctx(ctx), m_pso(pso), m_samplers(samplers) {}

    [[nodiscard]] std::uint32_t id(TextureInput tex) const {
        return m_ctx.sampledSlot(tex);
    }
    [[nodiscard]] std::uint32_t id(BufferInput buf) const {
        return m_ctx.bufferSlot(buf);
    }
    [[nodiscard]] std::uint32_t linearSampler() const noexcept {
        return m_samplers.linearClamp;
    }
    [[nodiscard]] std::uint32_t linearMipSampler() const noexcept {
        return m_samplers.linearMipClamp;
    }
    [[nodiscard]] std::uint32_t pointSampler() const noexcept {
        return m_samplers.pointRepeat;
    }
    [[nodiscard]] rhi::Extent2D extent() const noexcept {
        return m_ctx.renderExtent();
    }

    template <typename TPush> void drawFullscreen(const TPush& push) {
        m_ctx.bindPipeline(m_pso);
        m_ctx.pushConstants(push);
        m_ctx.draw(3u);
    }

    void drawFullscreen() {
        m_ctx.bindPipeline(m_pso);
        m_ctx.draw(3u);
    }

private:
    RasterContext& m_ctx;
    rhi::PipelineHandle m_pso{};
    SharedSamplerSlots m_samplers{};
};

// Flower/UE-style base class for fullscreen raster effects (FXAA, GTAO, blur, post-processing).
// Owns persistent prepared PSO/format/samplers; per-invocation PassData is owned by RenderGraph
// via addPass<PassData>() so one effect instance can safely register multiple times in one graph.
class FullscreenEffectPass {
public:
    virtual ~FullscreenEffectPass() = default;

    [[nodiscard]] virtual std::string_view name() const noexcept = 0;
    [[nodiscard]] virtual std::string_view fragmentShader() const noexcept = 0;
    [[nodiscard]] virtual rhi::Format outputFormat() const noexcept = 0;
    [[nodiscard]] virtual rhi::BlendState blendState() const noexcept {
        return {};
    }
    [[nodiscard]] virtual std::array<float, 4> debugColor() const noexcept {
        return {0.35F, 0.72F, 0.88F, 1.0F};
    }

    [[nodiscard]] std::expected<void, core::Error>
    prepare(PassPrepareContext& ctx, std::optional<rhi::Format> formatOverride = std::nullopt);

    void release() noexcept {
        m_pipeline = {};
        m_preparedFormat = rhi::Format::Undefined;
        m_samplers = {};
    }

    [[nodiscard]] bool prepared() const noexcept {
        return m_pipeline.valid();
    }
    [[nodiscard]] rhi::PipelineHandle pipeline() const noexcept {
        return m_pipeline;
    }
    [[nodiscard]] rhi::Format preparedFormat() const noexcept {
        return m_preparedFormat;
    }
    [[nodiscard]] const SharedSamplerSlots& preparedSamplers() const noexcept {
        return m_samplers;
    }

protected:
    template <typename PassData, typename SetupFn, typename RecordFn>
        requires std::is_default_constructible_v<PassData> &&
                 std::is_invocable_v<SetupFn&, FullscreenPassSetup&, PassData&> &&
                 std::is_invocable_v<RecordFn&, FullscreenPassExec&, const PassData&>
    [[nodiscard]] std::expected<std::uint16_t, core::Error> addPass(
        RenderGraph& graph,
        const SharedSamplerSlots& frameSamplers,
        SetupFn&& setupFn,
        RecordFn&& recordFn) const {
        if (!prepared()) {
            return std::unexpected(
                core::Error{
                    core::ErrorCategory::InvalidState,
                    core::ErrorStage::Validation,
                    std::string(name()) + " requires successful prepare before addToGraph"});
        }
        if (graph.hasSetupError()) {
            return std::unexpected(*graph.setupError());
        }

        const rhi::PipelineHandle pso = m_pipeline;
        const SharedSamplerSlots samplers = frameSamplers.valid() ? frameSamplers : m_samplers;
        const std::array<float, 4> color = debugColor();
        auto recordCallback = std::forward<RecordFn>(recordFn);

        const std::uint16_t passId = graph.addRasterPass<PassData>(
            RgName{name()},
            [&setupFn, color](RasterPassBuilder& builder, PassData& data) {
                builder.setDebugColor(color);
                FullscreenPassSetup setupHelper(builder);
                setupFn(setupHelper, data);
            },
            [pso, samplers, record = std::move(recordCallback)](
                RasterContext& ctx, const PassData& data) {
                FullscreenPassExec execHelper(ctx, pso, samplers);
                record(execHelper, data);
            });

        if (graph.hasSetupError()) {
            return std::unexpected(*graph.setupError());
        }
        if (passId == kInvalidRgResourceId) {
            return std::unexpected(
                core::Error{
                    core::ErrorCategory::InvalidState,
                    core::ErrorStage::Validation,
                    std::string(name()) + " failed to register raster pass in RenderGraph"});
        }
        return passId;
    }

private:
    rhi::PipelineHandle m_pipeline{};
    rhi::Format m_preparedFormat = rhi::Format::Undefined;
    SharedSamplerSlots m_samplers{};
};

// Setup helper for ComputeEffectPass (HZB pyramid, compute filters, GPU culling).
class ComputePassSetup {
public:
    explicit ComputePassSetup(ComputePassBuilder& builder) noexcept : m_builder(builder) {}

    [[nodiscard]] TextureInput read(RgTexture texture) {
        return m_builder.readTexture(texture);
    }
    [[nodiscard]] TextureInput readDepth(RgTexture depthTexture) {
        return m_builder.readTexture(depthTexture, rhi::ImageAspect::Depth);
    }
    [[nodiscard]] BufferInput readBuffer(RgBuffer buffer, bool isUniform = false) {
        return m_builder.readBuffer(buffer, isUniform);
    }
    [[nodiscard]] StorageTextureAccess
    writeStorage(RgTexture& target, std::uint32_t mipLevel = 0u) {
        auto res = m_builder.writeStorageTexture(target, RgSubresourceRange::mip(mipLevel, 0u, 1u));
        target = res.texture;
        return res.token;
    }
    [[nodiscard]] StorageTextureAccess
    readWriteStorage(RgTexture& target, std::uint32_t mipLevel = 0u) {
        auto res =
            m_builder.readWriteStorageTexture(target, RgSubresourceRange::mip(mipLevel, 0u, 1u));
        target = res.texture;
        return res.token;
    }
    [[nodiscard]] StorageBufferAccess writeBuffer(RgBuffer& target) {
        auto res = m_builder.writeBuffer(target);
        target = res.buffer;
        return res.token;
    }

    void setDebugColor(std::array<float, 4> rgba) noexcept {
        m_builder.setDebugColor(rgba);
    }
    void markSideEffect() noexcept {
        m_builder.markSideEffect();
    }

private:
    ComputePassBuilder& m_builder;
};

// Execution helper for ComputeEffectPass.
class ComputePassExec {
public:
    ComputePassExec(
        ComputeContext& ctx, rhi::PipelineHandle pso, const SharedSamplerSlots& samplers) noexcept
        : m_ctx(ctx), m_pso(pso), m_samplers(samplers) {}

    [[nodiscard]] std::uint32_t id(TextureInput tex) const {
        return m_ctx.sampledSlot(tex);
    }
    [[nodiscard]] std::uint32_t id(BufferInput buf) const {
        return m_ctx.bufferSlot(buf);
    }
    [[nodiscard]] std::uint32_t id(StorageTextureAccess tex) const {
        return m_ctx.storageSlot(tex);
    }
    [[nodiscard]] std::uint32_t id(StorageBufferAccess buf) const {
        return m_ctx.bufferSlot(buf);
    }
    [[nodiscard]] std::uint32_t linearSampler() const noexcept {
        return m_samplers.linearClamp;
    }
    [[nodiscard]] std::uint32_t linearMipSampler() const noexcept {
        return m_samplers.linearMipClamp;
    }
    [[nodiscard]] std::uint32_t pointSampler() const noexcept {
        return m_samplers.pointRepeat;
    }

    template <typename TPush>
    void dispatch(
        std::uint32_t groupCountX,
        std::uint32_t groupCountY,
        std::uint32_t groupCountZ,
        const TPush& push) {
        m_ctx.bindPipeline(m_pso);
        m_ctx.pushConstants(push);
        m_ctx.dispatch(groupCountX, groupCountY, groupCountZ);
    }

    template <typename TPush>
    void dispatchForExtent(
        std::uint32_t width,
        std::uint32_t height,
        std::uint32_t groupSizeX,
        std::uint32_t groupSizeY,
        const TPush& push) {
        const std::uint32_t gx = (width + groupSizeX - 1u) / groupSizeX;
        const std::uint32_t gy = (height + groupSizeY - 1u) / groupSizeY;
        dispatch(gx, gy, 1u, push);
    }

private:
    ComputeContext& m_ctx;
    rhi::PipelineHandle m_pso{};
    SharedSamplerSlots m_samplers{};
};

// Flower/UE-style base class for compute shader passes (HZB pyramid, compute AO, GPU culling).
// Owns persistent prepared PSO/samplers; per-invocation PassData is owned by RenderGraph via
// addPass<PassData>() so one effect instance can safely register multiple times in one graph.
class ComputeEffectPass {
public:
    virtual ~ComputeEffectPass() = default;

    [[nodiscard]] virtual std::string_view name() const noexcept = 0;
    [[nodiscard]] virtual std::string_view computeShader() const noexcept = 0;
    [[nodiscard]] virtual std::array<float, 4> debugColor() const noexcept {
        return {0.80F, 0.65F, 0.30F, 1.0F};
    }

    [[nodiscard]] std::expected<void, core::Error> prepare(PassPrepareContext& ctx);

    void release() noexcept {
        m_pipeline = {};
        m_samplers = {};
    }

    [[nodiscard]] bool prepared() const noexcept {
        return m_pipeline.valid();
    }
    [[nodiscard]] rhi::PipelineHandle pipeline() const noexcept {
        return m_pipeline;
    }
    [[nodiscard]] const SharedSamplerSlots& preparedSamplers() const noexcept {
        return m_samplers;
    }

protected:
    template <typename PassData, typename SetupFn, typename RecordFn>
        requires std::is_default_constructible_v<PassData> &&
                 std::is_invocable_v<SetupFn&, ComputePassSetup&, PassData&> &&
                 std::is_invocable_v<RecordFn&, ComputePassExec&, const PassData&>
    [[nodiscard]] std::expected<std::uint16_t, core::Error> addPass(
        RenderGraph& graph,
        const SharedSamplerSlots& frameSamplers,
        SetupFn&& setupFn,
        RecordFn&& recordFn) const {
        if (!prepared()) {
            return std::unexpected(
                core::Error{
                    core::ErrorCategory::InvalidState,
                    core::ErrorStage::Validation,
                    std::string(name()) + " requires successful prepare before addToGraph"});
        }
        if (graph.hasSetupError()) {
            return std::unexpected(*graph.setupError());
        }

        const rhi::PipelineHandle pso = m_pipeline;
        const SharedSamplerSlots samplers = frameSamplers.valid() ? frameSamplers : m_samplers;
        const std::array<float, 4> color = debugColor();
        auto recordCallback = std::forward<RecordFn>(recordFn);

        const std::uint16_t passId = graph.addComputePass<PassData>(
            RgName{name()},
            [&setupFn, color](ComputePassBuilder& builder, PassData& data) {
                builder.setDebugColor(color);
                ComputePassSetup setupHelper(builder);
                setupFn(setupHelper, data);
            },
            [pso, samplers, record = std::move(recordCallback)](
                ComputeContext& ctx, const PassData& data) {
                ComputePassExec execHelper(ctx, pso, samplers);
                record(execHelper, data);
            });

        if (graph.hasSetupError()) {
            return std::unexpected(*graph.setupError());
        }
        if (passId == kInvalidRgResourceId) {
            return std::unexpected(
                core::Error{
                    core::ErrorCategory::InvalidState,
                    core::ErrorStage::Validation,
                    std::string(name()) + " failed to register compute pass in RenderGraph"});
        }
        return passId;
    }

private:
    rhi::PipelineHandle m_pipeline{};
    SharedSamplerSlots m_samplers{};
};

} // namespace ar::render
