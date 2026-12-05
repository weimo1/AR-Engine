find_package(glfw3 CONFIG REQUIRED)

set(_ar_platform_sources
    "${CMAKE_CURRENT_SOURCE_DIR}/src/Window.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/WindowInput.cpp"
)

target_sources(ar_engine_lib PRIVATE ${_ar_platform_sources})
source_group(TREE "${CMAKE_CURRENT_SOURCE_DIR}" PREFIX "platform" FILES ${_ar_platform_sources})
target_include_directories(ar_engine_lib PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(ar_engine_lib PRIVATE glfw)
