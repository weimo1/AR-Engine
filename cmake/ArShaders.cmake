# Declarative GLSL -> SPIR-V build target with per-configuration isolation and transitive include
# tracking (compatible with Visual Studio 18 2026 MSBuild).

function(ar_configure_shaders)
    set(options)
    set(oneValueArgs TARGET MANIFEST SHADER_ROOT BINDING_LIMITS DEPLOY_DIR FOLDER REFLECT_TARGET)
    set(multiValueArgs)
    cmake_parse_arguments(ARG "${options}" "${oneValueArgs}" "${multiValueArgs}" ${ARGN})

    find_program(AR_GLSLC NAMES glslc HINTS "$ENV{VULKAN_SDK}/Bin" REQUIRED)
    find_program(AR_SPIRV_VAL NAMES spirv-val HINTS "$ENV{VULKAN_SDK}/Bin" REQUIRED)
    find_package(Python3 COMPONENTS Interpreter REQUIRED)

    set(_manifest "${ARG_MANIFEST}")
    set(_compiler "${PROJECT_SOURCE_DIR}/scripts/compile_shader.py")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${_manifest}"
        "${ARG_BINDING_LIMITS}"
        "${_compiler}"
    )

    execute_process(
        COMMAND "${Python3_EXECUTABLE}" -B "${_compiler}"
            --manifest "${_manifest}"
            --list-entries
        RESULT_VARIABLE _list_rc
        OUTPUT_VARIABLE _expanded_json
        ERROR_VARIABLE _list_err
    )
    if(NOT _list_rc EQUAL 0)
        message(FATAL_ERROR "Failed to expand shader manifest ${_manifest}: ${_list_err}")
    endif()
    string(JSON _shader_count LENGTH "${_expanded_json}" entries)
    if(_shader_count LESS 1)
        message(FATAL_ERROR "Shader manifest ${_manifest} defines zero shaders")
    endif()

    set(_product_files)
    set(_all_ids)
    math(EXPR _last_index "${_shader_count} - 1")
    foreach(_idx RANGE 0 ${_last_index})
        string(JSON _id GET "${_expanded_json}" entries ${_idx} id)
        string(JSON _is_product GET "${_expanded_json}" entries ${_idx} product)
        list(APPEND _all_ids "${_id}")
        if(_is_product)
            list(APPEND _product_files "${CMAKE_BINARY_DIR}/shaders/$<CONFIG>/${_id}.spv")
            if(ARG_REFLECT_TARGET)
                list(APPEND _product_files "${CMAKE_BINARY_DIR}/shaders/$<CONFIG>/${_id}.armeta")
            endif()
        endif()
    endforeach()
    list(APPEND _product_files "${CMAKE_BINARY_DIR}/shaders/$<CONFIG>/shader-manifest.json")

    set(AR_GLSLC "${AR_GLSLC}" PARENT_SCOPE)
    set(AR_SPIRV_VAL "${AR_SPIRV_VAL}" PARENT_SCOPE)
    set(Python3_EXECUTABLE "${Python3_EXECUTABLE}" PARENT_SCOPE)
    set(AR_SHADER_OUTPUT_DIR "${CMAKE_BINARY_DIR}/shaders/$<CONFIG>" PARENT_SCOPE)
    set(AR_ALL_SHADER_IDS "${_all_ids}" PARENT_SCOPE)
    set(AR_PRODUCT_SHADER_FILES "${_product_files}" PARENT_SCOPE)

    set(_cmd
        "${Python3_EXECUTABLE}" -B "${_compiler}"
        --manifest "${_manifest}"
        --shader-root "${ARG_SHADER_ROOT}"
        --output-dir "${CMAKE_BINARY_DIR}/shaders/$<CONFIG>"
        --config "$<CONFIG>"
        --glslc "${AR_GLSLC}"
        --spirv-val "${AR_SPIRV_VAL}"
        --binding-limits "${ARG_BINDING_LIMITS}"
    )
    if(ARG_REFLECT_TARGET)
        list(APPEND _cmd --reflector "$<TARGET_FILE:${ARG_REFLECT_TARGET}>")
    endif()
    if(ARG_DEPLOY_DIR)
        list(APPEND _cmd --deploy-dir "${ARG_DEPLOY_DIR}")
    endif()

    add_custom_target("${ARG_TARGET}" ALL
        COMMAND ${_cmd}
        COMMENT "Building and validating AR Engine shaders ($<CONFIG>)"
        VERBATIM
    )
    if(ARG_REFLECT_TARGET)
        add_dependencies("${ARG_TARGET}" "${ARG_REFLECT_TARGET}")
    endif()
    if(ARG_FOLDER)
        set_target_properties("${ARG_TARGET}" PROPERTIES FOLDER "${ARG_FOLDER}")
    endif()
endfunction()
