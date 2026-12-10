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
    "${CMAKE_CURRENT_SOURCE_DIR}/src/frame/OverlayResources.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/frame/ViewPreparation.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/frame/ViewportTargets.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/world/EnvironmentResources.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/world/RenderWorld.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/world/MeshPool.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/world/MaterialPool.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/world/InstanceBuffers.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/world/InstanceTable.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/world/GpuResources.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/graph/RgCompiler.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/graph/RgExecutor.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/graph/RgResources.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/StaticSceneDrawData.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/StaticSceneRenderer.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/StaticSceneVisibility.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/CpuCullReference.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/GpuCullPass.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/DeferredLightingPassNode.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/BloomPass.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/DisplayPassNode.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/EffectPass.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/FxaaPass.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/MipChainPass.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/GBufferPassNode.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/OverlayPassNode.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/ShadowPassNode.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/BindingSamplePass.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/FullscreenPipeline.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/GpuDrivenDemoPass.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/SharedSamplers.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/StaticPreviewPass.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/TrianglePass.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/passes/SkyboxPassNode.cpp"
)

target_sources(ar_engine_lib PRIVATE ${_ar_render_sources})
source_group(TREE "${CMAKE_CURRENT_SOURCE_DIR}" PREFIX "render" FILES ${_ar_render_sources})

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
