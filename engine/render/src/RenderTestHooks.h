#pragma once

#if defined(AR_ENABLE_TEST_HOOKS)

#include <cstdint>

namespace ar::render::detail {

// Rejects the next RenderWorld CPU candidate after its resources are prepared; previous world
// remains authoritative. The frame transaction has a separate post-material recording hook.
void failNextSceneUploadForTesting() noexcept;

// Counts non-empty AsyncUploader::flush() commits issued by render::detail::UploadBatch.
void resetUploadFlushCountForTesting() noexcept;
[[nodiscard]] std::uint64_t uploadFlushCountForTesting() noexcept;

// Forces the next EnvironmentResources::create() call to fail after staging diffuse upload
// (before commit), verifying mid-upload rollback and UploadBatch drain cleanup.
void failNextEnvironmentUploadForTesting() noexcept;

void failNextInstanceSubmitForTesting() noexcept;
void failNextMeshUploadForTesting() noexcept;
void failNextMaterialTextureUploadForTesting() noexcept;
void failNextMaterialSubmitForTesting() noexcept;
void failNextWorldAfterMaterialForTesting() noexcept;

// Forces the next Renderer::close() queue wait to fail, verifying local resource cleanup still
// completes before Device::close().
void failNextRendererCloseWaitForTesting() noexcept;

// Forces the next RenderPipeline::prepareCore() call to treat Weighted Blended OIT as unsupported
// with the given reason (one-shot), verifying explicit capability rejection without silent
// fallback.
void forceNextOitUnsupportedForTesting(const char* reason) noexcept;

// Forces the named step inside RenderPipeline::prepareCore() / prepare() to fail (one-shot),
// verifying short-circuit preparation, reverse rollback, and non-pollution of prior output formats.
// Supported step names: "Cull", "Shadow", "GBuffer", "Lighting", "Skybox", "TransparentForward",
// "ShaderLab", "Gtao", "Bloom", "TemporalHistoryExport", "OitAccum", "OitComposite", "Display",
// "Fxaa", "Overlay".
void failNextPipelinePrepareStepForTesting(const char* stepName) noexcept;

// Forces the N-th (1-based) physical history image allocation inside ViewHistoryStore to fail
// (one-shot: 1 = HDR image fails, 2 = HDR succeeds and RefDepth fails), verifying atomic rollback
// with zero leaked images and intact published history.
void failNextHistoryImageCreateForTesting(std::uint32_t failOnCallIndex) noexcept;

} // namespace ar::render::detail

#endif
