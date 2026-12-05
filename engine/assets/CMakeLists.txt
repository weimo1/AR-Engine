find_package(fastgltf CONFIG REQUIRED)
find_package(Stb REQUIRED)

set(_ar_assets_sources
    "${CMAKE_CURRENT_SOURCE_DIR}/src/AssetImporter.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/AssetStore.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/AssetRequests.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/EnvironmentAsset.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/StaticAssetCache.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/StbImage.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/TangentSpace.cpp"
)

target_sources(ar_engine_lib PRIVATE ${_ar_assets_sources})
source_group(TREE "${CMAKE_CURRENT_SOURCE_DIR}" PREFIX "assets" FILES ${_ar_assets_sources})
target_include_directories(ar_engine_lib PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_include_directories(ar_engine_lib SYSTEM PRIVATE "${Stb_INCLUDE_DIR}")
target_link_libraries(ar_engine_lib PRIVATE fastgltf::fastgltf)
