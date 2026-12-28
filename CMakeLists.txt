cmake_minimum_required(VERSION 3.21)
project(numkit_m_codegen VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    foreach(_ig_env "$ENV{USERPROFILE}" "$ENV{HOME}")
        if(NOT "${_ig_env}" STREQUAL "")
            file(TO_CMAKE_PATH "${_ig_env}/.numkit" _ig_pfx)
            list(APPEND CMAKE_IGNORE_PREFIX_PATH "${_ig_pfx}")
        endif()
    endforeach()
endif()

if(MSVC)
    add_compile_options($<$<COMPILE_LANGUAGE:CXX>:/MP> $<$<COMPILE_LANGUAGE:CXX>:/bigobj>)
else()
    add_compile_options(-Wall -Wextra -fPIC)
endif()

option(NUMKIT_WITH_SIMD        "Enable Highway SIMD acceleration" ON)
option(NUMKIT_BUILD_TESTS      "Build GoogleTest suites for numkit_m_codegen" ON)
option(NUMKIT_BUILD_BENCHMARKS "Build Google Benchmark suite for numkit_m_codegen" OFF)

include(FetchContent)

# ── Local sibling keelcpp checkouts (when built standalone) ───────────────
foreach(_keel_pair
    "KEEL:keel"
    "KEEL_REGEX:regex"
    "KEEL_VMATH:vmath"
    "KEEL_CRYPTO:crypto"
    "KEEL_LINALG:linalg"
)
    string(REPLACE ":" ";" _keel_parts "${_keel_pair}")
    list(GET _keel_parts 0 _keel_var)
    list(GET _keel_parts 1 _keel_dir)
    if(NOT DEFINED FETCHCONTENT_SOURCE_DIR_${_keel_var})
        foreach(_cand
            "${CMAKE_CURRENT_SOURCE_DIR}/../../../../keelcpp/${_keel_dir}"
            "${CMAKE_CURRENT_SOURCE_DIR}/../../../keelcpp/${_keel_dir}"
            "${CMAKE_CURRENT_SOURCE_DIR}/../../keelcpp/${_keel_dir}"
        )
            if(EXISTS "${_cand}/CMakeLists.txt")
                set(FETCHCONTENT_SOURCE_DIR_${_keel_var} "${_cand}" CACHE PATH "")
                break()
            endif()
        endforeach()
    endif()
endforeach()

if(NOT TARGET keel::keel)
    if(DEFINED FETCHCONTENT_SOURCE_DIR_KEEL)
        set(KEEL_BUILD_TESTS OFF CACHE BOOL "" FORCE)
        set(KEEL_BUILD_BENCHMARKS OFF CACHE BOOL "" FORCE)
        FetchContent_Declare(keel GIT_REPOSITORY https://github.com/keelcpp/keel.git GIT_TAG main)
        FetchContent_MakeAvailable(keel)
    else()
        find_package(keel QUIET CONFIG)
    endif()
endif()

if(NOT TARGET keel::crypto)
    find_package(keel_crypto QUIET CONFIG)
    if(TARGET keel::keel_crypto AND NOT TARGET keel::crypto)
        add_library(keel::crypto ALIAS keel::keel_crypto)
    endif()
endif()
if(NOT TARGET keel::crypto)
    set(KEEL_CRYPTO_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(keel_crypto GIT_REPOSITORY https://github.com/keelcpp/crypto.git GIT_TAG 71440c13e50e0bb06518abda8192e1d79ec0ecbd)
    FetchContent_MakeAvailable(keel_crypto)
endif()

if(NOT TARGET numkit_codegen_core)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../codegen/CMakeLists.txt")
        add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../codegen" _deps/numkit_codegen)
    else()
        FetchContent_Declare(numkit_codegen GIT_REPOSITORY https://github.com/numkit/codegen.git GIT_TAG main)
        FetchContent_MakeAvailable(numkit_codegen)
    endif()
endif()

if(NOT TARGET numkit_m_lang)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../m_lang/CMakeLists.txt")
        add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../m_lang" _deps/numkit_m_lang)
    else()
        FetchContent_Declare(numkit_m_lang GIT_REPOSITORY https://github.com/numkit/m_lang.git GIT_TAG main)
        FetchContent_MakeAvailable(numkit_m_lang)
    endif()
endif()

# ── L2 Codegen Library: numkit_m_codegen ──────────────────────────────────
file(GLOB NUMKIT_M_CODEGEN_SOURCES CONFIGURE_DEPENDS
    "src/*.cpp"
    "src/emit/*.cpp"
    "src/ir/*.cpp"
    "src/transfer/*.cpp"
)

add_library(numkit_m_codegen STATIC ${NUMKIT_M_CODEGEN_SOURCES})
add_library(numkit::m_codegen ALIAS numkit_m_codegen)

target_include_directories(numkit_m_codegen
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_BINARY_DIR}/generated
)
target_link_libraries(numkit_m_codegen
    PUBLIC
        numkit_m_lang
        numkit_codegen_core
    PRIVATE
        keel::crypto
)

get_target_property(_MCG_CG_SDIR numkit_codegen_core SOURCE_DIR)
include("${_MCG_CG_SDIR}/cmake/NumkitCollectAotDeps.cmake")
numkit_collect_aot_static_deps(_MCG_SDK_LIBS _MCG_SDK_INCS numkit_m_codegen)
numkit_format_cxx_string_array(_MCG_SDK_LIBS_INIT ${_MCG_SDK_LIBS})
numkit_format_cxx_string_array(_MCG_SDK_INCS_INIT ${_MCG_SDK_INCS})
set(_MCG_PATHS_HDR "${CMAKE_CURRENT_BINARY_DIR}/generated/m_codegen_sdk_paths.hpp")
string(CONCAT _MCG_PATHS_TEXT
    "#pragma once\n"
    "#define NUMKIT_M_CODEGEN_SDK_LIBS_INIT ${_MCG_SDK_LIBS_INIT}\n"
    "#define NUMKIT_M_CODEGEN_SDK_INCS_INIT ${_MCG_SDK_INCS_INIT}\n"
)
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(_MCG_WRITE_PATHS TRUE)
if(EXISTS "${_MCG_PATHS_HDR}")
    file(READ "${_MCG_PATHS_HDR}" _MCG_EXISTING_PATHS)
    if(_MCG_EXISTING_PATHS STREQUAL "${_MCG_PATHS_TEXT}")
        set(_MCG_WRITE_PATHS FALSE)
    endif()
endif()
if(_MCG_WRITE_PATHS)
    file(WRITE "${_MCG_PATHS_HDR}" "${_MCG_PATHS_TEXT}")
endif()

if(DEFINED FETCHCONTENT_SOURCE_DIR_KEEL
   AND EXISTS "${FETCHCONTENT_SOURCE_DIR_KEEL}/cmake/KeelGuidelines.cmake"
   AND NOT COMMAND keel_enforce_guidelines)
    include("${FETCHCONTENT_SOURCE_DIR_KEEL}/cmake/KeelGuidelines.cmake")
endif()

if(COMMAND keel_enforce_guidelines AND NOT TARGET numkit_m_codegen_keel_guidelines)
    keel_enforce_guidelines(numkit_m_codegen
        SCOPE ALL
        BAN_STL ON
        BAN_RAW_INTS ALL
        BAN_RAW_FLOATS ALL
        ALLOW_STDEXCEPT OFF
        ALLOW_STDEXCEPT_IN_HEADERS OFF
        HEADERS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/include"
        ALLOWED_ANGLE_PREFIXES "numkit/" "stem/"
        WARNINGS OFF
    )
endif()

# ── Unit Tests ────────────────────────────────────────────────────────────
if(NUMKIT_BUILD_TESTS AND NOT EMSCRIPTEN)
    enable_testing()

    if(NOT TARGET GTest::gtest_main)
        FetchContent_Declare(googletest GIT_REPOSITORY https://github.com/google/googletest.git GIT_TAG v1.14.0)
        set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
        set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
        FetchContent_MakeAvailable(googletest)
    endif()

    add_executable(numkit_m_codegen_test
        tests/classinfo_test.cpp
        tests/indexing_test.cpp
        tests/inference_test.cpp
        tests/monomorphize_test.cpp
        tests/transfer_test.cpp
        tests/type_lattice_test.cpp
        tests/wave_c1_foundation_test.cpp
        tests/wave_c2_ir_test.cpp
    )
    target_include_directories(numkit_m_codegen_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${_MCG_CG_SDIR}/tests
    )
    target_compile_definitions(numkit_m_codegen_test PRIVATE NUMKIT_TEST_CMAKE_BIN="${CMAKE_COMMAND}")
    if(DEFINED _KEEL_GUIDELINES_CMAKE_DIR AND EXISTS "${_KEEL_GUIDELINES_CMAKE_DIR}/KeelCheckGuidelines.cmake")
        target_compile_definitions(numkit_m_codegen_test PRIVATE
            NUMKIT_TEST_KEEL_CHECK_SCRIPT="${_KEEL_GUIDELINES_CMAKE_DIR}/KeelCheckGuidelines.cmake")
    elseif(DEFINED FETCHCONTENT_SOURCE_DIR_KEEL AND EXISTS "${FETCHCONTENT_SOURCE_DIR_KEEL}/cmake/KeelCheckGuidelines.cmake")
        target_compile_definitions(numkit_m_codegen_test PRIVATE
            NUMKIT_TEST_KEEL_CHECK_SCRIPT="${FETCHCONTENT_SOURCE_DIR_KEEL}/cmake/KeelCheckGuidelines.cmake")
    endif()
    target_link_libraries(numkit_m_codegen_test PRIVATE
        numkit_m_codegen
        GTest::gtest_main
    )
    add_test(NAME numkit_m_codegen_test COMMAND numkit_m_codegen_test)

    set(_mcg_saved_bt ${NUMKIT_BUILD_TESTS})
    set(NUMKIT_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    foreach(_mcg_tdep math linalg io str)
        if(NOT TARGET numkit_${_mcg_tdep})
            if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../${_mcg_tdep}/CMakeLists.txt")
                add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../${_mcg_tdep}" _deps/numkit_${_mcg_tdep})
            else()
                FetchContent_Declare(
                    numkit_${_mcg_tdep}
                    GIT_REPOSITORY https://github.com/numkit/${_mcg_tdep}.git
                    GIT_TAG main
                )
                FetchContent_MakeAvailable(numkit_${_mcg_tdep})
            endif()
        endif()
    endforeach()
    set(NUMKIT_BUILD_TESTS ${_mcg_saved_bt} CACHE BOOL "" FORCE)

    numkit_collect_aot_static_deps(_MCG_TEST_SDK_LIBS _MCG_TEST_SDK_INCS
        numkit_m_codegen numkit_math numkit_linalg numkit_io numkit_str)
    numkit_format_cxx_string_array(_MCG_TEST_SDK_LIBS_INIT ${_MCG_TEST_SDK_LIBS})
    numkit_format_cxx_string_array(_MCG_TEST_SDK_INCS_INIT ${_MCG_TEST_SDK_INCS})
    set(_MCG_TEST_PATHS_HDR "${CMAKE_CURRENT_BINARY_DIR}/generated/m_codegen_test_sdk_paths.hpp")
    string(CONCAT _MCG_TEST_PATHS_TEXT
        "#pragma once\n"
        "#define NUMKIT_MCG_TEST_SDK_LIBS_INIT ${_MCG_TEST_SDK_LIBS_INIT}\n"
        "#define NUMKIT_MCG_TEST_SDK_INCS_INIT ${_MCG_TEST_SDK_INCS_INIT}\n"
    )
    file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/generated")
    set(_MCG_WRITE_TEST_PATHS TRUE)
    if(EXISTS "${_MCG_TEST_PATHS_HDR}")
        file(READ "${_MCG_TEST_PATHS_HDR}" _MCG_EXISTING_TEST_PATHS)
        if(_MCG_EXISTING_TEST_PATHS STREQUAL "${_MCG_TEST_PATHS_TEXT}")
            set(_MCG_WRITE_TEST_PATHS FALSE)
        endif()
    endif()
    if(_MCG_WRITE_TEST_PATHS)
        file(WRITE "${_MCG_TEST_PATHS_HDR}" "${_MCG_TEST_PATHS_TEXT}")
    endif()

    add_executable(numkit_m_codegen_e2e_test
        tests/wave_c3_emitter_test.cpp
        tests/sdk_e2e/aot_test.cpp
        tests/sdk_e2e/driver_test.cpp
        tests/sdk_e2e/tiered_test.cpp
        tests/sdk_e2e/transfer_diff_test.cpp
        tests/sdk_e2e/wave_c4_differential_e2e_test.cpp
        tests/sdk_e2e/wave_c5_polish_test.cpp
    )
    target_include_directories(numkit_m_codegen_e2e_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/tests
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${_MCG_CG_SDIR}/tests
        ${CMAKE_CURRENT_BINARY_DIR}/generated
    )
    target_compile_definitions(numkit_m_codegen_e2e_test PRIVATE NUMKIT_TEST_CMAKE_BIN="${CMAKE_COMMAND}")
    if(DEFINED _KEEL_GUIDELINES_CMAKE_DIR AND EXISTS "${_KEEL_GUIDELINES_CMAKE_DIR}/KeelCheckGuidelines.cmake")
        target_compile_definitions(numkit_m_codegen_e2e_test PRIVATE
            NUMKIT_TEST_KEEL_CHECK_SCRIPT="${_KEEL_GUIDELINES_CMAKE_DIR}/KeelCheckGuidelines.cmake")
    elseif(DEFINED FETCHCONTENT_SOURCE_DIR_KEEL AND EXISTS "${FETCHCONTENT_SOURCE_DIR_KEEL}/cmake/KeelCheckGuidelines.cmake")
        target_compile_definitions(numkit_m_codegen_e2e_test PRIVATE
            NUMKIT_TEST_KEEL_CHECK_SCRIPT="${FETCHCONTENT_SOURCE_DIR_KEEL}/cmake/KeelCheckGuidelines.cmake")
    endif()
    target_link_libraries(numkit_m_codegen_e2e_test PRIVATE
        numkit_m_codegen
        numkit_math
        numkit_linalg
        numkit_io
        numkit_str
        GTest::gtest_main
    )
    if(MSVC)
        target_compile_options(numkit_m_codegen_e2e_test PRIVATE /W3 /MP /bigobj)
    endif()
    add_test(NAME numkit_m_codegen_e2e_test COMMAND numkit_m_codegen_e2e_test)
endif()

# ── Benchmarks ────────────────────────────────────────────────────────────
if(NUMKIT_BUILD_BENCHMARKS AND NOT EMSCRIPTEN)
    find_package(benchmark QUIET CONFIG)
    if(NOT TARGET benchmark::benchmark_main)
        FetchContent_Declare(
            googlebenchmark
            GIT_REPOSITORY https://github.com/google/benchmark.git
            GIT_TAG v1.8.3
        )
        set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
        set(BENCHMARK_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
        FetchContent_MakeAvailable(googlebenchmark)
    endif()

    add_executable(biquad_codegen_bench benchmarks/biquad_codegen_bench.cpp)
    target_link_libraries(biquad_codegen_bench PRIVATE
        numkit_m_codegen
        benchmark::benchmark_main
    )
endif()

# ── Standalone Install Rules ──────────────────────────────────────────────
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    include(GNUInstallDirs)
    install(TARGETS numkit_m_codegen
        ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
        LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
        RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
    )
    install(DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/include/"
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}"
    )
endif()
