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

set(ar_engine_package_source_dir "${PROJECT_SOURCE_DIR}/editor/content/package")
set(ar_engine_package_presets
    presets/showroom_default.json
    presets/showroom_closeup_metallic.json
)
foreach(relative_file IN LISTS ar_engine_package_presets)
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
add_custom_target(ar_engine_content DEPENDS ${editor_showroom_outputs})
set_target_properties(ar_engine_content PROPERTIES FOLDER "App")

add_executable(ar_engine
    main.cpp
    app/EditorApp.cpp
    app/EditorActions.cpp
    app/EditorWorkspace.cpp
    AppPaths.cpp
    BenchmarkRun.cpp
    EditorTypes.cpp
    EditorPreferences.cpp
    core/CommandService.cpp
    core/commands/MaterialCommands.cpp
    core/commands/TransformCommands.cpp
    core/commands/SceneNodeCommands.cpp
    SceneGizmo.cpp
    AssetImporter.cpp
    ThumbnailManager.cpp
    ContentBrowserPanel.cpp
    EditorShell.cpp
    ui/ImGuiBridge.cpp
    ui/EditorWorkbench.cpp
    ui/panels/SceneViewPanel.cpp
    ui/panels/HierarchyPanel.cpp
    ui/panels/InspectorPanel.cpp
    ui/panels/RenderSettingsPanel.cpp
    ui/panels/RendererInfoPanel.cpp
    ui/panels/ContentBrowserPanelAdapter.cpp
    ui/panels/ConsolePanel.cpp
)
find_package(Stb REQUIRED)
find_package(imgui CONFIG REQUIRED)
find_package(imguizmo CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
target_include_directories(ar_engine PRIVATE "${PROJECT_SOURCE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}")
target_include_directories(ar_engine SYSTEM PRIVATE "${Stb_INCLUDE_DIR}")
add_dependencies(ar_engine ar_engine_shaders ar_engine_content)
target_link_libraries(ar_engine PRIVATE ar_engine_lib imgui::imgui imguizmo::imguizmo nlohmann_json::nlohmann_json)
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
install(DIRECTORY "${ar_engine_package_source_dir}/presets/" DESTINATION "presets")
install(DIRECTORY "${ar_engine_package_source_dir}/benchmark/" DESTINATION "benchmark")
install(FILES "${ar_engine_package_source_dir}/README.txt" DESTINATION ".")
