find_package(volk CONFIG REQUIRED)
find_package(VulkanMemoryAllocator CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)

set(_ar_rhi_sources
    "${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan/core/CapabilityQuerySession.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan/core/Device.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan/core/ProcessState.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan/core/QueueScheduler.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan/core/RetireQueue.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan/core/VulkanDevice.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan/core/VulkanLoader.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan/binding/BindingSystem.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan/binding/DescriptorHeapBackend.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan/binding/SetBindingBackend.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan/execution/CommandContext.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan/execution/GpuTimestampPool.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan/execution/Swapchain.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan/pipeline/DriverPipelineCache.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan/pipeline/PipelineCache.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan/pipeline/PipelineKey.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan/pipeline/ShaderLibrary.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan/pipeline/ShaderValidator.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan/resources/AsyncUploader.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan/resources/BufferStore.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan/resources/FrameStagingRing.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan/resources/ImageStore.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan/resources/ReadbackChannel.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan/resources/SamplerLibrary.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan/resources/SpanAllocator.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan/resources/TransientBufferPool.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan/resources/TransientImagePool.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan/resources/Vma.cpp"
)

target_sources(ar_engine_lib PRIVATE ${_ar_rhi_sources})
source_group(TREE "${CMAKE_CURRENT_SOURCE_DIR}" PREFIX "rhi" FILES ${_ar_rhi_sources})

set(_ar_rhi_defs
    VMA_STATIC_VULKAN_FUNCTIONS=0
    VMA_DYNAMIC_VULKAN_FUNCTIONS=1
)
if(AR_ENABLE_TEST_HOOKS)
    list(APPEND _ar_rhi_defs AR_ENABLE_TEST_HOOKS=1)
    message(STATUS "ar: rhi test hooks enabled (quarantine and call counters are observable)")
endif()

target_include_directories(ar_engine_lib PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
set_source_files_properties(${_ar_rhi_sources}
    TARGET_DIRECTORY ar_engine_lib
    PROPERTIES
        INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/src;${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan"
        COMPILE_DEFINITIONS "${_ar_rhi_defs}"
)

target_link_libraries(ar_engine_lib
    PRIVATE
        volk::volk
        GPUOpen::VulkanMemoryAllocator
        nlohmann_json::nlohmann_json
)
