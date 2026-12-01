find_package(glm CONFIG REQUIRED)

add_library(ar_render STATIC
    src/CullReference.cpp
    src/DirectionalShadow.cpp
    src/EnvironmentLighting.cpp
    src/FreeCameraController.cpp
    src/OpaqueMaterial.cpp
    src/PresentationGraph.cpp
    src/PresentationSpec.cpp
    src/RenderPipeline.cpp
    src/Renderer.cpp
    src/world/GpuResources.cpp
    src/world/SceneResources.cpp
    src/RenderGraph.cpp
    src/graph/RgCompiler.cpp
    src/graph/RgExecutor.cpp
    src/graph/RgResources.cpp
    src/StaticSceneDrawData.cpp
    src/StaticSceneRenderer.cpp
    src/StaticSceneVisibility.cpp
    src/passes/CpuCullReference.cpp
    src/passes/GpuCullPass.cpp
    src/passes/DeferredLightingPassNode.cpp
    src/passes/DeferredLightingPass.cpp
    src/passes/DisplayPass.cpp
    src/passes/DisplayPassNode.cpp
    src/passes/MipChainPass.cpp
    src/passes/GBufferPass.cpp
    src/passes/GBufferPassNode.cpp
    src/passes/OverlayPass.cpp
    src/passes/OverlayPassNode.cpp
    src/passes/ShadowPassNode.cpp
    src/passes/SkyboxPassNode.cpp
    src/passes/ShadowPass.cpp
    src/passes/SkyboxPass.cpp
)
target_include_directories(ar_render
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
        "${PROJECT_SOURCE_DIR}/shaders/shared"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
target_link_libraries(ar_render
    PUBLIC ar_core ar_cxx23 ar_cxx_flags ar_rhi
    PRIVATE ar_assets glm::glm
)
set_target_properties(ar_render PROPERTIES FOLDER "Engine")

if(AR_ENABLE_TEST_HOOKS)
    target_compile_definitions(ar_render PRIVATE AR_ENABLE_TEST_HOOKS=1)
endif()
