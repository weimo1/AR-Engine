find_package(nlohmann_json CONFIG REQUIRED)

set(AR_SPIRV_REFLECT_DIR "" CACHE PATH "Path to Khronos SPIRV-Reflect source directory")
if(NOT AR_SPIRV_REFLECT_DIR)
    if(DEFINED ENV{VULKAN_SDK} AND EXISTS "$ENV{VULKAN_SDK}/Source/SPIRV-Reflect/spirv_reflect.c")
        set(AR_SPIRV_REFLECT_DIR "$ENV{VULKAN_SDK}/Source/SPIRV-Reflect")
    endif()
endif()

if(NOT EXISTS "${AR_SPIRV_REFLECT_DIR}/spirv_reflect.c" OR NOT EXISTS "${AR_SPIRV_REFLECT_DIR}/spirv_reflect.h")
    message(FATAL_ERROR
        "SPIRV-Reflect source not found. Set VULKAN_SDK or AR_SPIRV_REFLECT_DIR pointing to spirv_reflect.c/h.")
endif()

# Compile Khronos vendor C source with /W0 so third-party C warnings never fail the /W4 gate.
add_library(ar_spirv_reflect_vendor STATIC
    "${AR_SPIRV_REFLECT_DIR}/spirv_reflect.c"
)
target_include_directories(ar_spirv_reflect_vendor PUBLIC "${AR_SPIRV_REFLECT_DIR}")
target_compile_options(ar_spirv_reflect_vendor PRIVATE
    $<$<C_COMPILER_ID:MSVC>:/W0>
    $<$<C_COMPILER_ID:MSVC>:/utf-8>
)
set_target_properties(ar_spirv_reflect_vendor PROPERTIES FOLDER "Tools")

add_executable(ar_shader_reflect
    main.cpp
)
target_include_directories(ar_shader_reflect PRIVATE
    "${PROJECT_SOURCE_DIR}/engine/core/include"
    "${PROJECT_SOURCE_DIR}/shaders/shared"
)
target_link_libraries(ar_shader_reflect
    PRIVATE
        ar_spirv_reflect_vendor
        ar_cxx23
        ar_cxx_flags
        nlohmann_json::nlohmann_json
)
set_target_properties(ar_shader_reflect PROPERTIES FOLDER "Tools")
