find_package(EnTT CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
find_package(glm CONFIG REQUIRED)

set(_ar_scene_sources
    "${CMAKE_CURRENT_SOURCE_DIR}/src/StaticScene.cpp"
)

target_sources(ar_engine_lib PRIVATE ${_ar_scene_sources})
source_group(TREE "${CMAKE_CURRENT_SOURCE_DIR}" PREFIX "scene" FILES ${_ar_scene_sources})
target_include_directories(ar_engine_lib PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
# scene stays strictly decoupled from assets and GPU modules; asset paths are stored as
# persistent relative references resolved by runtime.
target_link_libraries(ar_engine_lib PRIVATE EnTT::EnTT nlohmann_json::nlohmann_json glm::glm)
