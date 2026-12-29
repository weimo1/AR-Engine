find_package(Catch2 3 CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
find_package(Python3 COMPONENTS Interpreter REQUIRED)

if(NOT DEFINED AR_BUILD_IDENTITY_FILE)
    message(FATAL_ERROR "tests require AR_BUILD_IDENTITY_FILE from the identity sidecar")
endif()
if(NOT AR_ENABLE_TEST_HOOKS)
    message(FATAL_ERROR
        "A test-enabled configure requires -DAR_ENABLE_TEST_HOOKS=ON: without the hooks the "
        "flush-failure case would silently disappear from the required case set. Build a "
        "production tree with -DAR_BUILD_TESTS=OFF instead of shrinking the suite.")
endif()
get_filename_component(_ar_identity_dir "${AR_BUILD_IDENTITY_FILE}" DIRECTORY)
get_filename_component(_ar_identity_root "${_ar_identity_dir}/.." ABSOLUTE)
get_filename_component(AR_P0_OUTPUT_ROOT "${_ar_identity_root}/.." ABSOLUTE)
set(AR_TEST_OUTPUT_ROOT "${CMAKE_BINARY_DIR}/test-output")

add_executable(ar_core_tests
    core/test_diagnostics.cpp
    core/test_job_system_and_log_ring.cpp
    core/test_core_utils_and_math.cpp
    core/test_handle_and_memory.cpp
    core/test_job_system_v2.cpp
)
target_link_libraries(ar_core_tests
    PRIVATE
        ar_engine_lib
        Catch2::Catch2WithMain
        nlohmann_json::nlohmann_json
)
target_compile_options(ar_core_tests PRIVATE
    $<$<CXX_COMPILER_ID:MSVC>:/W4>
    $<$<CXX_COMPILER_ID:MSVC>:/permissive->
    $<$<CXX_COMPILER_ID:MSVC>:/utf-8>
)
# The flush fault injection lives in a private core header; it is not part of the public API.
target_include_directories(ar_core_tests
    PRIVATE "${PROJECT_SOURCE_DIR}/engine/core/src"
)
target_compile_definitions(ar_core_tests PRIVATE
    AR_DEFAULT_TEST_OUTPUT_ROOT=u8"${AR_TEST_OUTPUT_ROOT}/$<CONFIG>"
)
if(AR_ENABLE_TEST_HOOKS)
    target_compile_definitions(ar_core_tests PRIVATE AR_ENABLE_TEST_HOOKS=1)
endif()

set(AR_REQUIRED_CORE_CASES
    core-normal-close
    core-open-failed
    core-json-escaping
    core-quota
    core-quota-cumulative
    core-summary-truncated
    core-repeat-finish
    core-late-event
    report-unwritable
    core-flush-failure
    core-capability-combinations
    core-summary-conflicts
    core-event-encoding-failure
    core-job-system-and-log-ring
    core-utils-and-math
    core-handle-and-memory
    core-job-system-v2
)
foreach(case IN LISTS AR_REQUIRED_CORE_CASES)
    add_test(NAME ${case} COMMAND ar_core_tests "[${case}]")
    set_tests_properties(${case} PROPERTIES
        ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>"
    )
endforeach()

set(AR_REQUIRED_RHI_CASES
    rhi-request-validation
    rhi-loader-unavailable
    rhi-loader-symbol-missing
    rhi-device-none
    rhi-device-index-out-of-range
    rhi-api-version-unsupported
    rhi-api-variant-unsupported
    rhi-instance-incompatible
    rhi-instance-init-failed
    rhi-extension-query-failed
    rhi-device-extension-query-failed
    rhi-enumeration-incomplete
    rhi-device-version-insufficient
    rhi-descriptor-heap-present
    rhi-cleanup-instance-retained
    rhi-repeat-close
    rhi-report-after-close
    rhi-quarantine-reopen
    rhi-device-caps-immutable
    rhi-queue-timeline-sync-point
    rhi-retire-queue-deferred-reclaim
    rhi-resource-multimip-and-view-cache
    rhi-sampler-presets-dedup
    rhi-image-destroy-cascade-views
    rhi-transient-pool-reuse-and-ttl
    rhi-staging-ring-wrap
    rhi-async-uploader-cross-queue-sync
    rhi-span-allocator-coalesce
    rhi-readback-async-poll
    rhi-binding-set-and-heap-parity
    rhi-binding-slot-retire-no-hazard
    rhi-cmd-offscreen-compute-and-graphics
    rhi-gpu-timings-dynamic-passes
    rhi-swapchain-resize-no-leak
    shader-shared-dto-layout-parity
    rhi-format-features-and-access
    rhi-shader-library-load-and-route
    rhi-shader-validator-mismatch-reject
    rhi-pipeline-key-dedup-and-collision
    rhi-pipeline-dynamic-viewport-no-rebuild
    rhi-driver-cache-roundtrip
    rhi-driver-cache-corrupt-and-mismatch-fallback
    rhi-pipeline-hot-reload-retire-safety
)

# A stub loader, so loader/instance/enumeration/cleanup branches run without a GPU.
find_package(VulkanHeaders CONFIG REQUIRED)
add_library(ar_rhi_fixture SHARED support/rhi_fixture/FixtureLoader.cpp)
target_link_libraries(ar_rhi_fixture PRIVATE Vulkan::Headers ar_cxx23 ar_cxx_flags)
target_compile_options(ar_rhi_fixture PRIVATE
    $<$<CXX_COMPILER_ID:MSVC>:/W4>
    $<$<CXX_COMPILER_ID:MSVC>:/permissive->
    $<$<CXX_COMPILER_ID:MSVC>:/utf-8>
)
# The fixture exports the plain C entry point the loader contract names.
set_target_properties(ar_rhi_fixture PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS ON)

add_executable(ar_rhi_tests
    rhi/test_rhi_session.cpp
    rhi/test_rhi_device_and_queue.cpp
    rhi/test_rhi_resources.cpp
    rhi/test_rhi_pools_and_uploads.cpp
    rhi/test_rhi_binding.cpp
    rhi/test_rhi_execution.cpp
    rhi/test_rhi_shader_and_pipeline.cpp
)
target_link_libraries(ar_rhi_tests
    PRIVATE
        ar_engine_lib
        nlohmann_json::nlohmann_json
        Catch2::Catch2WithMain
)
target_include_directories(ar_rhi_tests
    PRIVATE
        "${PROJECT_SOURCE_DIR}/engine/rhi/src"
        "${PROJECT_SOURCE_DIR}/shaders/shared"
)
target_compile_definitions(ar_rhi_tests PRIVATE
    AR_ENABLE_TEST_HOOKS=1
    AR_DEFAULT_TEST_OUTPUT_ROOT=u8"${AR_TEST_OUTPUT_ROOT}/$<CONFIG>"
)
add_dependencies(ar_rhi_tests ar_rhi_fixture)
foreach(case IN LISTS AR_REQUIRED_RHI_CASES)
    add_test(NAME ${case} COMMAND ar_rhi_tests "[${case}]")
    set_tests_properties(${case} PROPERTIES
        ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>"
    )
endforeach()

set_tests_properties(rhi-device-caps-immutable rhi-queue-timeline-sync-point rhi-resource-multimip-and-view-cache rhi-sampler-presets-dedup rhi-image-destroy-cascade-views rhi-transient-pool-reuse-and-ttl rhi-staging-ring-wrap rhi-async-uploader-cross-queue-sync rhi-readback-async-poll rhi-binding-set-and-heap-parity rhi-binding-slot-retire-no-hazard rhi-cmd-offscreen-compute-and-graphics rhi-gpu-timings-dynamic-passes rhi-swapchain-resize-no-leak rhi-format-features-and-access rhi-shader-library-load-and-route rhi-shader-validator-mismatch-reject rhi-pipeline-dynamic-viewport-no-rebuild rhi-driver-cache-roundtrip rhi-driver-cache-corrupt-and-mismatch-fallback rhi-pipeline-hot-reload-retire-safety PROPERTIES LABELS gpu TIMEOUT 45
    ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>;VK_VALIDATION_VALIDATE_SYNC=1")

set(AR_REQUIRED_RUNTIME_CASES
    runtime-rollback
    runtime-device-none
    runtime-device-index-invalid
    runtime-cleanup-failure
    runtime-cleanup-empty
    runtime-quarantine-reopen
    runtime-repeat-close
    runtime-summary-capability
    runtime-system-inspect
    runtime-system-development
    runtime-require-product
    runtime-mode-mismatch
    runtime-diagnostic-create-failure
    runtime-summary-output-failure
    runtime-capability-encode-failure
    runtime-destructor
    runtime-observation-settings
    rhi-descriptor-heap-scene-layout
    rhi-overlay-texture-registry
    sample-resize
    sample-camera-view-update
    sample-static-scene-heap-gbuffer
    sample-static-scene-heap-gpu-driven
    sample-directional-shadow-parity
    sample-free-camera-shadows
    sample-debug-views-and-overlay
    sample-four-config-benchmark-parity
    sample-offscreen-viewport-parity
    sample-skybox-and-pbr-parity
    sample-transparency-mode-switch-parity
    sample-runtime-temporal-history
    sample-runtime-taa-parity
)

add_executable(ar_runtime_tests
    runtime/test_runtime_session.cpp
    runtime/test_observation_settings.cpp
    runtime/test_skybox_and_pbr_parity.cpp
    support/render/StaticSceneRenderer.cpp
)
target_link_libraries(ar_runtime_tests
    PRIVATE
        ar_engine_lib
        Catch2::Catch2WithMain
        nlohmann_json::nlohmann_json
)
# The runtime cases read the rhi process counters and quarantine flag, which are private hooks.
target_include_directories(ar_runtime_tests
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}"
        "${PROJECT_SOURCE_DIR}/engine/rhi/src"
        "${PROJECT_SOURCE_DIR}/engine/render/src"
        "${PROJECT_SOURCE_DIR}/engine/runtime/src"
)
target_compile_definitions(ar_runtime_tests PRIVATE
    AR_ENABLE_TEST_HOOKS=1
    AR_DEFAULT_TEST_OUTPUT_ROOT=u8"${AR_TEST_OUTPUT_ROOT}/$<CONFIG>"
    AR_TEST_SHADER_DIR=u8"${CMAKE_BINARY_DIR}/shaders/$<CONFIG>"
    AR_SHOWROOM_DEPLOYED_DIR=u8"$<TARGET_FILE_DIR:ar_engine>/content/showroom"
    AR_TRIANGLE_EXECUTABLE=u8"$<TARGET_FILE:ar_engine>"
)
add_dependencies(ar_runtime_tests ar_rhi_fixture ar_engine_shaders ar_engine)
foreach(case IN LISTS AR_REQUIRED_RUNTIME_CASES)
    add_test(NAME ${case} COMMAND ar_runtime_tests "[${case}]")
    set_tests_properties(${case} PROPERTIES
        ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>"
    )
endforeach()
# These two open the machine's real Vulkan loader. The label lets a machine without one (the
# hosted CI runner) leave them out with `ctest -LE gpu`; keep it in step with gpu_cases in
# workflow/p0-checks.json.
set_tests_properties(runtime-system-inspect runtime-system-development PROPERTIES LABELS gpu)
set_tests_properties(sample-resize sample-camera-view-update sample-static-scene-heap-gbuffer sample-static-scene-heap-gpu-driven sample-directional-shadow-parity sample-free-camera-shadows sample-debug-views-and-overlay sample-four-config-benchmark-parity sample-offscreen-viewport-parity sample-skybox-and-pbr-parity sample-transparency-mode-switch-parity sample-runtime-temporal-history sample-runtime-taa-parity PROPERTIES LABELS gpu TIMEOUT 90
    ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>;VK_VALIDATION_VALIDATE_SYNC=1")

add_executable(ar_platform_tests platform/test_window.cpp platform/test_window_input.cpp)
target_link_libraries(ar_platform_tests PRIVATE ar_engine_lib Catch2::Catch2WithMain)
target_include_directories(ar_platform_tests PRIVATE "${PROJECT_SOURCE_DIR}/engine/platform/src")
foreach(case IN ITEMS platform-window-create platform-window-vulkan-extensions platform-input-state platform-window-input)
    add_test(NAME ${case} COMMAND ar_platform_tests "[${case}]")
    set_tests_properties(${case} PROPERTIES TIMEOUT 15)
endforeach()
set_tests_properties(platform-window-vulkan-extensions PROPERTIES LABELS gpu)

find_package(Stb REQUIRED)
add_executable(ar_sample_harness triangle/sample_harness.cpp)
target_include_directories(ar_sample_harness SYSTEM PRIVATE "${Stb_INCLUDE_DIR}")
add_dependencies(ar_sample_harness ar_engine_shaders ar_engine_content)
target_link_libraries(ar_sample_harness PRIVATE ar_engine_lib)
target_compile_definitions(ar_sample_harness PRIVATE
    AR_SAMPLE_HARNESS_SHADER_DIR=u8"${CMAKE_BINARY_DIR}/shaders/$<CONFIG>"
    AR_SAMPLE_HARNESS_CONTENT_DIR=u8"$<TARGET_FILE_DIR:ar_engine>/content"
    AR_SAMPLE_HARNESS_OUTPUT_ROOT=u8"${CMAKE_BINARY_DIR}/sample-output/$<CONFIG>"
)
set_target_properties(ar_sample_harness PROPERTIES FOLDER "TestSupport")

add_test(NAME sample-clear-frames
    COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/triangle/check_clear_frames.py"
        "$<TARGET_FILE:ar_sample_harness>" "${AR_TEST_OUTPUT_ROOT}/$<CONFIG>" "$<CONFIG>" clear
)
add_executable(ar_verify_screenshot triangle/verify_screenshot.cpp)
target_include_directories(ar_verify_screenshot SYSTEM PRIVATE "${Stb_INCLUDE_DIR}")
target_link_libraries(ar_verify_screenshot PRIVATE ar_cxx23 ar_cxx_flags)
set_target_properties(ar_verify_screenshot PROPERTIES FOLDER "TestSupport")
add_test(NAME shader-build COMMAND ${CMAKE_COMMAND}
    "-DVALIDATOR=${AR_SPIRV_VAL}" "-DSHADER_DIR=${CMAKE_BINARY_DIR}/shaders/$<CONFIG>"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/triangle/check_shaders.cmake")
add_test(NAME shader-build-pipeline
    COMMAND ${Python3_EXECUTABLE} -B "${CMAKE_CURRENT_SOURCE_DIR}/triangle/check_shader_pipeline.py"
        --compiler "${PROJECT_SOURCE_DIR}/scripts/compile_shader.py"
        --glslc "${AR_GLSLC}"
        --spirv-val "${AR_SPIRV_VAL}"
        --output-root "${AR_TEST_OUTPUT_ROOT}/$<CONFIG>"
        --built-manifest "${CMAKE_BINARY_DIR}/shaders/$<CONFIG>/shader-manifest.json"
        --config "$<CONFIG>"
)
add_test(NAME shader-reflect-rejects-offset-drift
    COMMAND ${Python3_EXECUTABLE} -B "${CMAKE_CURRENT_SOURCE_DIR}/triangle/check_shader_reflect.py"
        --mode offset-drift
        --compiler "${PROJECT_SOURCE_DIR}/scripts/compile_shader.py"
        --glslc "${AR_GLSLC}"
        --spirv-val "${AR_SPIRV_VAL}"
        --reflector "$<TARGET_FILE:ar_shader_reflect>"
        --shader-root "${PROJECT_SOURCE_DIR}/shaders"
        --output-root "${AR_TEST_OUTPUT_ROOT}/$<CONFIG>"
        --config "$<CONFIG>"
)
add_test(NAME shader-reflect-rejects-push-overflow
    COMMAND ${Python3_EXECUTABLE} -B "${CMAKE_CURRENT_SOURCE_DIR}/triangle/check_shader_reflect.py"
        --mode push-overflow
        --compiler "${PROJECT_SOURCE_DIR}/scripts/compile_shader.py"
        --glslc "${AR_GLSLC}"
        --spirv-val "${AR_SPIRV_VAL}"
        --reflector "$<TARGET_FILE:ar_shader_reflect>"
        --shader-root "${PROJECT_SOURCE_DIR}/shaders"
        --output-root "${AR_TEST_OUTPUT_ROOT}/$<CONFIG>"
        --config "$<CONFIG>"
)
set_tests_properties(sample-clear-frames PROPERTIES
    LABELS gpu TIMEOUT 50 ENVIRONMENT "VK_VALIDATION_VALIDATE_SYNC=1"
)

# F5 launches the executable directly, so CTest's ENVIRONMENT property does not apply.
foreach(test_target IN ITEMS ar_core_tests ar_rhi_tests ar_runtime_tests)
    set_target_properties(${test_target} PROPERTIES
        VS_DEBUGGER_ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>"
    )
endforeach()

# Each translation unit below includes exactly one public header, so a successful compile is
# the self-containment proof. The test only asserts the objects for this configuration exist.
add_library(ar_public_header_probe OBJECT
    public_headers/header_assets_requests.cpp
    public_headers/header_assets_asset_types.cpp
    public_headers/header_assets_asset_id.cpp
    public_headers/header_assets_texture_asset.cpp
    public_headers/header_assets_material_asset.cpp
    public_headers/header_assets_mesh_asset.cpp
    public_headers/header_assets_environment_asset.cpp
    public_headers/header_assets_asset_importer.cpp
    public_headers/header_assets_asset_store.cpp
    public_headers/header_assets_static_asset_cache.cpp
    public_headers/header_error.cpp
    public_headers/header_build_info.cpp
    public_headers/header_diagnostics.cpp
    public_headers/header_core_profile.cpp
    public_headers/header_core_job_system.cpp
    public_headers/header_core_assert.cpp
    public_headers/header_core_bit_flags.cpp
    public_headers/header_core_bounds.cpp
    public_headers/header_core_clock.cpp
    public_headers/header_core_color.cpp
    public_headers/header_core_cvar.cpp
    public_headers/header_core_hash.cpp
    public_headers/header_core_math.cpp
    public_headers/header_core_handle.cpp
    public_headers/header_core_slot_pool.cpp
    public_headers/header_core_memory.cpp
    public_headers/header_core_thread_affinity.cpp
    public_headers/header_core_uuid.cpp
    public_headers/header_rhi_loader_source.cpp
    public_headers/header_rhi_capabilities.cpp
    public_headers/header_rhi_handles.cpp
    public_headers/header_rhi_types.cpp
    public_headers/header_rhi_queue.cpp
    public_headers/header_rhi_device.cpp
    public_headers/header_rhi_buffer.cpp
    public_headers/header_rhi_buffer_pool.cpp
    public_headers/header_rhi_frame_data.cpp
    public_headers/header_rhi_image.cpp
    public_headers/header_rhi_image_pool.cpp
    public_headers/header_rhi_sampler.cpp
    public_headers/header_rhi_span_allocator.cpp
    public_headers/header_rhi_uploader.cpp
    public_headers/header_rhi_readback.cpp
    public_headers/header_rhi_binding.cpp
    public_headers/header_rhi_shader.cpp
    public_headers/header_rhi_pipeline.cpp
    public_headers/header_rhi_command_context.cpp
    public_headers/header_rhi_swapchain.cpp
    public_headers/header_rhi_gpu_timings.cpp
    public_headers/header_rhi_query.cpp
    public_headers/header_runtime_config.cpp
    public_headers/header_runtime_environment_types.cpp
    public_headers/header_runtime_observation_settings.cpp
    public_headers/header_runtime_session.cpp
    public_headers/header_runtime_frame_types.cpp
    public_headers/header_runtime_presentation_types.cpp
    public_headers/header_runtime_scene_outline.cpp
    public_headers/header_runtime_scene_edits.cpp
    public_headers/header_runtime_static_scene_session.cpp
    public_headers/header_render_frame_profile.cpp
    public_headers/header_render_debug_view_resolver.cpp
    public_headers/header_render_frame_output.cpp
    public_headers/header_render_frame_timings.cpp
    public_headers/header_render_overlay_types.cpp
    public_headers/header_render_presentation_spec.cpp
    public_headers/header_render_static_scene_draw.cpp
    public_headers/header_render_environment_settings.cpp
    public_headers/header_render_shared_sampler_slots.cpp
    public_headers/header_render_binding_trace.cpp
    public_headers/header_render_graph_types.cpp
    public_headers/header_render_pass_context.cpp
    public_headers/header_render_graph.cpp
    public_headers/header_render_view.cpp
    public_headers/header_render_overlay_data.cpp
    public_headers/header_render_pipeline.cpp
    public_headers/header_render_pipeline_types.cpp
    public_headers/header_render_renderer.cpp
    public_headers/header_render_world_upload_stats.cpp
    public_headers/header_render_render_world.cpp
    public_headers/header_render_static_scene_visibility.cpp
    public_headers/header_render_frame_capture.cpp
    public_headers/header_render_frame_telemetry.cpp
    public_headers/header_render_view_preparation.cpp
    public_headers/header_render_temporal_camera.cpp
    public_headers/header_render_frame.cpp
    public_headers/header_render_prepared_view.cpp
    public_headers/header_render_directional_shadow.cpp
    public_headers/header_render_environment_lighting.cpp
    public_headers/header_render_environment_resources.cpp
    public_headers/header_render_environment_upload.cpp
    public_headers/header_render_overlay_resources.cpp
    public_headers/header_render_viewport_targets.cpp
    public_headers/header_render_cull_reference.cpp
    public_headers/header_render_free_camera_controller.cpp
    public_headers/header_render_opaque_material.cpp
    public_headers/header_render_static_render_input.cpp
    public_headers/header_render_static_scene_draw_data.cpp
    public_headers/header_platform_window.cpp
    public_headers/header_platform_window_input.cpp
    public_headers/header_scene_static_scene.cpp
)
target_link_libraries(ar_public_header_probe PRIVATE ar_engine_lib)
add_test(NAME public-headers
    COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/check_public_headers.py"
        --search-root "${CMAKE_CURRENT_BINARY_DIR}"
        --configuration "$<CONFIG>"
)

add_executable(ar_identity_probe
    identity_probe/main.cpp
)
target_link_libraries(ar_identity_probe
    PRIVATE
        ar_engine_lib
        nlohmann_json::nlohmann_json
)
target_include_directories(ar_identity_probe
    PRIVATE "${PROJECT_SOURCE_DIR}/engine/core/src"
)

add_test(NAME build-identity
    COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/check_build_identity.py"
        --probe "$<TARGET_FILE:ar_identity_probe>"
        --python "${Python3_EXECUTABLE}"
        --identity-script "${PROJECT_SOURCE_DIR}/scripts/validation/build_identity.py"
        --snapshot "${PROJECT_SOURCE_DIR}"
        --output-root "${AR_P0_OUTPUT_ROOT}"
        --metadata-dir "${AR_P0_OUTPUT_ROOT}/metadata"
        --configuration "$<CONFIG>"
        --test-hooks "$<IF:$<BOOL:${AR_ENABLE_TEST_HOOKS}>,on,off>"
)

# Visual Studio solution folders. The suites are the entry points a developer runs; the
# fixture loader and the two probes only exist to serve them.
set_target_properties(ar_core_tests ar_rhi_tests ar_runtime_tests ar_platform_tests
    PROPERTIES FOLDER "Tests")
set_target_properties(ar_rhi_fixture ar_identity_probe ar_public_header_probe
    PROPERTIES FOLDER "TestSupport")

add_test(NAME sample-gbuffer-probes
    COMMAND ${Python3_EXECUTABLE} -B "${CMAKE_CURRENT_SOURCE_DIR}/triangle/check_gbuffer.py"
        "$<TARGET_FILE:ar_sample_harness>" "${AR_TEST_OUTPUT_ROOT}/$<CONFIG>" "$<CONFIG>")
set_tests_properties(sample-gbuffer-probes PROPERTIES
    LABELS "gpu"
    ENVIRONMENT "VK_VALIDATION_VALIDATE_SYNC=1")

add_test(NAME sample-bindless-material-probes
    COMMAND ${Python3_EXECUTABLE} -B "${CMAKE_CURRENT_SOURCE_DIR}/triangle/check_gbuffer.py"
        "$<TARGET_FILE:ar_sample_harness>" "${AR_TEST_OUTPUT_ROOT}/$<CONFIG>" "$<CONFIG>"
        --bindless-materials)
set_tests_properties(sample-bindless-material-probes PROPERTIES
    LABELS "gpu"
    ENVIRONMENT "VK_VALIDATION_VALIDATE_SYNC=1")

add_test(NAME sample-static-scene-gpu-driven
    COMMAND ${Python3_EXECUTABLE} -B "${CMAKE_CURRENT_SOURCE_DIR}/triangle/check_static_scene_gpu_driven.py"
        "$<TARGET_FILE:ar_sample_harness>" "${AR_TEST_OUTPUT_ROOT}/$<CONFIG>" "$<CONFIG>")
set_tests_properties(sample-static-scene-gpu-driven PROPERTIES
    LABELS "gpu"
    ENVIRONMENT "VK_VALIDATION_VALIDATE_SYNC=1")

add_test(NAME sample-hdr-lighting-probes
    COMMAND ${Python3_EXECUTABLE} -B "${CMAKE_CURRENT_SOURCE_DIR}/triangle/check_hdr_lighting.py"
        "$<TARGET_FILE:ar_sample_harness>" "${AR_TEST_OUTPUT_ROOT}/$<CONFIG>" "$<CONFIG>")
set_tests_properties(sample-hdr-lighting-probes PROPERTIES
    LABELS "gpu"
    ENVIRONMENT "VK_VALIDATION_VALIDATE_SYNC=1")

add_test(NAME sample-ibl-probes
    COMMAND ${Python3_EXECUTABLE} -B "${CMAKE_CURRENT_SOURCE_DIR}/triangle/check_ibl.py"
        "$<TARGET_FILE:ar_sample_harness>" "${AR_TEST_OUTPUT_ROOT}/$<CONFIG>" "$<CONFIG>")
set_tests_properties(sample-ibl-probes PROPERTIES
    LABELS "gpu"
    ENVIRONMENT "VK_VALIDATION_VALIDATE_SYNC=1")

add_test(NAME sample-descriptor-heap-scene-parity
    COMMAND ${Python3_EXECUTABLE} -B "${CMAKE_CURRENT_SOURCE_DIR}/triangle/check_descriptor_heap_scene.py"
        "$<TARGET_FILE:ar_sample_harness>" "${AR_TEST_OUTPUT_ROOT}/$<CONFIG>" "$<CONFIG>")
set_tests_properties(sample-descriptor-heap-scene-parity PROPERTIES
    LABELS "gpu" TIMEOUT 60
    ENVIRONMENT "VK_VALIDATION_VALIDATE_SYNC=1")

add_executable(ar_render_tests
    render/test_cull_reference.cpp
    render/test_directional_shadow.cpp
    render/test_environment_lighting.cpp
    render/test_frame_capture.cpp
    render/test_frame_telemetry_and_view_prep.cpp
    render/test_instance_buffers.cpp
    render/test_instance_table.cpp
    render/test_frame_view.cpp
    render/test_free_camera.cpp
    render/test_presentation_spec.cpp
    render/test_render_graph_v2.cpp
    render/RenderGraphTestSupport.h
    render/test_geometry_passes_gpu.cpp
    render/test_hzb_occlusion.cpp
    render/test_sdsm_adaptive_csm.cpp
    render/test_lighting_passes_gpu.cpp
    render/test_pipeline_passes_gpu.cpp
    render/test_transparency_passes_gpu.cpp
    render/test_gtao_passes_gpu.cpp
    render/test_temporal_foundation.cpp
    render/test_taa_resolve.cpp
    render/test_sharpen_and_temporal_gtao.cpp
    render/test_render_display_and_overlay.cpp
    render/test_render_scene_passes.cpp
    render/test_static_scene_draw_data.cpp
    render/test_static_scene_visibility.cpp
    render/test_viewport_and_overlay_resources.cpp
    support/render/HzbReference.cpp
    support/render/SdsmReference.cpp
    support/render/StaticSceneRenderer.cpp
)
target_link_libraries(ar_render_tests PRIVATE ar_engine_lib Catch2::Catch2WithMain)
target_include_directories(ar_render_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${PROJECT_SOURCE_DIR}/engine/render/src"
)
add_dependencies(ar_render_tests ar_engine_shaders)
target_compile_definitions(ar_render_tests PRIVATE
    AR_DEFAULT_TEST_OUTPUT_ROOT=u8"${AR_TEST_OUTPUT_ROOT}/$<CONFIG>"
    AR_TEST_SHADER_DIR=u8"${CMAKE_BINARY_DIR}/shaders/$<CONFIG>"
)
if(AR_ENABLE_TEST_HOOKS)
    target_compile_definitions(ar_render_tests PRIVATE AR_ENABLE_TEST_HOOKS=1)
endif()
set_target_properties(ar_render_tests PROPERTIES
    FOLDER "Tests"
    VS_DEBUGGER_ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>"
)
add_test(NAME render-culling-reference COMMAND ar_render_tests "[render-culling-reference]")
add_test(NAME render-directional-shadow COMMAND ar_render_tests "[render-directional-shadow]")
set_tests_properties(render-directional-shadow PROPERTIES
    ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>"
)
add_test(NAME render-environment-lighting COMMAND ar_render_tests "[render-environment-lighting]")
add_test(NAME render-environment-bake COMMAND ar_render_tests "[render-environment-bake]")
add_test(NAME render-frame-capture COMMAND ar_render_tests "[render-frame-capture]")
add_test(NAME render-frame-telemetry-and-view-prep COMMAND ar_render_tests "[render-frame-telemetry-and-view-prep]")
add_test(NAME render-viewport-and-overlay-resources COMMAND ar_render_tests "[render-viewport-and-overlay-resources]")
add_test(NAME render-frame-view COMMAND ar_render_tests "[render-frame-view]")
add_test(NAME render-free-camera COMMAND ar_render_tests "[render-free-camera]")
add_test(NAME render-presentation-spec COMMAND ar_render_tests "[render-presentation-spec]")
add_test(NAME render-graph-dead-pass-cull COMMAND ar_render_tests "[render-graph-dead-pass-cull]")
add_test(NAME render-graph-subresource-sync2-barriers COMMAND ar_render_tests "[render-graph-subresource-sync2-barriers]")
add_test(NAME render-graph-cycle-and-uninit-reject COMMAND ar_render_tests "[render-graph-cycle-and-uninit-reject]")
add_test(NAME render-graph-zero-heap-steady-state COMMAND ar_render_tests "[render-graph-zero-heap-steady-state]")
add_test(NAME render-graph-gpu-exec-and-rollback COMMAND ar_render_tests "[render-graph-gpu-exec-and-rollback]")
set_tests_properties(render-graph-gpu-exec-and-rollback PROPERTIES
    LABELS "gpu" TIMEOUT 60
    ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>;VK_VALIDATION_VALIDATE_SYNC=1"
)
add_test(NAME render-gpu-vs-cpu-cull-parity COMMAND ar_render_tests "[render-gpu-vs-cpu-cull-parity]")
set_tests_properties(render-gpu-vs-cpu-cull-parity PROPERTIES
    LABELS "gpu" TIMEOUT 60
    ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>;VK_VALIDATION_VALIDATE_SYNC=1"
)
add_test(NAME render-gbuffer-input-validation COMMAND ar_render_tests "[render-gbuffer-input-validation]")
add_test(NAME render-gbuffer-direct-indirect-parity COMMAND ar_render_tests "[render-gbuffer-direct-indirect-parity]")
set_tests_properties(render-gbuffer-direct-indirect-parity PROPERTIES
    LABELS "gpu" TIMEOUT 60
    ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>;VK_VALIDATION_VALIDATE_SYNC=1"
)
add_test(NAME render-hzb-cpu-reference COMMAND ar_render_tests "[render-hzb-cpu-reference]")
add_test(NAME render-hzb-pyramid-and-query-gpu COMMAND ar_render_tests "[render-hzb-pyramid-and-query-gpu]")
set_tests_properties(render-hzb-pyramid-and-query-gpu PROPERTIES
    LABELS "gpu" TIMEOUT 90
    ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>;VK_VALIDATION_VALIDATE_SYNC=1"
)
add_test(NAME render-hzb-depth-prepass-and-cull-gpu COMMAND ar_render_tests "[render-hzb-depth-prepass-and-cull-gpu]")
set_tests_properties(render-hzb-depth-prepass-and-cull-gpu PROPERTIES
    LABELS "gpu" TIMEOUT 90
    ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>;VK_VALIDATION_VALIDATE_SYNC=1"
)
add_test(NAME render-hzb-twopass-occlusion-gpu COMMAND ar_render_tests "[render-hzb-twopass-occlusion-gpu]")
set_tests_properties(render-hzb-twopass-occlusion-gpu PROPERTIES
    LABELS "gpu" TIMEOUT 90
    ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>;VK_VALIDATION_VALIDATE_SYNC=1"
)
add_test(NAME render-sdsm-cpu-reference COMMAND ar_render_tests "[render-sdsm-cpu-reference]")
add_test(NAME render-sdsm-depth-range-gpu COMMAND ar_render_tests "[render-sdsm-depth-range-gpu]")
set_tests_properties(render-sdsm-depth-range-gpu PROPERTIES
    LABELS "gpu" TIMEOUT 90
    ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>;VK_VALIDATION_VALIDATE_SYNC=1"
)
add_test(NAME render-sdsm-cascade-prepare-gpu COMMAND ar_render_tests "[render-sdsm-cascade-prepare-gpu]")
set_tests_properties(render-sdsm-cascade-prepare-gpu PROPERTIES
    LABELS "gpu" TIMEOUT 90
    ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>;VK_VALIDATION_VALIDATE_SYNC=1"
)
add_test(NAME render-sdsm-pipeline-gpu COMMAND ar_render_tests "[render-sdsm-pipeline-gpu]")
set_tests_properties(render-sdsm-pipeline-gpu PROPERTIES
    LABELS "gpu" TIMEOUT 120
    ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>;VK_VALIDATION_VALIDATE_SYNC=1"
)
add_test(NAME render-sdsm-stability-gpu COMMAND ar_render_tests "[render-sdsm-stability-gpu]")
set_tests_properties(render-sdsm-stability-gpu PROPERTIES
    LABELS "gpu" TIMEOUT 120
    ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>;VK_VALIDATION_VALIDATE_SYNC=1"
)
add_test(NAME render-scene-cull-reference COMMAND ar_render_tests "[render-scene-cull-reference]")
add_test(NAME render-display-and-overlay-set-heap-parity COMMAND ar_render_tests "[render-display-and-overlay-set-heap-parity]")
set_tests_properties(render-display-and-overlay-set-heap-parity PROPERTIES
    LABELS "gpu" TIMEOUT 60
    ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>;VK_VALIDATION_VALIDATE_SYNC=1"
)
add_test(NAME render-static-scene-draw-data COMMAND ar_render_tests "[render-static-scene-draw-data]")
add_test(NAME render-static-scene-visibility COMMAND ar_render_tests "[render-static-scene-visibility]")

add_executable(ar_assets_tests
    assets/test_static_asset.cpp
    assets/test_hdr_and_pbr_material.cpp
    assets/test_scene_hierarchy.cpp
    support/render/StaticSceneRenderer.cpp
)
target_link_libraries(ar_assets_tests PRIVATE ar_engine_lib Catch2::Catch2WithMain)
target_include_directories(ar_assets_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${PROJECT_SOURCE_DIR}/engine/runtime/src"
)
add_dependencies(ar_assets_tests ar_engine_content)
target_compile_definitions(ar_assets_tests PRIVATE
    AR_DEFAULT_TEST_OUTPUT_ROOT=u8"${AR_TEST_OUTPUT_ROOT}/$<CONFIG>"
    AR_SHOWROOM_DEPLOYED_DIR=u8"$<TARGET_FILE_DIR:ar_engine>/content/showroom"
)
# Direct Visual Studio launches need the same output root as CTest.
set_target_properties(ar_assets_tests PROPERTIES
    FOLDER "Tests"
    VS_DEBUGGER_ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>"
)
add_test(NAME assets-static-gltf COMMAND ar_assets_tests "[assets-static-gltf]")
add_test(NAME assets-immutable-and-versions COMMAND ar_assets_tests "[assets-immutable-and-versions]")
add_test(NAME assets-opaque-material COMMAND ar_assets_tests "[assets-opaque-material]")
add_test(NAME assets-hdr-and-pbr-material COMMAND ar_assets_tests "[assets-hdr-and-pbr-material]")
set_tests_properties(assets-static-gltf assets-immutable-and-versions assets-opaque-material assets-hdr-and-pbr-material PROPERTIES
    ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>")
add_test(NAME scene-static-roundtrip COMMAND ar_assets_tests "[scene-static-roundtrip]")
add_test(NAME scene-hierarchy-and-migration COMMAND ar_assets_tests "[scene-hierarchy-and-migration]")
set_tests_properties(scene-static-roundtrip scene-hierarchy-and-migration PROPERTIES
    ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>")

add_dependencies(ar_rhi_tests ar_engine_shaders)
target_compile_definitions(ar_rhi_tests PRIVATE
    AR_TEST_SHADER_DIR=u8"${CMAKE_BINARY_DIR}/shaders/$<CONFIG>"
    AR_GPU_CULL_SHADER=u8"${CMAKE_BINARY_DIR}/shaders/$<CONFIG>/gpu_cull.comp.spv"
    AR_HEAP_PROBE_SHADER=u8"${CMAKE_BINARY_DIR}/shaders/$<CONFIG>/heap_probe.comp.spv"
    AR_BINDLESS_PARITY_SHADER=u8"${CMAKE_BINARY_DIR}/shaders/$<CONFIG>/rhi_bindless_parity.comp.spv"
    AR_OFFSCREEN_QUAD_VERT_SHADER=u8"${CMAKE_BINARY_DIR}/shaders/$<CONFIG>/rhi_offscreen_quad.vert.spv"
    AR_OFFSCREEN_QUAD_FRAG_SHADER=u8"${CMAKE_BINARY_DIR}/shaders/$<CONFIG>/rhi_offscreen_quad.frag.spv")

find_package(imgui CONFIG REQUIRED)
find_package(imguizmo CONFIG REQUIRED)
add_executable(ar_app_tests
    triangle/test_app_paths.cpp
    triangle/test_benchmark_run.cpp
    triangle/test_editor_workbench.cpp
    triangle/test_editor_command_service.cpp
    triangle/test_render_config.cpp
    "${PROJECT_SOURCE_DIR}/editor/app/EditorActions.cpp"
)
target_include_directories(ar_app_tests PRIVATE "${PROJECT_SOURCE_DIR}/engine/render/src")
target_link_libraries(ar_app_tests PRIVATE ar_editor_workbench Catch2::Catch2WithMain)
if(WIN32)
    target_link_libraries(ar_app_tests PRIVATE comdlg32)
endif()
add_dependencies(ar_app_tests ar_engine)
target_compile_definitions(ar_app_tests PRIVATE
    AR_DEFAULT_TEST_OUTPUT_ROOT=u8"${AR_TEST_OUTPUT_ROOT}/$<CONFIG>"
    AR_SHOWROOM_SOURCE_DIR=u8"${PROJECT_SOURCE_DIR}/editor/content/showroom"
    AR_SHOWROOM_DEPLOYED_DIR=u8"$<TARGET_FILE_DIR:ar_engine>/content/showroom"
    AR_PACKAGE_PRESETS_DIR=u8"$<TARGET_FILE_DIR:ar_engine>/presets"
    AR_TRIANGLE_DEPLOYED_SHADER_DIR=u8"$<TARGET_FILE_DIR:ar_engine>/shaders"
)
set_target_properties(ar_app_tests PROPERTIES
    FOLDER "Tests"
    VS_DEBUGGER_ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>"
)
add_test(NAME app-paths-and-showroom-cli COMMAND ar_app_tests "[app-paths-and-showroom-cli]")
add_test(NAME app-benchmark-run COMMAND ar_app_tests "[app-benchmark-run]")
add_test(NAME editor-input-routing COMMAND ar_app_tests "[editor-input-routing]")
add_test(NAME editor-render-config COMMAND ar_app_tests "[editor-render-config]")
add_test(NAME editor-layout-and-selection COMMAND ar_app_tests "[editor-layout-and-selection]")
add_test(NAME editor-material-transactions COMMAND ar_app_tests "[editor-material-transactions]")
add_test(NAME editor-scene-picking-and-gizmo COMMAND ar_app_tests "[editor-scene-picking-and-gizmo]")
add_test(NAME sample-editor-workbench COMMAND ar_app_tests "[sample-editor-workbench]")
set_tests_properties(app-paths-and-showroom-cli app-benchmark-run editor-input-routing editor-render-config editor-layout-and-selection editor-material-transactions editor-scene-picking-and-gizmo PROPERTIES
    ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>"
)
set_tests_properties(sample-editor-workbench PROPERTIES
    LABELS "gpu" TIMEOUT 90
    ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>;VK_VALIDATION_VALIDATE_SYNC=1"
)

add_test(NAME sample-showroom-launch
    COMMAND ${Python3_EXECUTABLE} -B "${CMAKE_CURRENT_SOURCE_DIR}/triangle/check_showroom_launch.py"
        "$<TARGET_FILE:ar_engine>"
        "${AR_TEST_OUTPUT_ROOT}/$<CONFIG>"
        "$<CONFIG>"
        "${PROJECT_SOURCE_DIR}/editor/content/showroom"
)
set_tests_properties(sample-showroom-launch PROPERTIES
    LABELS "gpu" TIMEOUT 90
    ENVIRONMENT "VK_VALIDATION_VALIDATE_SYNC=1"
)

add_test(NAME sample-four-config-benchmark-export
    COMMAND ${Python3_EXECUTABLE} -B "${CMAKE_CURRENT_SOURCE_DIR}/triangle/check_four_config_benchmark.py"
        "$<TARGET_FILE:ar_engine>"
        "${AR_TEST_OUTPUT_ROOT}/$<CONFIG>"
)
set_tests_properties(sample-four-config-benchmark-export PROPERTIES
    LABELS "gpu" TIMEOUT 120
    ENVIRONMENT "VK_VALIDATION_VALIDATE_SYNC=1"
)

add_test(NAME sample-installed-package
    COMMAND ${Python3_EXECUTABLE} -B "${CMAKE_CURRENT_SOURCE_DIR}/triangle/check_installed_app.py"
        "${CMAKE_COMMAND}"
        "${CMAKE_BINARY_DIR}"
        "$<CONFIG>"
        "${AR_TEST_OUTPUT_ROOT}/$<CONFIG>"
)
set_tests_properties(sample-installed-package PROPERTIES
    LABELS "gpu" TIMEOUT 120
    ENVIRONMENT "VK_VALIDATION_VALIDATE_SYNC=1"
)

add_test(NAME render-shadow-input-validation COMMAND ar_render_tests "[render-shadow-input-validation]")
add_test(NAME render-shadow-depth-parity COMMAND ar_render_tests "[render-shadow-depth-parity]")
set_tests_properties(render-shadow-depth-parity PROPERTIES LABELS gpu TIMEOUT 60
    ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>;VK_VALIDATION_VALIDATE_SYNC=1")
add_test(NAME render-alpha-mask-and-cutout-shadow-parity COMMAND ar_render_tests "[render-alpha-mask-and-cutout-shadow-parity]")
set_tests_properties(render-alpha-mask-and-cutout-shadow-parity PROPERTIES LABELS gpu TIMEOUT 90
    ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>;VK_VALIDATION_VALIDATE_SYNC=1")

add_test(NAME render-deferred-input-validation COMMAND ar_render_tests "[render-deferred-input-validation]")
add_test(NAME render-deferred-lighting-parity COMMAND ar_render_tests "[render-deferred-lighting-parity]")
set_tests_properties(render-deferred-lighting-parity PROPERTIES LABELS gpu TIMEOUT 90
    ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>;VK_VALIDATION_VALIDATE_SYNC=1")
add_test(NAME render-csm-parity COMMAND ar_render_tests "[render-csm-parity]")
set_tests_properties(render-csm-parity PROPERTIES LABELS gpu TIMEOUT 120
    ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>;VK_VALIDATION_VALIDATE_SYNC=1")
add_test(NAME render-local-lights-parity COMMAND ar_render_tests "[render-local-lights-parity]")
set_tests_properties(render-local-lights-parity PROPERTIES LABELS gpu TIMEOUT 90
    ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>;VK_VALIDATION_VALIDATE_SYNC=1")
add_test(NAME render-transparent-forward-parity COMMAND ar_render_tests "[render-transparent-forward-parity]")
set_tests_properties(render-transparent-forward-parity PROPERTIES LABELS gpu TIMEOUT 90
    ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>;VK_VALIDATION_VALIDATE_SYNC=1")
add_test(NAME render-oit-weighted-blended-parity COMMAND ar_render_tests "[render-oit-weighted-blended-parity]")
set_tests_properties(render-oit-weighted-blended-parity PROPERTIES LABELS gpu TIMEOUT 90
    ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>;VK_VALIDATION_VALIDATE_SYNC=1")
add_test(NAME render-gtao-parity COMMAND ar_render_tests "[render-gtao-parity]")
set_tests_properties(render-gtao-parity PROPERTIES LABELS gpu TIMEOUT 90
    ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>;VK_VALIDATION_VALIDATE_SYNC=1")
add_test(NAME render-temporal-foundation COMMAND ar_render_tests "[render-temporal-foundation]")
set_tests_properties(render-temporal-foundation PROPERTIES LABELS gpu TIMEOUT 90
    ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>;VK_VALIDATION_VALIDATE_SYNC=1")
add_test(NAME render-taa-resolve COMMAND ar_render_tests "[render-taa-resolve]")
set_tests_properties(render-taa-resolve PROPERTIES LABELS gpu TIMEOUT 90
    ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>;VK_VALIDATION_VALIDATE_SYNC=1")
add_test(NAME render-sharpen-and-temporal-gtao COMMAND ar_render_tests "[render-sharpen-and-temporal-gtao]")
set_tests_properties(render-sharpen-and-temporal-gtao PROPERTIES LABELS gpu TIMEOUT 90
    ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>;VK_VALIDATION_VALIDATE_SYNC=1")

add_test(NAME render-skybox-input-validation COMMAND ar_render_tests "[render-skybox-input-validation]")
add_test(NAME render-skybox-background-parity COMMAND ar_render_tests "[render-skybox-background-parity]")
set_tests_properties(render-skybox-background-parity PROPERTIES LABELS gpu TIMEOUT 90
    ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>;VK_VALIDATION_VALIDATE_SYNC=1")

add_test(NAME render-mip-chain-input-validation COMMAND ar_render_tests "[render-mip-chain-input-validation]")
add_test(NAME render-new-pass-zero-rhi-edit COMMAND ar_render_tests "[render-new-pass-zero-rhi-edit]")
set_tests_properties(render-new-pass-zero-rhi-edit PROPERTIES LABELS gpu TIMEOUT 90
    ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>;VK_VALIDATION_VALIDATE_SYNC=1")

add_test(NAME render-deferred-pbr-ibl-shadow-pixel-parity COMMAND ar_render_tests "[render-deferred-pbr-ibl-shadow-pixel-parity]")
set_tests_properties(render-deferred-pbr-ibl-shadow-pixel-parity PROPERTIES LABELS gpu TIMEOUT 120
    ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>;VK_VALIDATION_VALIDATE_SYNC=1")

add_test(NAME render-world-instance-table COMMAND ar_render_tests "[render-world-instance-table]")

add_test(NAME render-world-dirty-slot-partial-upload COMMAND ar_render_tests "[render-world-dirty-slot-partial-upload]")
set_tests_properties(render-world-dirty-slot-partial-upload PROPERTIES LABELS gpu TIMEOUT 90
    ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>;VK_VALIDATION_VALIDATE_SYNC=1")

add_test(NAME render-world-multiframe-no-hazard COMMAND ar_render_tests "[render-world-multiframe-no-hazard]")
set_tests_properties(render-world-multiframe-no-hazard PROPERTIES LABELS gpu TIMEOUT 90
    ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>;VK_VALIDATION_VALIDATE_SYNC=1")

add_test(NAME render-world-mesh-pool-reuse COMMAND ar_render_tests "[render-world-mesh-pool-reuse]")
set_tests_properties(render-world-mesh-pool-reuse PROPERTIES LABELS gpu TIMEOUT 90
    ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>;VK_VALIDATION_VALIDATE_SYNC=1")

add_test(NAME render-world-material-slot-versions COMMAND ar_render_tests "[render-world-material-slot-versions]")
set_tests_properties(render-world-material-slot-versions PROPERTIES LABELS gpu TIMEOUT 90
    ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>;VK_VALIDATION_VALIDATE_SYNC=1")

add_test(NAME render-world-env-transactional-swap COMMAND ar_render_tests "[render-world-env-transactional-swap]")
set_tests_properties(render-world-env-transactional-swap PROPERTIES LABELS gpu TIMEOUT 120
    ENVIRONMENT "AR_TEST_OUTPUT_ROOT=${AR_TEST_OUTPUT_ROOT}/$<CONFIG>;VK_VALIDATION_VALIDATE_SYNC=1")
