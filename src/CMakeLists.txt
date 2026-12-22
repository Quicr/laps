# SPDX-FileCopyrightText: Copyright (c) 2024 Cisco Systems
# SPDX-License-Identifier: BSD-2-Clause

if(CLANG_TIDY_EXE)
  set_target_properties(quicr PROPERTIES CXX_CLANG_TIDY "${CLANG_TIDY_EXE}")
endif()

add_library(laps_admin_codec STATIC admin_codec.cc)
target_link_libraries(laps_admin_codec PUBLIC quicr)
target_include_directories(laps_admin_codec PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
set_target_properties(laps_admin_codec
        PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED YES
        CXX_EXTENSIONS ON)

add_library(laps_peer_fetch STATIC peer_control.cc peer_fetch.cc)
target_link_libraries(laps_peer_fetch PUBLIC quicr moq::fabric spdlog::spdlog)
target_include_directories(laps_peer_fetch PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(laps_peer_fetch
        PRIVATE
        $<$<OR:$<CXX_COMPILER_ID:Clang>,$<CXX_COMPILER_ID:AppleClang>,$<CXX_COMPILER_ID:GNU>>: -Wpedantic -Wextra -Wall>
        $<$<CXX_COMPILER_ID:MSVC>: >)
set_target_properties(laps_peer_fetch
        PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED YES
        CXX_EXTENSIONS ON)
target_compile_definitions(laps_peer_fetch PRIVATE SPDLOG_ACTIVE_LEVEL=SPDLOG_LEVEL_DEBUG)

add_executable(lapsRelay
        main.cc
        config.cc
        client_manager.cc
        metrics_publisher.cc
        admin_service.cc
        subscribe_handler.cc
        publish_handler.cc
        fetch_handler.cc
        subscribe_tracks_fanout.cc
)

target_link_libraries(lapsRelay PRIVATE quicr moq::fabric spdlog::spdlog laps_admin_codec laps_peer_fetch)
target_include_directories(lapsRelay PRIVATE
        ${PROJECT_SOURCE_DIR}/dependencies/oss)

target_compile_options(lapsRelay
        PRIVATE
        $<$<OR:$<CXX_COMPILER_ID:Clang>,$<CXX_COMPILER_ID:AppleClang>,$<CXX_COMPILER_ID:GNU>>: -Wpedantic -Wextra -Wall>
        $<$<CXX_COMPILER_ID:MSVC>: >)

set_target_properties(lapsRelay
        PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED YES
        CXX_EXTENSIONS ON)

target_compile_definitions(lapsRelay PRIVATE SPDLOG_ACTIVE_LEVEL=SPDLOG_LEVEL_DEBUG)

add_executable(lapsAdmin admin_client.cc)
target_link_libraries(lapsAdmin PRIVATE laps_admin_codec quicr spdlog::spdlog)
target_include_directories(lapsAdmin PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(lapsAdmin
        PRIVATE
        $<$<OR:$<CXX_COMPILER_ID:Clang>,$<CXX_COMPILER_ID:AppleClang>,$<CXX_COMPILER_ID:GNU>>: -Wpedantic -Wextra -Wall>
        $<$<CXX_COMPILER_ID:MSVC>: >)
set_target_properties(lapsAdmin
        PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED YES
        CXX_EXTENSIONS ON)

add_library(relay_health_check_lib STATIC relay_health_check_internal.cpp)
target_include_directories(relay_health_check_lib PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
set_target_properties(relay_health_check_lib
        PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED YES
        CXX_EXTENSIONS OFF)

add_executable(relay_health_check relay_health_check.cpp)
target_link_libraries(relay_health_check PRIVATE quicr spdlog::spdlog relay_health_check_lib)

target_compile_options(relay_health_check
        PRIVATE
        $<$<OR:$<CXX_COMPILER_ID:Clang>,$<CXX_COMPILER_ID:AppleClang>,$<CXX_COMPILER_ID:GNU>>: -Wpedantic -Wextra -Wall>
        $<$<CXX_COMPILER_ID:MSVC>: >)

set_target_properties(relay_health_check
        PROPERTIES
        CXX_STANDARD 20
        CXX_STANDARD_REQUIRED YES
        CXX_EXTENSIONS OFF)
