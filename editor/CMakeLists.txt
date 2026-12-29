include(ArShaders)
find_package(Python3 COMPONENTS Interpreter REQUIRED)

set(editor_runtime_dir "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>")
set(editor_runtime_shader_dir "${editor_runtime_dir}/shaders")

ar_configure_shaders(
    TARGET ar_engine_shaders
    MANIFEST "${PROJECT_SOURCE_DIR}/shaders/shaders.json"
    SHADER_ROOT "${PROJECT_SOURCE_DIR}/shaders"
    BINDING_LIMITS "${PROJECT_SOURCE_DIR}/engine/rhi/src/vulkan/binding/SetBindingLimits.h"
    REFLECT_TARGET ar_shader_reflect
    DEPLOY_DIR "${editor_runtime_shader_dir}"
    FOLDER "App"
)

# Shader compilation stays manifest-driven. These items are only for browsing in VS.
if(CMAKE_GENERATOR MATCHES "Visual Studio")
    set(shader_root "${PROJECT_SOURCE_DIR}/shaders")
    file(GLOB_RECURSE shader_files CONFIGURE_DEPENDS
        "${shader_root}/*.vert" "${shader_root}/*.frag" "${shader_root}/*.comp"
        "${shader_root}/*.glsl" "${shader_root}/*.h")
    list(APPEND shader_files "${shader_root}/shaders.json")
    target_sources(ar_engine_shaders PRIVATE ${shader_files})
    source_group(TREE "${PROJECT_SOURCE_DIR}" FILES ${shader_files})
endif()

file(GENERATE OUTPUT "${editor_runtime_dir}/dev_shader_build.cmd"
    CONTENT "@echo off\r\n\"${Python3_EXECUTABLE}\" -B \"${PROJECT_SOURCE_DIR}/scripts/compile_shader.py\" --manifest \"${PROJECT_SOURCE_DIR}/shaders/shaders.json\" --shader-root \"${PROJECT_SOURCE_DIR}/shaders\" --output-dir \"${CMAKE_BINARY_DIR}/shaders/$<CONFIG>\" --config \"$<CONFIG>\" --glslc \"${AR_GLSLC}\" --spirv-val \"${AR_SPIRV_VAL}\" --binding-limits \"${PROJECT_SOURCE_DIR}/engine/rhi/src/vulkan/binding/SetBindingLimits.h\" --reflector \"$<TARGET_FILE:ar_shader_reflect>\" --deploy-dir \"${editor_runtime_shader_dir}\"\r\n"
)

set(editor_showroom_source_dir "${PROJECT_SOURCE_DIR}/editor/content/showroom")
set(editor_showroom_deploy_dir "${editor_runtime_dir}/content/showroom")
set(editor_showroom_text_files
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
set(editor_showroom_outputs)
foreach(relative_file IN LISTS editor_showroom_text_files)
    set(source_file "${editor_showroom_source_dir}/${relative_file}")
    set(deployed_file "${editor_showroom_deploy_dir}/${relative_file}")
    get_filename_component(deployed_parent "${deployed_file}" DIRECTORY)
    add_custom_command(OUTPUT "${deployed_file}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${deployed_parent}"
        COMMAND ${CMAKE_COMMAND} -E copy "${source_file}" "${deployed_file}"
        DEPENDS "${source_file}"
        VERBATIM)
    list(APPEND editor_showroom_outputs "${deployed_file}")
endforeach()
set(editor_showroom_generator "${editor_showroom_source_dir}/generate_assets.py")
set(editor_showroom_generated_assets
    "${editor_showroom_deploy_dir}/assets/unit_box.bin"
    "${editor_showroom_deploy_dir}/assets/unit_sphere.bin"
    "${editor_showroom_deploy_dir}/assets/white.png"
    "${editor_showroom_deploy_dir}/assets/floor_grid.png"
    "${editor_showroom_deploy_dir}/assets/studio_sky.hdr"
)
add_custom_command(OUTPUT ${editor_showroom_generated_assets}
    COMMAND ${CMAKE_COMMAND} -E make_directory "${editor_showroom_deploy_dir}/assets"
    COMMAND "${Python3_EXECUTABLE}" -B "${editor_showroom_generator}"
        --output-dir "${editor_showroom_deploy_dir}/assets"
    DEPENDS "${editor_showroom_generator}"
    VERBATIM)
list(APPEND editor_showroom_outputs ${editor_showroom_generated_assets})

set(editor_showcase_source_dir "${PROJECT_SOURCE_DIR}/editor/content/showcase")
set(editor_showcase_deploy_dir "${editor_runtime_dir}/content/showcase")
set(editor_showcase_text_files
    LICENSE.txt
    scene.json
    feature_test.json
    occlusion_test.json
    assets/sky_lake_mountains.hdr
)
foreach(relative_file IN LISTS editor_showcase_text_files)
    set(source_file "${editor_showcase_source_dir}/${relative_file}")
    set(deployed_file "${editor_showcase_deploy_dir}/${relative_file}")
    get_filename_component(deployed_parent "${deployed_file}" DIRECTORY)
    add_custom_command(OUTPUT "${deployed_file}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${deployed_parent}"
        COMMAND ${CMAKE_COMMAND} -E copy "${source_file}" "${deployed_file}"
        DEPENDS "${source_file}"
        VERBATIM)
    list(APPEND editor_showroom_outputs "${deployed_file}")
endforeach()
set(editor_showcase_generator "${editor_showcase_source_dir}/generate_assets.py")
set(editor_showcase_generated_assets
    "${editor_showcase_deploy_dir}/assets/sky_golden_sunset.hdr"
    "${editor_showcase_deploy_dir}/assets/white.png"
    "${editor_showcase_deploy_dir}/assets/marble_albedo.png"
    "${editor_showcase_deploy_dir}/assets/marble_normal.png"
    "${editor_showcase_deploy_dir}/assets/stone_albedo.png"
    "${editor_showcase_deploy_dir}/assets/stone_normal.png"
    "${editor_showcase_deploy_dir}/assets/wood_albedo.png"
    "${editor_showcase_deploy_dir}/assets/wood_normal.png"
    "${editor_showcase_deploy_dir}/assets/lattice_albedo.png"
    "${editor_showcase_deploy_dir}/assets/lattice_normal.png"
    "${editor_showcase_deploy_dir}/assets/glass_frosted_albedo.png"
    "${editor_showcase_deploy_dir}/assets/hero_torus_knot.gltf"
    "${editor_showcase_deploy_dir}/assets/marble_floor.gltf"
    "${editor_showcase_deploy_dir}/assets/pedestal.gltf"
    "${editor_showcase_deploy_dir}/assets/stone_column.gltf"
    "${editor_showcase_deploy_dir}/assets/stone_beam.gltf"
    "${editor_showcase_deploy_dir}/assets/wood_crate.gltf"
    "${editor_showcase_deploy_dir}/assets/crystal_cyan.gltf"
    "${editor_showcase_deploy_dir}/assets/crystal_amber.gltf"
    "${editor_showcase_deploy_dir}/assets/mat_chrome.gltf"
    "${editor_showcase_deploy_dir}/assets/mat_copper.gltf"
    "${editor_showcase_deploy_dir}/assets/mat_gold.gltf"
    "${editor_showcase_deploy_dir}/assets/mat_ceramic_red.gltf"
    "${editor_showcase_deploy_dir}/assets/mat_jade.gltf"
    "${editor_showcase_deploy_dir}/assets/mat_obsidian.gltf"
    "${editor_showcase_deploy_dir}/assets/lattice_screen.gltf"
    "${editor_showcase_deploy_dir}/assets/glass_panel_cyan.gltf"
    "${editor_showcase_deploy_dir}/assets/glass_panel_magenta.gltf"
    "${editor_showcase_deploy_dir}/assets/glass_panel_amber.gltf"
    "${editor_showcase_deploy_dir}/assets/glass_orb_aqua.gltf"
    "${editor_showcase_deploy_dir}/assets/glass_orb_rose.gltf"
    "${editor_showcase_deploy_dir}/assets/glass_cylinder_emerald.gltf"
)
add_custom_command(OUTPUT ${editor_showcase_generated_assets}
    COMMAND ${CMAKE_COMMAND} -E make_directory "${editor_showcase_deploy_dir}/assets"
    COMMAND "${Python3_EXECUTABLE}" -B "${editor_showcase_generator}"
        --output-dir "${editor_showcase_deploy_dir}/assets"
    DEPENDS "${editor_showcase_generator}"
    VERBATIM)
list(APPEND editor_showroom_outputs ${editor_showcase_generated_assets})
set(ar_engine_package_source_dir "${PROJECT_SOURCE_DIR}/editor/content/package")
set(ar_engine_package_configs
    presets/feature_overview.json
    presets/feature_contact.json
    benchmark/feature_reference.json
    benchmark/feature_taa.json
    benchmark/feature_temporal.json
    benchmark/feature_cas.json
    presets/showroom_default.json
    presets/showroom_closeup_metallic.json
)
foreach(relative_file IN LISTS ar_engine_package_configs)
    set(source_file "${ar_engine_package_source_dir}/${relative_file}")
    set(deployed_file "${editor_runtime_dir}/${relative_file}")
    get_filename_component(deployed_parent "${deployed_file}" DIRECTORY)
    add_custom_command(OUTPUT "${deployed_file}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${deployed_parent}"
        COMMAND ${CMAKE_COMMAND} -E copy "${source_file}" "${deployed_file}"
        DEPENDS "${source_file}"
        VERBATIM)
    list(APPEND editor_showroom_outputs "${deployed_file}")
endforeach()
add_custom_command(
    OUTPUT "${editor_runtime_dir}/config/rendering.ini"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${editor_runtime_dir}/config"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${PROJECT_SOURCE_DIR}/config/rendering.ini"
        "${editor_runtime_dir}/config/rendering.ini"
    DEPENDS "${PROJECT_SOURCE_DIR}/config/rendering.ini"
    COMMENT "Deploying project rendering.ini"
)
list(APPEND editor_showroom_outputs "${editor_runtime_dir}/config/rendering.ini")
add_custom_target(ar_engine_content DEPENDS ${editor_showroom_outputs})
set_target_properties(ar_engine_content PROPERTIES FOLDER "App")

# Build the identical UI implementation once per configuration. EditorActions uses
# AR_DEV_SHADER_BUILD_SCRIPT only in the desktop executable, never in test code.
add_library(ar_editor_workbench OBJECT
    app/EditorStartup.cpp
    app/EditorWorkspace.cpp
    app/config/IniCodec.cpp
    app/config/RenderConfig.cpp
    app/config/RenderConfigSchema.cpp
    AppPaths.cpp
    BenchmarkRun.cpp
    EditorTypes.cpp
    EditorPreferences.cpp
    core/CommandService.cpp
    core/ViewportNavigation.cpp
    core/commands/MaterialCommands.cpp
    core/commands/TransformCommands.cpp
    core/commands/SceneNodeCommands.cpp
    SceneGizmo.cpp
    AssetFileImport.cpp
    ThumbnailManager.cpp
    ContentBrowserPanel.cpp
    EditorShell.cpp
    ui/ImGuiBridge.cpp
    ui/EditorWorkbench.cpp
    ui/viewport/ViewModeCatalog.cpp
    ui/viewport/ViewModeController.cpp
    ui/viewport/ViewModeMenu.cpp
    ui/viewport/ViewportToolbar.cpp
    ui/settings/SettingsCommon.cpp
    ui/settings/LightingSettings.cpp
    ui/settings/ShadowSettings.cpp
    ui/settings/GtaoSettings.cpp
    ui/settings/VisibilitySettings.cpp
    ui/settings/AntiAliasingSettings.cpp
    ui/settings/PostProcessSettings.cpp
    ui/panels/SceneViewPanel.cpp
    ui/panels/HierarchyPanel.cpp
    ui/panels/InspectorPanel.cpp
    ui/panels/RenderSettingsPanel.cpp
    ui/panels/RendererInfoPanel.cpp
    ui/panels/ContentBrowserPanelAdapter.cpp
    ui/panels/ConsolePanel.cpp
)
add_executable(ar_engine main.cpp app/EditorApp.cpp app/EditorActions.cpp)
set_target_properties(ar_editor_workbench PROPERTIES FOLDER "App")
ar_vs_source_tree(ar_editor_workbench "${CMAKE_CURRENT_SOURCE_DIR}")
source_group("editor/app" FILES app/EditorApp.cpp app/EditorActions.cpp)
find_package(Stb REQUIRED)
find_package(imgui CONFIG REQUIRED)
find_package(imguizmo CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
target_include_directories(ar_editor_workbench PUBLIC "${PROJECT_SOURCE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}")
target_include_directories(ar_editor_workbench SYSTEM PUBLIC "${Stb_INCLUDE_DIR}")
target_link_libraries(ar_editor_workbench PUBLIC ar_engine_lib imgui::imgui imguizmo::imguizmo nlohmann_json::nlohmann_json)
# Keep PCH private. Never force headers into engine ABI probes or shader reflection.
# MSVC cannot use /MP when creating the PCH (/Yc). Leave /MP enabled for its consumers.
if(CMAKE_GENERATOR MATCHES "Visual Studio")
    set_source_files_properties(
        "${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/ar_editor_workbench.dir/cmake_pch.cxx"
        PROPERTIES VS_SETTINGS "MultiProcessorCompilation=false")
endif()
target_precompile_headers(ar_editor_workbench PRIVATE
    <algorithm> <array> <cmath> <cstdint> <expected> <filesystem> <memory>
    <optional> <span> <string> <string_view> <utility> <vector>
)
target_compile_definitions(ar_engine PRIVATE
    AR_DEV_SHADER_BUILD_SCRIPT=u8"${editor_runtime_dir}/dev_shader_build.cmd"
)
add_dependencies(ar_engine ar_engine_shaders ar_engine_content)
target_link_libraries(ar_engine PRIVATE ar_editor_workbench)
if(WIN32)
    target_link_libraries(ar_engine PRIVATE comdlg32)
endif()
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
install(DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>/content/showcase/" DESTINATION "content/showcase")
install(DIRECTORY "${ar_engine_package_source_dir}/presets/" DESTINATION "presets")
install(DIRECTORY "${ar_engine_package_source_dir}/benchmark/" DESTINATION "benchmark")
install(FILES "${PROJECT_SOURCE_DIR}/config/rendering.ini" DESTINATION "config")
install(FILES "${ar_engine_package_source_dir}/README.txt" DESTINATION ".")
