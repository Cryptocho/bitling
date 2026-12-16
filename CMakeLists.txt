cmake_minimum_required(VERSION 3.27)
project(bitling LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(bitling_sim STATIC
    src/sim/cpu.cpp
    src/sim/desk.cpp
)
target_include_directories(bitling_sim PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/firmware/sdk"
)
target_compile_options(bitling_sim PRIVATE -Wall -Wextra -Wpedantic)

add_subdirectory(firmware)

include(CTest)
if(BUILD_TESTING)
    add_executable(bitling_cpu_tests tests/cpu.cpp)
    target_link_libraries(bitling_cpu_tests PRIVATE bitling_sim)
    target_compile_options(bitling_cpu_tests PRIVATE -Wall -Wextra -Wpedantic -UNDEBUG)
    add_test(NAME cpu COMMAND bitling_cpu_tests)

    add_executable(bitling_desk_tests tests/desk.cpp)
    target_link_libraries(bitling_desk_tests PRIVATE bitling_sim)
    target_compile_options(bitling_desk_tests PRIVATE -Wall -Wextra -Wpedantic -UNDEBUG)
    add_test(NAME desk COMMAND bitling_desk_tests)

    add_executable(bitling_fantasy_tests tests/fantasy.cpp)
    target_link_libraries(bitling_fantasy_tests PRIVATE bitling_sim)
    target_compile_options(bitling_fantasy_tests PRIVATE
        -Wall -Wextra -Wpedantic -UNDEBUG)
    add_test(NAME fantasy COMMAND bitling_fantasy_tests)

    add_executable(bitling_m0_tests tests/m0_e2e.cpp)
    target_link_libraries(bitling_m0_tests PRIVATE bitling_sim)
    target_compile_options(bitling_m0_tests PRIVATE -Wall -Wextra -Wpedantic)
    add_dependencies(bitling_m0_tests firmware)
    add_test(NAME m0_blink_safe
        COMMAND bitling_m0_tests blink-safe "${PROJECT_BINARY_DIR}/firmware/blink.elf")
    add_test(NAME m0_blink_overcurrent_reset
        COMMAND bitling_m0_tests blink-overcurrent-reset "${PROJECT_BINARY_DIR}/firmware/blink.elf")
    add_test(NAME m0_uart_scope
        COMMAND bitling_m0_tests uart-scope
            "${PROJECT_BINARY_DIR}/firmware/uart.elf"
            "${PROJECT_BINARY_DIR}/firmware/scope.elf")
endif()

option(BITLING_BUILD_WORKBENCH "Build the optional Wyrm workbench" OFF)
set(BITLING_WYRM_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../wyrm" CACHE PATH
    "Path to the Wyrm checkout")

if(BITLING_BUILD_WORKBENCH)
    set(WYRM_MODULES "platform;render2d;render3d;assets;ui;imgui;audio")
    set(BITLING_COMPONENT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/assets/components")
    add_subdirectory("${BITLING_WYRM_DIR}"
                     "${CMAKE_CURRENT_BINARY_DIR}/wyrm"
                     EXCLUDE_FROM_ALL)
    add_subdirectory(src/workbench)
endif()
