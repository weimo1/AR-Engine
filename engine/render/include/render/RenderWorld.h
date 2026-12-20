#pragma once
#include "InstanceGpu.h"
#include "MaterialGpu.h"
#include "core/Handle.h"
#include "render/scene/WorldUploadStats.h"
#include "render/lighting/EnvironmentResources.h"
#include "render/frame/RenderPipelineTypes.h"
#include "render/scene/StaticRenderInput.h"
#include "render/frame/ViewPreparation.h"
namespace ar::render {
struct RenderInstanceTag {
    static constexpr std::uint8_t kTagId = 32u;
};
using RenderInstanceHandle = core::Handle<RenderInstanceTag>;
struct SceneGeometryViews {
    SceneGeometryInputs main{}, casters{}, maskCasters{}, transparent{};
};
enum class RenderInstanceBucket : std::uint8_t {
    Main = 0u,
    Transparent = 1u,
};
struct WorldInstanceRef {
    RenderInstanceBucket bucket = RenderInstanceBucket::Main;
    RenderInstanceHandle handle{};
    bool operator==(const WorldInstanceRef&) const = default;
};
// Frozen capture/culling metadata, independent of later edits and frame-slot reuse.
class WorldSceneSnapshot {
public:
    ~WorldSceneSnapshot();
    [[nodiscard]] std::span<const gpu::InstanceGpu> instances(bool casters = false) const noexcept;
    [[nodiscard]] std::span<const gpu::InstanceGpu> maskShadowInstances() const noexcept;
    [[nodiscard]] std::span<const gpu::InstanceGpu> transparentInstances() const noexcept;
    [[nodiscard]] std::span<const gpu::MaterialGpu> materials() const noexcept;
    [[nodiscard]] std::span<const gpu::LocalLightGpu> localLights() const noexcept;
    [[nodiscard]] std::span<const std::uint64_t> objectIds() const noexcept;
    [[nodiscard]] std::span<const std::uint64_t> transparentObjectIds() const noexcept;

private:
    friend class RenderWorld;
    friend struct WorldFrame;
    struct Impl;
    explicit WorldSceneSnapshot(std::shared_ptr<Impl>);
    std::shared_ptr<Impl> m_impl;
};

struct WorldFrame {
    std::uint32_t slot = 0;
    std::shared_ptr<const WorldSceneSnapshot> scene;
    std::shared_ptr<const EnvironmentResources> environment;
    rhi::BufferHandle mainInstances{}, shadowInstances{}, maskShadowInstances{},
        transparentInstances{}, materials{}, light{}, localLights{};
    std::uint32_t transparentCount = 0u;
    std::uint32_t localLightCount = 0u;
    rhi::SyncPoint ready{};
    WorldUploadStats uploaded{};
    // Borrowed buffer handles until this slot is reused. Build/submit before cancel/onSubmitted.
    [[nodiscard]] SceneGeometryViews import(
        RenderGraph&,
        rhi::Device&,
        std::span<const SceneDrawCommand> mainDraws,
        std::span<const SceneDrawCommand> shadowDraws,
        std::uint32_t capacity,
        std::span<const SceneDrawCommand> maskShadowDraws = {}) const;
};
// CPU candidate publication plus a shared per-slot GPU world. Device outlives every world/frame.
// Owner thread; one active prepared frame across all candidate branches at a time.
class RenderWorld {
public:
    static std::expected<std::shared_ptr<RenderWorld>, core::Error> create(rhi::Device&);
    static std::expected<std::shared_ptr<RenderWorld>, core::Error> create(
        rhi::Device&, const StaticRenderInput&, std::shared_ptr<const RenderWorld> previous = {});
    // Existing immutable resource identities only; no active prepared frame.
    [[nodiscard]] bool supportsDelta(const StaticSceneDelta&) const noexcept;
    [[nodiscard]] std::expected<void, core::Error> applyDelta(const StaticSceneDelta&);
    ~RenderWorld();
    RenderWorld(const RenderWorld&) = delete;
    RenderWorld& operator=(const RenderWorld&) = delete;
    [[nodiscard]] bool hasScene() const noexcept;
    [[nodiscard]] std::shared_ptr<const WorldSceneSnapshot> snapshot() const noexcept;
    [[nodiscard]] std::span<const gpu::InstanceGpu> instances(bool casters = false) const noexcept;
    [[nodiscard]] std::span<const gpu::InstanceGpu> maskShadowInstances() const noexcept;
    [[nodiscard]] std::span<const gpu::InstanceGpu> transparentInstances() const noexcept;
    [[nodiscard]] std::span<const gpu::MaterialGpu> materials() const noexcept;
    [[nodiscard]] std::span<const gpu::LocalLightGpu> localLights() const noexcept;
    [[nodiscard]] std::span<const std::uint64_t> objectIds() const noexcept;
    [[nodiscard]] std::span<const std::uint64_t> transparentObjectIds() const noexcept;
    [[nodiscard]] std::optional<RenderInstanceHandle> findInstance(std::uint64_t) const;
    [[nodiscard]] std::optional<RenderInstanceHandle> findTransparentInstance(std::uint64_t) const;
    [[nodiscard]] std::optional<WorldInstanceRef> findAnyInstance(std::uint64_t) const;
    [[nodiscard]] WorldUploadStats candidateUploads() const noexcept;
    [[nodiscard]] WorldEditCostStats lastEditCost() const noexcept;
    // Copies for all changed pools go into one Graphics submission; metadata/CPU versions commit
    // together after submit succeeds. Abort before submit leaves the prior complete slot intact.
    [[nodiscard]] std::expected<WorldFrame, core::Error> prepareFrame(
        std::uint32_t slot,
        const PackedLightGpu&,
        std::span<const std::uint64_t, rhi::kMaxPhysicalQueues> completed);
    // Includes upload-only submissions left by cancelled render frames; never waits Device idle.
    [[nodiscard]] std::expected<void, core::Error> waitForSlot(std::uint32_t slot);
    void onSubmitted(rhi::SyncPoint) noexcept;
    void cancelFrame() noexcept;
    [[nodiscard]] std::expected<WorldFrame, core::Error> publishedFrame(std::uint32_t) const;
    [[nodiscard]] std::shared_ptr<const EnvironmentResources> environment() const noexcept;
    [[nodiscard]] std::expected<void, core::Error> replaceEnvironment(const EnvironmentUpload&);

private:
    struct Impl;
    explicit RenderWorld(std::unique_ptr<Impl>);
    std::unique_ptr<Impl> m_impl;
};
} // namespace ar::render
