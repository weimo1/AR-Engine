find_package(nlohmann_json CONFIG REQUIRED)
find_package(glm CONFIG REQUIRED)

set(_ar_runtime_sources
    "${CMAKE_CURRENT_SOURCE_DIR}/src/AssetCoordinator.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/CapabilityJson.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/EnvironmentLoader.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/FrameCoordinator.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/ObservationSettings.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/RuntimeRenderer.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/RuntimeSession.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/SceneAssetLoader.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/SceneCoordinator.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/scene/SceneEditTransaction.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/scene/SceneHierarchyEdits.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/scene/SceneLightEdits.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/scene/SceneMaterialEdits.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/scene/ScenePicking.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/scene/StaticSceneSession.cpp"
)

target_sources(ar_engine_lib PRIVATE ${_ar_runtime_sources})

set(_ar_runtime_private_includes "${CMAKE_CURRENT_SOURCE_DIR}/src")
if(AR_ENABLE_TEST_HOOKS)
    list(APPEND _ar_runtime_private_includes "${PROJECT_SOURCE_DIR}/engine/render/src")
endif()

target_include_directories(ar_engine_lib PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
set_source_files_properties(${_ar_runtime_sources}
    TARGET_DIRECTORY ar_engine_lib
    PROPERTIES INCLUDE_DIRECTORIES "${_ar_runtime_private_includes}"
)

target_link_libraries(ar_engine_lib PRIVATE nlohmann_json::nlohmann_json glm::glm)

if(AR_ENABLE_TEST_HOOKS)
    set_source_files_properties(${_ar_runtime_sources}
        TARGET_DIRECTORY ar_engine_lib
        PROPERTIES COMPILE_DEFINITIONS "AR_ENABLE_TEST_HOOKS=1"
    )
endif()
