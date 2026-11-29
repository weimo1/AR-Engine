find_package(volk CONFIG REQUIRED)
find_package(VulkanMemoryAllocator CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)

add_library(ar_rhi STATIC
    src/vulkan/core/Device.cpp
    src/vulkan/core/QueueScheduler.cpp
    src/vulkan/core/RetireQueue.cpp
    src/vulkan/core/VulkanDevice.cpp
    src/vulkan/core/VulkanLoader.cpp
    src/vulkan/OverlayDraw.cpp
    src/vulkan/Presentation.cpp
    src/vulkan/PresentationCapture.cpp
    src/vulkan/PresentationGraph.cpp
    src/vulkan/PresentationPasses.cpp
    src/vulkan/passes/DeferredLightingPass.cpp
    src/vulkan/passes/DisplayPass.cpp
    src/vulkan/passes/GBufferPass.cpp
    src/vulkan/passes/OverlayPass.cpp
    src/vulkan/passes/ShadowPass.cpp
    src/vulkan/passes/SkyboxPass.cpp
    src/vulkan/RhiSession.cpp
    src/vulkan/ViewportResources.cpp
    src/vulkan/binding/BindingSystem.cpp
    src/vulkan/binding/DescriptorHeapBackend.cpp
    src/vulkan/binding/DescriptorHeapProbe.cpp
    src/vulkan/binding/DescriptorHeapTable.cpp
    src/vulkan/binding/SetBindingBackend.cpp
    src/vulkan/binding/SetBindingTable.cpp
    src/vulkan/execution/CommandContext.cpp
    src/vulkan/execution/GpuTimestampPool.cpp
    src/vulkan/execution/Swapchain.cpp
    src/vulkan/pipeline/DriverPipelineCache.cpp
    src/vulkan/pipeline/PipelineCache.cpp
    src/vulkan/pipeline/PipelineKey.cpp
    src/vulkan/pipeline/ShaderLibrary.cpp
    src/vulkan/pipeline/ShaderValidator.cpp
    src/vulkan/resources/AsyncUploader.cpp
    src/vulkan/resources/BufferStore.cpp
    src/vulkan/resources/FrameStagingRing.cpp
    src/vulkan/resources/ImageStore.cpp
    src/vulkan/resources/ReadbackChannel.cpp
    src/vulkan/resources/SamplerLibrary.cpp
    src/vulkan/resources/SpanAllocator.cpp
    src/vulkan/resources/TransientBufferPool.cpp
    src/vulkan/resources/TransientImagePool.cpp
    src/vulkan/resources/DeviceResources.cpp
    src/vulkan/resources/Transfers.cpp
    src/vulkan/resources/GpuCull.cpp
    src/vulkan/resources/StaticSceneDraw.cpp
    src/vulkan/resources/StaticSceneIndirect.cpp
    src/vulkan/resources/Vma.cpp
)

target_compile_definitions(ar_rhi PRIVATE
    VMA_STATIC_VULKAN_FUNCTIONS=0
    VMA_DYNAMIC_VULKAN_FUNCTIONS=1
)

target_include_directories(ar_rhi
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan"
)

if(AR_ENABLE_TEST_HOOKS)
    target_compile_definitions(ar_rhi PRIVATE AR_ENABLE_TEST_HOOKS=1)
    message(STATUS "ar: rhi test hooks enabled (quarantine and call counters are observable)")
endif()

target_link_libraries(ar_rhi
    PUBLIC
        ar_core
        ar_cxx23
        ar_cxx_flags
    PRIVATE
        volk::volk
        GPUOpen::VulkanMemoryAllocator
        nlohmann_json::nlohmann_json
)

set_target_properties(ar_rhi PROPERTIES FOLDER "Engine")
