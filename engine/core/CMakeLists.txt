find_package(spdlog CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
find_package(glm CONFIG REQUIRED)

add_library(ar_core STATIC
    src/Assert.cpp
    src/Bounds.cpp
    src/CVar.cpp
    src/Diagnostics.cpp
    src/Error.cpp
    src/JobSystem.cpp
    src/Math.cpp
    src/Memory.cpp
    src/ThreadAffinity.cpp
    src/Uuid.cpp
)

target_include_directories(ar_core
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

target_compile_definitions(ar_core
    PUBLIC
        GLM_FORCE_RADIANS
        GLM_FORCE_DEPTH_ZERO_TO_ONE
)

# spdlog and JSON are private implementation details; nothing from them appears in the
# public headers. GLM is the confirmed header-only math foundation (ADR-0005).
target_link_libraries(ar_core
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
    target_link_libraries(ar_core PUBLIC Tracy::TracyClient)
    target_compile_definitions(ar_core PUBLIC AR_ENABLE_TRACY=1)
    message(STATUS "ar: Tracy CPU profiling enabled")
endif()

if(AR_ENABLE_TEST_HOOKS)
    target_compile_definitions(ar_core PRIVATE AR_ENABLE_TEST_HOOKS=1)
    message(STATUS "ar: diagnostics test hooks enabled (test build only)")
endif()

ar_add_build_info(ar_core)

set_target_properties(ar_core PROPERTIES FOLDER "Engine")
