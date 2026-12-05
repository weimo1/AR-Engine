find_package(spdlog CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
find_package(glm CONFIG REQUIRED)

set(_ar_core_sources
    "${CMAKE_CURRENT_SOURCE_DIR}/src/Assert.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/Bounds.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/CVar.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/Diagnostics.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/Error.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/JobSystem.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/Math.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/Memory.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/ThreadAffinity.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/Uuid.cpp"
)

target_sources(ar_engine_lib PRIVATE ${_ar_core_sources})
source_group(TREE "${CMAKE_CURRENT_SOURCE_DIR}" PREFIX "core" FILES ${_ar_core_sources})

target_include_directories(ar_engine_lib PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
set_source_files_properties(${_ar_core_sources}
    TARGET_DIRECTORY ar_engine_lib
    PROPERTIES INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

target_compile_definitions(ar_engine_lib
    PUBLIC
        GLM_FORCE_RADIANS
        GLM_FORCE_DEPTH_ZERO_TO_ONE
)

# spdlog and JSON are private implementation details; nothing from them appears in the
# public headers. GLM is the confirmed header-only math foundation (ADR-0005).
target_link_libraries(ar_engine_lib
    PUBLIC
        ar_cxx23
        ar_cxx_flags
        glm::glm
    PRIVATE
        spdlog::spdlog
        nlohmann_json::nlohmann_json
)

if(AR_ENABLE_TRACY)
    find_package(Tracy CONFIG REQUIRED)
    target_link_libraries(ar_engine_lib PUBLIC Tracy::TracyClient)
    target_compile_definitions(ar_engine_lib PUBLIC AR_ENABLE_TRACY=1)
    message(STATUS "ar: Tracy CPU profiling enabled")
endif()

if(AR_ENABLE_TEST_HOOKS)
    set_source_files_properties(${_ar_core_sources}
        TARGET_DIRECTORY ar_engine_lib
        PROPERTIES COMPILE_DEFINITIONS "AR_ENABLE_TEST_HOOKS=1"
    )
    message(STATUS "ar: diagnostics test hooks enabled (test build only)")
endif()

ar_add_build_info(ar_engine_lib)
set(_ar_build_info_source "${CMAKE_BINARY_DIR}/generated/ar_build_info/BuildInfo.cpp")
set_source_files_properties("${_ar_build_info_source}"
    TARGET_DIRECTORY ar_engine_lib
    PROPERTIES INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
source_group("core/generated" FILES "${_ar_build_info_source}")
