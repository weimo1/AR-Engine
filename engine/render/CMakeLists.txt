find_package(glm CONFIG REQUIRED)

set(_ar_render_sources
    "${CMAKE_CURRENT_SOURCE_DIR}/src/CullReference.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/DirectionalShadow.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/EnvironmentLighting.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/FreeCameraController.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/OpaqueMaterial.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/PresentationSpec.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/RenderPipeline.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/Renderer.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/frame/FrameCapture.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/frame/FrameTelemetry.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/frame/HistoryImagePool.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/frame/OcclusionHistoryStore.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/frame/ShadowRangeHistoryStore.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/frame/OverlayResources.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/frame/PreparedView.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/frame/TemporalCamera.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/frame/TemporalViewPreparation.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/frame/ViewHistoryStore.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/frame/ViewPreparation.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/frame/RenderFrame.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/frame/ViewportTargets.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/world/EnvironmentResources.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/world/RenderWorld.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/world/MeshPool.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/world/MaterialPool.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/world/InstanceBuffers.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/world/InstanceTable.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/world/GpuResources.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/graph/BindingTrace.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/graph/RgCompiler.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/graph/RgExecutor.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/graph/RgResources.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/StaticSceneDrawData.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/StaticSceneVisibility.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/common/FullscreenPipeline.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/common/MipChainPass.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/common/PassInputContracts.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/common/RenderContext.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/common/SharedSamplers.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/geometry/CpuCullReference.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/geometry/DepthPrepassPass.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/geometry/GeometryDrawPlan.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/geometry/GpuCullPass.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/geometry/GBufferPass.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/geometry/HzbPass.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/lighting/ShadowDraw.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/lighting/ShadowPass.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/lighting/SceneDepthRangePass.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/lighting/CascadePreparePass.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/lighting/DeferredLightingPass.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/lighting/GtaoDepthPass.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/lighting/GtaoPass.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/atmosphere/SkyboxPass.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/transparency/TransparentSorting.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/transparency/TransparentBindings.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/transparency/TransparentForwardPass.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/transparency/OitPasses.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/postprocess/BloomPass.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/postprocess/FxaaPass.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/postprocess/ShaderLabPass.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/postprocess/SharpenPass.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/postprocess/TaaPass.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/postprocess/TemporalHistoryExportPass.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/output/DisplayPass.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/output/OverlayPass.cpp"
)

target_sources(ar_engine_lib PRIVATE ${_ar_render_sources})

target_include_directories(ar_engine_lib
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
        "${PROJECT_SOURCE_DIR}/shaders/shared"
)
set_source_files_properties(${_ar_render_sources}
    TARGET_DIRECTORY ar_engine_lib
    PROPERTIES INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

if(AR_ENABLE_TEST_HOOKS)
    set_source_files_properties(${_ar_render_sources}
        TARGET_DIRECTORY ar_engine_lib
        PROPERTIES COMPILE_DEFINITIONS "AR_ENABLE_TEST_HOOKS=1"
    )
endif()
