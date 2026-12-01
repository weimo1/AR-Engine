#pragma once

#if defined(AR_ENABLE_TEST_HOOKS)

#include <cstdint>

namespace ar::render::detail {

// Forces the next SceneResources::create() call to fail after staging candidate GPU uploads
// (before commit), verifying transactional rollback without exposing test flags in public headers.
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

// Forces the next Renderer::close() queue wait to fail, verifying local resource cleanup still
// completes before Device::close().
void failNextRendererCloseWaitForTesting() noexcept;

} // namespace ar::render::detail

#endif
