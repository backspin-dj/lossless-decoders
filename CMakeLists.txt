# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Thomas Geraghty

cmake_minimum_required(VERSION 3.16)

project(lossless_decoders VERSION 0.1.0 LANGUAGES C)

include(CheckCCompilerFlag)
include(CTest)
include(GNUInstallDirs)

option(LOSSLESS_DECODERS_BUILD_EXAMPLES "Build standalone C11 example program" ON)
option(LOSSLESS_DECODERS_ENABLE_TRAPS "Enable signed-overflow, divide-by-zero, and shift UB traps where supported" ON)

add_library(lossless_decoders STATIC
    src/lossless_flac.c
    src/lossless_alac.c
)
add_library(lossless_decoders::lossless_decoders ALIAS lossless_decoders)

target_include_directories(lossless_decoders
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/lossless-decoders>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)

set_target_properties(lossless_decoders PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
    PUBLIC_HEADER "include/lossless_flac.h;include/lossless_alac.h"
)

if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang|AppleClang")
    set(LOSSLESS_WARNING_FLAGS -Wall -Wextra -Wpedantic -Werror -fno-common)
elseif(MSVC)
    set(LOSSLESS_WARNING_FLAGS /W4 /WX)
endif()

target_compile_options(lossless_decoders PRIVATE ${LOSSLESS_WARNING_FLAGS})

if(LOSSLESS_DECODERS_ENABLE_TRAPS AND CMAKE_C_COMPILER_ID MATCHES "GNU|Clang|AppleClang")
    # Clang traps with `-fsanitize-trap=`; GCC only knows `-fsanitize-undefined-trap-on-error`.
    set(LOSSLESS_TRAP_CHECKS signed-integer-overflow,integer-divide-by-zero,shift)
    check_c_compiler_flag(
        "-fsanitize=${LOSSLESS_TRAP_CHECKS} -fsanitize-trap=${LOSSLESS_TRAP_CHECKS}"
        LOSSLESS_HAS_SANITIZE_TRAP
    )
    if(LOSSLESS_HAS_SANITIZE_TRAP)
        target_compile_options(lossless_decoders PRIVATE
            -fsanitize=${LOSSLESS_TRAP_CHECKS}
            -fsanitize-trap=${LOSSLESS_TRAP_CHECKS}
        )
    else()
        check_c_compiler_flag(
            "-fsanitize=${LOSSLESS_TRAP_CHECKS} -fsanitize-undefined-trap-on-error"
            LOSSLESS_HAS_UBSAN_TRAP_ON_ERROR
        )
        if(LOSSLESS_HAS_UBSAN_TRAP_ON_ERROR)
            target_compile_options(lossless_decoders PRIVATE
                -fsanitize=${LOSSLESS_TRAP_CHECKS}
                -fsanitize-undefined-trap-on-error
            )
        endif()
    endif()
endif()

if(BUILD_TESTING)
    add_executable(test_c_api tests/c/test_c_api.c)
    target_link_libraries(test_c_api PRIVATE lossless_decoders)
    target_include_directories(test_c_api PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures)
    set_target_properties(test_c_api PROPERTIES
        C_STANDARD 11
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
    )
    target_compile_options(test_c_api PRIVATE ${LOSSLESS_WARNING_FLAGS})
    add_test(NAME lossless_decoders.c_api COMMAND test_c_api)
endif()

if(LOSSLESS_DECODERS_BUILD_EXAMPLES)
    add_executable(decode_lossless examples/decode_lossless.c)
    target_link_libraries(decode_lossless PRIVATE lossless_decoders)
    set_target_properties(decode_lossless PROPERTIES
        C_STANDARD 11
        C_STANDARD_REQUIRED ON
        C_EXTENSIONS OFF
    )
    target_compile_options(decode_lossless PRIVATE ${LOSSLESS_WARNING_FLAGS})
    if(BUILD_TESTING)
        add_test(NAME lossless_decoders.example COMMAND decode_lossless)
    endif()
endif()

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    install(TARGETS lossless_decoders
        EXPORT lossless_decodersTargets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        PUBLIC_HEADER DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/lossless-decoders
    )
    install(EXPORT lossless_decodersTargets
        FILE lossless_decodersTargets.cmake
        NAMESPACE lossless_decoders::
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/lossless_decoders
    )
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/lossless_decodersConfig.cmake"
        "include(\"\${CMAKE_CURRENT_LIST_DIR}/lossless_decodersTargets.cmake\")\n")
    install(FILES "${CMAKE_CURRENT_BINARY_DIR}/lossless_decodersConfig.cmake"
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/lossless_decoders
    )
endif()
