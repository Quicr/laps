# SPDX-FileCopyrightText: Copyright (c) 2026 Cisco Systems
# SPDX-License-Identifier: BSD-2-Clause

# One port for the relay, one for peering
if(DEFINED laps_integration_test_TESTS)
    set(port 42000)
    foreach(test_name IN LISTS laps_integration_test_TESTS)
        set_tests_properties("${test_name}" PROPERTIES ENVIRONMENT "LAPS_TEST_PORT=${port}")
        math(EXPR port "${port} + 2")
    endforeach()
endif()
