#include "render/lighting/EnvironmentResources.h"

#include "rhi/Device.h"

#include <atomic>
#include <utility>

#include "RenderTestHooks.h"
#include "world/GpuResources.h"

namespace ar::render {

namespace {

#ifdef AR_ENABLE_TEST_HOOKS
std::atomic<bool> gFailNextEnvironmentUpload{false};
#endif

} // namespace

#ifdef AR_ENABLE_TEST_HOOKS
namespace detail {
void failNextEnvironmentUploadForTesting() noexcept {
    gFailNextEnvironmentUpload.store(true, std::memory_order_relaxed);
}
} // namespace detail
#endif

struct EnvironmentResources::Impl {
    rhi::Device& device;
    std::shared_ptr<detail::GpuImage> irradiance;
    std::shared_ptr<detail::GpuImage> specular;
    std::shared_ptr<detail::GpuImage> brdf;
    std::shared_ptr<detail::GpuImage> skybox;
    std::uint32_t specularMips = 1u;

    explicit Impl(rhi::Device& owner) : device(owner) {}
};

EnvironmentResources::EnvironmentResources(std::unique_ptr<Impl> impl) noexcept
    : m_impl(std::move(impl)) {}

EnvironmentResources::~EnvironmentResources() = default;

std::expected<std::shared_ptr<EnvironmentResources>, core::Error>
EnvironmentResources::create(rhi::Device& device, const EnvironmentUpload& upload) {
    if (device.isClosed()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "EnvironmentResources requires a live Device"});
    }
    if (upload.diffuseExtent == 0u || upload.specularExtent == 0u ||
        upload.specularMipCount == 0u || upload.brdfExtent == 0u) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "EnvironmentResources requires positive diffuse, specular, mip, and BRDF extents"});
    }

    auto state = std::make_unique<Impl>(device);
    state->specularMips = upload.specularMipCount;
    detail::UploadBatch batch(device);

    rhi::ImageDesc diffuseDesc{};
    diffuseDesc.type = rhi::ImageType::ImageCube;
    diffuseDesc.format = rhi::Format::Rgba16Float;
    diffuseDesc.width = upload.diffuseExtent;
    diffuseDesc.height = upload.diffuseExtent;
    diffuseDesc.mipLevels = 1u;
    diffuseDesc.arrayLayers = 6u;
    diffuseDesc.usage = rhi::ImageUsage::Sampled | rhi::ImageUsage::TransferDst;
    diffuseDesc.debugName = "EnvironmentIrradiance";
    auto diffuse = batch.stageImage(diffuseDesc, std::as_bytes(upload.diffuse), 8u, false);
    if (!diffuse) {
        return std::unexpected(diffuse.error());
    }
    state->irradiance = std::move(*diffuse);

#ifdef AR_ENABLE_TEST_HOOKS
    if (gFailNextEnvironmentUpload.exchange(false, std::memory_order_relaxed)) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::OutputFailed,
                core::ErrorStage::Output,
                "environment diffuse: injected failure after diffuse upload"});
    }
#endif

    rhi::ImageDesc specularDesc{};
    specularDesc.type = rhi::ImageType::ImageCube;
    specularDesc.format = rhi::Format::Rgba16Float;
    specularDesc.width = upload.specularExtent;
    specularDesc.height = upload.specularExtent;
    specularDesc.mipLevels = upload.specularMipCount;
    specularDesc.arrayLayers = 6u;
    specularDesc.usage = rhi::ImageUsage::Sampled | rhi::ImageUsage::TransferDst;
    specularDesc.debugName = "EnvironmentSpecular";
    auto specular = batch.stageImage(specularDesc, std::as_bytes(upload.specular), 8u, false);
    if (!specular) {
        return std::unexpected(specular.error());
    }
    state->specular = std::move(*specular);

    rhi::ImageDesc brdfDesc{};
    brdfDesc.type = rhi::ImageType::Image2D;
    brdfDesc.format = rhi::Format::Rg16Float;
    brdfDesc.width = upload.brdfExtent;
    brdfDesc.height = upload.brdfExtent;
    brdfDesc.mipLevels = 1u;
    brdfDesc.arrayLayers = 1u;
    brdfDesc.usage = rhi::ImageUsage::Sampled | rhi::ImageUsage::TransferDst;
    brdfDesc.debugName = "EnvironmentBrdfLut";
    auto brdf = batch.stageImage(brdfDesc, std::as_bytes(upload.brdf), 4u, false);
    if (!brdf) {
        return std::unexpected(brdf.error());
    }
    state->brdf = std::move(*brdf);

    if (!upload.skybox.empty()) {
        if (upload.skyboxExtent == 0u) {
            return std::unexpected(
                core::Error{
                    core::ErrorCategory::InvalidArguments,
                    core::ErrorStage::Validation,
                    "EnvironmentResources skybox requires positive extent when texels are "
                    "provided"});
        }
        rhi::ImageDesc skyDesc{};
        skyDesc.type = rhi::ImageType::ImageCube;
        skyDesc.format = rhi::Format::Rgba16Float;
        skyDesc.width = upload.skyboxExtent;
        skyDesc.height = upload.skyboxExtent;
        skyDesc.mipLevels = 1u;
        skyDesc.arrayLayers = 6u;
        skyDesc.usage = rhi::ImageUsage::Sampled | rhi::ImageUsage::TransferDst;
        skyDesc.debugName = "EnvironmentSkybox";
        auto skybox = batch.stageImage(skyDesc, std::as_bytes(upload.skybox), 8u, false);
        if (!skybox) {
            return std::unexpected(skybox.error());
        }
        state->skybox = std::move(*skybox);
    }

    if (auto committed = batch.commitAndWait(); !committed) {
        return std::unexpected(committed.error());
    }
    return std::shared_ptr<EnvironmentResources>(new EnvironmentResources(std::move(state)));
}

std::uint32_t EnvironmentResources::specularMipCount() const noexcept {
    return m_impl->specularMips;
}

LightingEnvironmentInputs
EnvironmentResources::importLighting(RenderGraph& graph, float rotationRadians) const {
    LightingEnvironmentInputs out{};
    out.irradiance =
        graph.importTexture("EnvIrradiance", m_impl->device.images(), m_impl->irradiance->handle);
    out.specular =
        graph.importTexture("EnvSpecular", m_impl->device.images(), m_impl->specular->handle);
    out.brdf = graph.importTexture("EnvBrdfLut", m_impl->device.images(), m_impl->brdf->handle);
    out.rotationRadians = rotationRadians;
    return out;
}

RgTexture EnvironmentResources::importSkybox(RenderGraph& graph) const {
    const auto& src = m_impl->skybox ? m_impl->skybox : m_impl->specular;
    return graph.importTexture("EnvSkybox", m_impl->device.images(), src->handle);
}

} // namespace ar::render
