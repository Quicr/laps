# SPDX-FileCopyrightText: Copyright (c) 2024 Cisco Systems
# SPDX-License-Identifier: BSD-2-Clause

add_executable(laps_test
        main.cc
        track_ranking.cc
        relay_health_check_test.cc
        admin_codec_test.cc
)
target_include_directories(laps_test PRIVATE ${PROJECT_SOURCE_DIR}/src)

target_link_libraries(laps_test PRIVATE quicr spdlog::spdlog doctest::doctest relay_health_check_lib laps_admin_codec)

target_compile_options(laps_test
        PRIVATE
        $<$<OR:$<CXX_COMPILER_ID:Clang>,$<CXX_COMPILER_ID:AppleClang>,$<CXX_COMPILER_ID:GNU>>: -Wpedantic -Wextra -Wall>
        $<$<CXX_COMPILER_ID:MSVC>: >)

set_target_properties(laps_test
        PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED YES
        CXX_EXTENSIONS ON)

if (CLANG_TIDY_EXE)
    set_target_properties(laps_test PROPERTIES CXX_CLANG_TIDY "${CLANG_TIDY_EXE}")
endif ()

if (CMAKE_CXX_COMPILER_ID MATCHES "Clang" OR CMAKE_CXX_COMPILER_ID MATCHES "GNU")
    target_compile_options(laps_test PRIVATE -Wall -pedantic -Wextra)
endif ()

if (MSVC)
    target_compile_options(laps_test PRIVATE /W4 /WX)
    target_compile_definitions(laps_test _CRT_SECURE_NO_WARNINGS)
endif ()

include(${CMAKE_SOURCE_DIR}/dependencies/doctest/scripts/cmake/doctest.cmake)
doctest_discover_tests(laps_test)

# Scoped test target for relay_health_check helpers — kept separate so it stays
# green even when broader peering tests are temporarily out of sync with
# libquicr's evolving public API.
add_executable(relay_health_check_test
        main.cc
        relay_health_check_test.cc
)
target_include_directories(relay_health_check_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(relay_health_check_test PRIVATE doctest::doctest relay_health_check_lib)
set_target_properties(relay_health_check_test
        PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED YES
        CXX_EXTENSIONS ON)
doctest_discover_tests(relay_health_check_test)

# Integration tests
add_executable(laps_integration_test
        main.cc
        integration/subscribe_namespace.cc
        integration/subscribe_tracks.cc
)
target_link_libraries(laps_integration_test PRIVATE laps doctest::doctest)
target_compile_options(laps_integration_test
        PRIVATE
        $<$<OR:$<CXX_COMPILER_ID:Clang>,$<CXX_COMPILER_ID:AppleClang>,$<CXX_COMPILER_ID:GNU>>: -Wpedantic -Wextra -Wall>
        $<$<CXX_COMPILER_ID:MSVC>: >)
set_target_properties(laps_integration_test
        PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED YES
        CXX_EXTENSIONS ON)

find_program(LAPS_OPENSSL_EXECUTABLE openssl REQUIRED)
add_custom_command(
        OUTPUT server-key.pem server-cert.pem
        COMMAND ${LAPS_OPENSSL_EXECUTABLE} genpkey -algorithm EC -pkeyopt ec_paramgen_curve:P-256
                -out server-key.pem
        COMMAND ${LAPS_OPENSSL_EXECUTABLE} req -new -x509 -sha256 -days 3650 -subj /CN=localhost
                -addext subjectAltName=DNS:localhost,IP:127.0.0.1 -key server-key.pem -out server-cert.pem
        WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
        COMMENT "Creating integration test certificate"
        VERBATIM)
add_custom_target(laps_integration_test_cert DEPENDS server-key.pem server-cert.pem)
add_dependencies(laps_integration_test laps_integration_test_cert)

doctest_discover_tests(laps_integration_test WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
set_property(DIRECTORY APPEND PROPERTY TEST_INCLUDE_FILES
        ${CMAKE_CURRENT_SOURCE_DIR}/integration/ctest_properties.cmake)
