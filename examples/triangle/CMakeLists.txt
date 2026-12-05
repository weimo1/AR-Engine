include(ArShaders)
find_package(Python3 COMPONENTS Interpreter REQUIRED)

set(triangle_runtime_dir "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>")
set(triangle_runtime_shader_dir "${triangle_runtime_dir}/shaders")

ar_configure_shaders(
    TARGET ar_triangle_shaders
    MANIFEST "${PROJECT_SOURCE_DIR}/shaders/shaders.json"
    SHADER_ROOT "${PROJECT_SOURCE_DIR}/shaders"
    BINDING_LIMITS "${PROJECT_SOURCE_DIR}/engine/rhi/src/vulkan/binding/SetBindingLimits.h"
    REFLECT_TARGET ar_shader_reflect
    DEPLOY_DIR "${triangle_runtime_shader_dir}"
    FOLDER "App"
)

set(triangle_showroom_source_dir "${PROJECT_SOURCE_DIR}/examples/triangle/content/showroom")
set(triangle_showroom_deploy_dir "${triangle_runtime_dir}/content/showroom")
set(triangle_showroom_text_files
    LICENSE.txt
    scene.json
    assets/floor.gltf
    assets/metallic_0.gltf
    assets/metallic_1.gltf
    assets/metallic_2.gltf
    assets/metallic_3.gltf
    assets/metallic_4.gltf
    assets/pillar.gltf
    assets/roughness_0.gltf
    assets/roughness_1.gltf
    assets/roughness_2.gltf
    assets/roughness_3.gltf
    assets/roughness_4.gltf
    assets/wall.gltf
)
set(triangle_showroom_outputs)
foreach(relative_file IN LISTS triangle_showroom_text_files)
    set(source_file "${triangle_showroom_source_dir}/${relative_file}")
    set(deployed_file "${triangle_showroom_deploy_dir}/${relative_file}")
    get_filename_component(deployed_parent "${deployed_file}" DIRECTORY)
    add_custom_command(OUTPUT "${deployed_file}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${deployed_parent}"
        COMMAND ${CMAKE_COMMAND} -E copy "${source_file}" "${deployed_file}"
        DEPENDS "${source_file}"
        VERBATIM)
    list(APPEND triangle_showroom_outputs "${deployed_file}")
endforeach()
set(triangle_showroom_generator "${triangle_showroom_source_dir}/generate_assets.py")
set(triangle_showroom_generated_assets
    "${triangle_showroom_deploy_dir}/assets/unit_box.bin"
    "${triangle_showroom_deploy_dir}/assets/unit_sphere.bin"
    "${triangle_showroom_deploy_dir}/assets/white.png"
    "${triangle_showroom_deploy_dir}/assets/floor_grid.png"
    "${triangle_showroom_deploy_dir}/assets/studio_sky.hdr"
)
add_custom_command(OUTPUT ${triangle_showroom_generated_assets}
    COMMAND ${CMAKE_COMMAND} -E make_directory "${triangle_showroom_deploy_dir}/assets"
    COMMAND "${Python3_EXECUTABLE}" -B "${triangle_showroom_generator}"
        --output-dir "${triangle_showroom_deploy_dir}/assets"
    DEPENDS "${triangle_showroom_generator}"
    VERBATIM)
list(APPEND triangle_showroom_outputs ${triangle_showroom_generated_assets})
set(ar_engine_package_source_dir "${PROJECT_SOURCE_DIR}/examples/triangle/content/package")
set(ar_engine_package_presets
    presets/showroom_default.json
    presets/showroom_closeup_metallic.json
)
foreach(relative_file IN LISTS ar_engine_package_presets)
    set(source_file "${ar_engine_package_source_dir}/${relative_file}")
    set(deployed_file "${triangle_runtime_dir}/${relative_file}")
    get_filename_component(deployed_parent "${deployed_file}" DIRECTORY)
    add_custom_command(OUTPUT "${deployed_file}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${deployed_parent}"
        COMMAND ${CMAKE_COMMAND} -E copy "${source_file}" "${deployed_file}"
        DEPENDS "${source_file}"
        VERBATIM)
    list(APPEND triangle_showroom_outputs "${deployed_file}")
endforeach()
add_custom_target(ar_engine_content DEPENDS ${triangle_showroom_outputs})
set_target_properties(ar_engine_content PROPERTIES FOLDER "App")

add_executable(ar_engine
    main.cpp
    AppPaths.cpp
    BenchmarkRun.cpp
    editor/EditorTypes.cpp
    editor/EditorPreferences.cpp
    editor/EditorCommandHistory.cpp
    editor/SceneGizmo.cpp
    editor/EditorShell.cpp
)
find_package(Stb REQUIRED)
find_package(imgui CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
target_include_directories(ar_engine PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_include_directories(ar_engine SYSTEM PRIVATE "${Stb_INCLUDE_DIR}")
add_dependencies(ar_engine ar_triangle_shaders ar_engine_content)
target_link_libraries(ar_engine PRIVATE ar_engine_lib imgui::imgui nlohmann_json::nlohmann_json)
set_target_properties(ar_engine PROPERTIES
    FOLDER "App"
    VS_DEBUGGER_WORKING_DIRECTORY "${CMAKE_BINARY_DIR}"
    VS_DEBUGGER_ENVIRONMENT "AR_ENGINE_OUTPUT_DIR=${CMAKE_BINARY_DIR}/engine-output/$<CONFIG>"
)

# P7 / F0-1: Portable standalone package install rules (`cmake --install <build> --config <cfg> --prefix <dir>`).
# Product shaders are strictly taken from the requested per-configuration output tree.
install(TARGETS ar_engine RUNTIME DESTINATION ".")
install(FILES ${AR_PRODUCT_SHADER_FILES} DESTINATION "shaders")
install(DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>/content/showroom/" DESTINATION "content/showroom")
install(DIRECTORY "${ar_engine_package_source_dir}/presets/" DESTINATION "presets")
install(DIRECTORY "${ar_engine_package_source_dir}/benchmark/" DESTINATION "benchmark")
install(FILES "${ar_engine_package_source_dir}/README.txt" DESTINATION ".")
