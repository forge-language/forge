cmake_minimum_required(VERSION 3.16)
project(forge VERSION 0.3.0 LANGUAGES C)
include(GNUInstallDirs)
include(CTest)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()
option(FORGE_ENABLE_LTO "Enable link-time optimization" OFF)
if(FORGE_ENABLE_LTO)
    include(CheckIPOSupported)
    check_ipo_supported(RESULT FORGE_IPO_SUPPORTED OUTPUT FORGE_IPO_ERROR)
    if(NOT FORGE_IPO_SUPPORTED)
        message(FATAL_ERROR "LTO unsupported: ${FORGE_IPO_ERROR}")
    endif()
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
endif()
if(MSVC)
    add_compile_options(/W4)
else()
    add_compile_options(-Wall -Wextra)
endif()
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
set(FORGE_SANITIZE "" CACHE STRING "Compiler sanitizers: address,undefined or thread; empty disables")
if(NOT FORGE_SANITIZE MATCHES "^(address,undefined|thread)?$")
    message(FATAL_ERROR "FORGE_SANITIZE must be address,undefined, thread, or empty")
endif()
option(FORGE_FUZZ "Build libFuzzer targets (Clang only)" OFF)
option(FORGE_FUZZ_REPLAY "Replay fuzz corpora through the fuzz targets as tests, without libFuzzer" ON)
if(FORGE_FUZZ AND NOT CMAKE_C_COMPILER_ID STREQUAL "Clang")
    message(FATAL_ERROR "FORGE_FUZZ requires Clang with libFuzzer; CMAKE_C_COMPILER_ID is ${CMAKE_C_COMPILER_ID}")
endif()
# Generated programs link SDK archives outside CMake, without sanitizer runtimes.
# Component fuzz targets belong to their own repositories' builds.
set(FORGE_SANITIZE "")
set(FORGE_FUZZ OFF)
set(FORGE_FUZZ_REPLAY OFF)
include(cmake/Dependencies.cmake)
unset(FORGE_SANITIZE)
unset(FORGE_FUZZ)
unset(FORGE_FUZZ_REPLAY)

# Assemble the build SDK from the two repositories' exported headers. Compiler
# invocations and installed consumers use the same bin/include/lib layout.
set(FORGE_ROOT_DIR "${CMAKE_BINARY_DIR}")
set(FORGE_LIB_DIR "${CMAKE_BINARY_DIR}/lib")
file(MAKE_DIRECTORY "${FORGE_ROOT_DIR}/include" "${CMAKE_BINARY_DIR}/generated")
foreach(component IN ITEMS runtime stdlib)
    set(header_root "${forge_${component}_SOURCE_DIR}/include")
    file(GLOB_RECURSE public_headers CONFIGURE_DEPENDS "${header_root}/*.h")
    foreach(header IN LISTS public_headers)
        file(RELATIVE_PATH relative_header "${header_root}" "${header}")
        # configure_file registers the source header as a configure dependency,
        # so local component edits refresh the SDK before generated C is built.
        configure_file("${header}" "${FORGE_ROOT_DIR}/include/${relative_header}" COPYONLY)
    endforeach()
endforeach()
configure_file(compiler/compiler_output.h "${FORGE_ROOT_DIR}/include/forge/compiler_output.h" COPYONLY)
add_library(forge_source OBJECT compiler/source.c)
add_library(forge_compiler_output STATIC compiler/staged_file.c compiler/sdk_paths.c)
target_include_directories(forge_compiler_output PRIVATE compiler "${FORGE_ROOT_DIR}/include")
target_compile_definitions(forge_compiler_output PRIVATE FORGE_INSTALL_LIBDIR="${CMAKE_INSTALL_LIBDIR}")
target_link_libraries(forge_compiler_output PRIVATE forge_source forge_runtime)
install(TARGETS forge_compiler_output ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(FILES compiler/compiler_output.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/forge)
set(FORGE_CC_ARGS --cc "${CMAKE_C_COMPILER}")
if(FORGE_SANITIZE AND CMAKE_C_COMPILER_ID MATCHES "^(GNU|Clang|AppleClang)$")
    set(sanitize_flags -fsanitize=${FORGE_SANITIZE} -fno-omit-frame-pointer -fno-sanitize-recover=all)
    add_compile_options(${sanitize_flags})
    add_link_options(${sanitize_flags})
endif()
add_library(forge_ast OBJECT compiler/ast.c)
add_library(forge_parser OBJECT compiler/lexer.c compiler/parser.c)
add_library(forge_optimizer OBJECT compiler/optimize.c)
add_executable(forge compiler/main.c compiler/semantic.c compiler/codegen.c compiler/coro_recv.c
    compiler/codegen_js.c compiler/mod_registry.c compiler/module_loader.c compiler/symbols.c
    compiler/driver.c compiler/output.c)
target_include_directories(forge PRIVATE compiler "${FORGE_ROOT_DIR}/include")
target_link_libraries(forge PRIVATE forge_ast forge_parser forge_optimizer forge_compiler_output forge_runtime)
install(TARGETS forge RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})

if(FORGE_FUZZ OR (FORGE_FUZZ_REPLAY AND BUILD_TESTING))
    # Own copies of the front end, so only this target carries fuzzer flags.
    add_executable(fuzz_parse tests/fuzz/fuzz_parse.c compiler/lexer.c compiler/parser.c
        compiler/ast.c compiler/source.c compiler/semantic.c compiler/mod_registry.c)
    target_include_directories(fuzz_parse PRIVATE compiler)
    if(FORGE_FUZZ)
        set(fuzz_flags -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
        target_compile_options(fuzz_parse PRIVATE ${fuzz_flags})
        target_link_options(fuzz_parse PRIVATE ${fuzz_flags})
    else()
        target_sources(fuzz_parse PRIVATE tests/fuzz/replay_main.c)
        file(GLOB fuzz_inputs CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/corpus/fuzz_parse/*"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/regressions/fuzz_parse/*")
        add_test(NAME fuzz_parse_replay COMMAND fuzz_parse ${fuzz_inputs})
    endif()
endif()

include(cmake/ForgeLibrary.cmake)
forge_add_library(greeting "${CMAKE_CURRENT_SOURCE_DIR}/libs/greeting/greeting.fg")
forge_add_library(mathutil "${CMAKE_CURRENT_SOURCE_DIR}/libs/mathutil/mathutil.fg")
file(GLOB FORGE_EXAMPLES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/examples/*.fg")
foreach(example IN LISTS FORGE_EXAMPLES)
    get_filename_component(name "${example}" NAME_WE)
    if(name STREQUAL "use_library")
        forge_add_executable(${name} "${example}"
            EXTRA_ARGS -I "${CMAKE_BINARY_DIR}/generated/libs" -l forge_greeting -l forge_mathutil
            EXTRA_DEPENDS forge_lib_greeting forge_lib_mathutil)
    else()
        forge_add_executable(${name} "${example}")
    endif()
    list(APPEND FORGE_EXAMPLE_TARGETS ${name})
endforeach()
add_custom_target(examples DEPENDS ${FORGE_EXAMPLE_TARGETS})

set(FORGE_BOOTSTRAP_SRC "${CMAKE_CURRENT_SOURCE_DIR}/bootstrap/compiler.fg")
set(FORGE_STAGE1_BIN "${CMAKE_BINARY_DIR}/bin/forge-stage1${CMAKE_EXECUTABLE_SUFFIX}")
set(FORGE_STAGE2_C "${CMAKE_BINARY_DIR}/generated/forge-stage2.c")
set(FORGE_STAGE2_BIN "${CMAKE_BINARY_DIR}/bin/forge-stage2${CMAKE_EXECUTABLE_SUFFIX}")
set(FORGE_BOOTSTRAP_LINK -lforge_compiler_output -lforge_std -lforge_runtime -lm)
if(WIN32)
    list(APPEND FORGE_BOOTSTRAP_LINK -lws2_32)
else()
    list(APPEND FORGE_BOOTSTRAP_LINK -pthread)
endif()
add_custom_command(OUTPUT "${FORGE_STAGE1_BIN}"
    COMMAND forge "${FORGE_BOOTSTRAP_SRC}" -o "${FORGE_STAGE1_BIN}"
        ${FORGE_CC_ARGS} --forge-root "${FORGE_ROOT_DIR}" --lib-dir "${FORGE_LIB_DIR}"
    DEPENDS forge forge_runtime forge_std "${FORGE_BOOTSTRAP_SRC}" VERBATIM)
add_custom_target(forge-stage1 DEPENDS "${FORGE_STAGE1_BIN}")
add_custom_command(OUTPUT "${FORGE_STAGE2_BIN}"
    BYPRODUCTS "${FORGE_STAGE2_C}"
    COMMAND "${FORGE_STAGE1_BIN}" "${FORGE_BOOTSTRAP_SRC}" -o "${FORGE_STAGE2_C}"
    COMMAND ${CMAKE_C_COMPILER} -std=c11 -O3 "-I${FORGE_ROOT_DIR}/include"
        "${FORGE_STAGE2_C}" -o "${FORGE_STAGE2_BIN}" "-L${FORGE_LIB_DIR}" ${FORGE_BOOTSTRAP_LINK}
    # Custom targets provide ordering; the executable file also invalidates
    # downstream output when an upstream compiler has actually been rebuilt.
    DEPENDS forge-stage1 "${FORGE_STAGE1_BIN}" forge_std forge_runtime "${FORGE_BOOTSTRAP_SRC}" VERBATIM)
add_custom_target(forge-selfhost ALL DEPENDS "${FORGE_STAGE2_BIN}")
foreach(name IN ITEMS match control_flow)
    set(output "${CMAKE_BINARY_DIR}/generated/selfhost_${name}.c")
    add_custom_command(OUTPUT "${output}"
        COMMAND "${FORGE_STAGE2_BIN}" "${CMAKE_CURRENT_SOURCE_DIR}/examples/${name}.fg" -o "${output}"
        DEPENDS forge-selfhost "${FORGE_STAGE2_BIN}" "${CMAKE_CURRENT_SOURCE_DIR}/examples/${name}.fg" VERBATIM)
    if(name STREQUAL "match")
        add_custom_target(forge-selfhost-test DEPENDS "${output}")
    else()
        add_custom_target(forge-selfhost-control DEPENDS "${output}")
    endif()
endforeach()
set(FORGE_STAGE3_C "${CMAKE_BINARY_DIR}/generated/forge-stage3.c")
set(FORGE_STAGE3_BIN "${CMAKE_BINARY_DIR}/bin/forge-stage3${CMAKE_EXECUTABLE_SUFFIX}")
set(FORGE_STAGE4_C "${CMAKE_BINARY_DIR}/generated/forge-stage4.c")
add_custom_command(OUTPUT "${FORGE_STAGE4_C}"
    BYPRODUCTS "${FORGE_STAGE3_C}" "${FORGE_STAGE3_BIN}"
    COMMAND "${FORGE_STAGE2_BIN}" "${FORGE_BOOTSTRAP_SRC}" -o "${FORGE_STAGE3_C}"
    COMMAND ${CMAKE_C_COMPILER} -std=c11 -O3 "-I${FORGE_ROOT_DIR}/include"
        "${FORGE_STAGE3_C}" -o "${FORGE_STAGE3_BIN}" "-L${FORGE_LIB_DIR}" ${FORGE_BOOTSTRAP_LINK}
    COMMAND "${FORGE_STAGE3_BIN}" "${FORGE_BOOTSTRAP_SRC}" -o "${FORGE_STAGE4_C}"
    COMMAND ${CMAKE_COMMAND} -E compare_files "${FORGE_STAGE3_C}" "${FORGE_STAGE4_C}"
    DEPENDS forge-selfhost "${FORGE_STAGE2_BIN}" forge_std forge_runtime "${FORGE_BOOTSTRAP_SRC}" VERBATIM)
add_custom_target(forge-selfhost-verify DEPENDS "${FORGE_STAGE4_C}")

install(FILES cmake/ForgeLibrary.cmake DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/Forge)
include(CMakePackageConfigHelpers)
write_basic_package_version_file("${CMAKE_CURRENT_BINARY_DIR}/ForgeConfigVersion.cmake"
    VERSION ${PROJECT_VERSION} COMPATIBILITY SameMajorVersion)
configure_package_config_file(cmake/ForgeConfig.cmake.in
    "${CMAKE_CURRENT_BINARY_DIR}/ForgeConfig.cmake"
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/Forge
    PATH_VARS CMAKE_INSTALL_BINDIR CMAKE_INSTALL_LIBDIR CMAKE_INSTALL_INCLUDEDIR)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/ForgeConfig.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/ForgeConfigVersion.cmake"
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/Forge)
install(PROGRAMS "${FORGE_STAGE2_BIN}" DESTINATION ${CMAKE_INSTALL_BINDIR} RENAME "forge-fg${CMAKE_EXECUTABLE_SUFFIX}" OPTIONAL)
install(FILES bootstrap/compiler.fg DESTINATION ${CMAKE_INSTALL_DATADIR}/forge/bootstrap)
install(FILES LICENSE DESTINATION ${CMAKE_INSTALL_DATADIR}/forge)

if(BUILD_TESTING)
    add_executable(optimizer_test tests/optimizer_test.c)
    target_link_libraries(optimizer_test PRIVATE forge_ast forge_optimizer)
    add_executable(parser_test tests/parser_test.c)
    target_link_libraries(parser_test PRIVATE forge_ast forge_parser forge_source)
    add_executable(function_index_test tests/function_index_test.c)
    add_executable(local_index_test tests/local_index_test.c)
    add_executable(const_index_test tests/const_index_test.c)
    foreach(name IN ITEMS optimizer parser function_index local_index const_index)
        target_include_directories(${name}_test PRIVATE compiler)
        if(MSVC)
            target_compile_options(${name}_test PRIVATE /UNDEBUG)
        else()
            target_compile_options(${name}_test PRIVATE -UNDEBUG)
        endif()
        add_test(NAME ${name}_regressions COMMAND ${name}_test)
    endforeach()
    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        add_test(NAME module_merge_regressions COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/module_merge_test.py" "$<TARGET_FILE:forge>")
        foreach(name IN ITEMS compiler driver selfhost org_integration ownership arithmetic diagnostics semantic_contract)
            if((name STREQUAL "ownership" OR name STREQUAL "arithmetic" OR name STREQUAL "diagnostics") AND NOT UNIX)
                continue()
            endif()
            if(name STREQUAL "org_integration" AND NOT UNIX)
                continue()
            endif()
            if(name STREQUAL "selfhost")
                set(test_compiler "${FORGE_STAGE2_BIN}")
                set(extra_args --source-root "${CMAKE_CURRENT_SOURCE_DIR}" --stage0 "$<TARGET_FILE:forge>")
            else()
                set(test_compiler "$<TARGET_FILE:forge>")
                set(extra_args "")
            endif()
            add_test(NAME ${name}_regressions COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/${name}_test.py"
                --forge "${test_compiler}" --root "${FORGE_ROOT_DIR}"
                --lib-dir "${FORGE_LIB_DIR}" --cc "${CMAKE_C_COMPILER}" ${extra_args})
            set_tests_properties(${name}_regressions PROPERTIES TIMEOUT 120)
        endforeach()
        find_program(FORGE_NODE node)
        if(FORGE_NODE)
            add_test(NAME javascript_regressions COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/js_test.py" "$<TARGET_FILE:forge>")
            if(UNIX)
                add_test(NAME three_way_conformance COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/conformance_test.py"
                    --forge "$<TARGET_FILE:forge>" --fg "${FORGE_STAGE2_BIN}" --root "${FORGE_ROOT_DIR}"
                    --lib-dir "${FORGE_LIB_DIR}" --cc "${CMAKE_C_COMPILER}" --node "${FORGE_NODE}")
                add_test(NAME scalar_conformance_regressions COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/scalar_conformance_test.py"
                    --forge "$<TARGET_FILE:forge>" --root "${FORGE_ROOT_DIR}"
                    --lib-dir "${FORGE_LIB_DIR}" --cc "${CMAKE_C_COMPILER}" --node "${FORGE_NODE}")
                set_tests_properties(scalar_conformance_regressions PROPERTIES TIMEOUT 120)
            endif()
        endif()
    endif()
endif()
