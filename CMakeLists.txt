cmake_minimum_required(VERSION 3.27)
project(bitling LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Threads REQUIRED)

add_library(bitling_sim STATIC
    src/sim/cpu.cpp
    src/sim/circuit.cpp
    src/sim/systems_layout.cpp
    src/sim/desk.cpp
    src/sim/ether.cpp
    src/sim/parts.cpp
    src/sim/soc_devices.cpp
    src/sim/wave_units.cpp
)
target_include_directories(bitling_sim PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/firmware/sdk"
)
target_compile_options(bitling_sim PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(bitling_sim PRIVATE Threads::Threads)

add_subdirectory(firmware)

include(CTest)
add_subdirectory(src/daemon)

add_library(bitling_workbench_session STATIC src/workbench/session.cpp)
target_include_directories(bitling_workbench_session
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
target_link_libraries(bitling_workbench_session
    PUBLIC bitling_daemon_runtime bitling_sim
)
target_compile_options(bitling_workbench_session PRIVATE
    -Wall -Wextra -Wpedantic
)

if(BUILD_TESTING)
    add_executable(bitling_cpu_tests tests/cpu.cpp)
    target_link_libraries(bitling_cpu_tests PRIVATE bitling_sim)
    target_compile_options(bitling_cpu_tests PRIVATE -Wall -Wextra -Wpedantic -UNDEBUG)
    add_test(NAME cpu COMMAND bitling_cpu_tests)

    add_executable(bitling_desk_tests tests/desk.cpp)
    target_link_libraries(bitling_desk_tests PRIVATE bitling_sim)
    target_compile_options(bitling_desk_tests PRIVATE -Wall -Wextra -Wpedantic -UNDEBUG)
    add_test(NAME desk COMMAND bitling_desk_tests)

    add_executable(bitling_desk_parts_tests tests/desk_parts.cpp)
    target_link_libraries(bitling_desk_parts_tests PRIVATE bitling_sim)
    target_compile_options(bitling_desk_parts_tests PRIVATE
        -Wall -Wextra -Wpedantic -UNDEBUG)
    add_test(NAME desk_parts COMMAND bitling_desk_parts_tests)

    add_executable(bitling_fantasy_tests tests/fantasy.cpp)
    target_link_libraries(bitling_fantasy_tests PRIVATE bitling_sim)
    target_compile_options(bitling_fantasy_tests PRIVATE
        -Wall -Wextra -Wpedantic -UNDEBUG)
    add_test(NAME fantasy COMMAND bitling_fantasy_tests)

    add_executable(test_circuit tests/circuit.cpp)
    target_link_libraries(test_circuit PRIVATE bitling_sim)
    target_compile_options(test_circuit PRIVATE -Wall -Wextra -Wpedantic -UNDEBUG)
    add_dependencies(test_circuit bitling_firmware_synth bitling_firmware_pet)
    add_test(NAME circuit
        COMMAND test_circuit
            "${PROJECT_BINARY_DIR}/firmware/synth.elf"
            "${PROJECT_BINARY_DIR}/firmware/pet.elf")

    add_executable(bitling_living_desk_tests tests/living_desk.cpp)
    target_link_libraries(bitling_living_desk_tests PRIVATE bitling_sim)
    target_compile_options(bitling_living_desk_tests PRIVATE
        -Wall -Wextra -Wpedantic -UNDEBUG)
    add_dependencies(bitling_living_desk_tests
        bitling_firmware_scope
        bitling_firmware_synth
        bitling_firmware_pet
        bitling_firmware_motherboard
        bitling_firmware_terminal
        bitling_firmware_radio
    )
    add_test(NAME living_desk
        COMMAND bitling_living_desk_tests
            "${PROJECT_BINARY_DIR}/firmware/scope.elf"
            "${PROJECT_BINARY_DIR}/firmware/synth.elf"
            "${PROJECT_BINARY_DIR}/firmware/pet.elf"
            "${PROJECT_BINARY_DIR}/firmware/motherboard.elf"
            "${PROJECT_BINARY_DIR}/firmware/terminal.elf"
            "${PROJECT_BINARY_DIR}/firmware/radio.elf")

    add_executable(bitling_systems_tests tests/systems.cpp)
    target_link_libraries(bitling_systems_tests PRIVATE bitling_sim)
    target_compile_options(bitling_systems_tests PRIVATE
        -Wall -Wextra -Wpedantic -UNDEBUG)
    add_dependencies(bitling_systems_tests
        bitling_firmware_motherboard
        bitling_firmware_terminal
        bitling_firmware_radio
    )
    add_test(NAME systems
        COMMAND bitling_systems_tests
            "${PROJECT_BINARY_DIR}/firmware/motherboard.elf"
            "${PROJECT_BINARY_DIR}/firmware/terminal.elf"
            "${PROJECT_BINARY_DIR}/firmware/radio.elf")

    add_executable(bitling_ether_tests tests/ether.cpp)
    target_link_libraries(bitling_ether_tests PRIVATE bitling_sim)
    target_compile_options(bitling_ether_tests PRIVATE
        -Wall -Wextra -Wpedantic -UNDEBUG)
    add_test(NAME ether COMMAND bitling_ether_tests)

    add_executable(bitling_soc_devices_tests tests/soc_devices.cpp)
    target_link_libraries(bitling_soc_devices_tests PRIVATE bitling_sim)
    target_compile_options(bitling_soc_devices_tests PRIVATE
        -Wall -Wextra -Wpedantic -UNDEBUG)
    add_test(NAME soc_devices COMMAND bitling_soc_devices_tests)

    add_executable(bitling_bus_tests tests/buses.cpp)
    target_link_libraries(bitling_bus_tests PRIVATE bitling_sim)
    target_compile_options(bitling_bus_tests PRIVATE
        -Wall -Wextra -Wpedantic -UNDEBUG)
    add_dependencies(bitling_bus_tests
        bitling_firmware_bus_test
        bitling_firmware_i2c_test
    )
    add_test(NAME buses
        COMMAND bitling_bus_tests
            "${PROJECT_BINARY_DIR}/firmware/bus_test.elf"
            "${PROJECT_BINARY_DIR}/firmware/i2c_test.elf")

    add_executable(bitling_parts_tests tests/parts.cpp)
    target_link_libraries(bitling_parts_tests PRIVATE bitling_sim)
    target_compile_options(bitling_parts_tests PRIVATE
        -Wall -Wextra -Wpedantic -UNDEBUG)
    add_test(NAME parts COMMAND bitling_parts_tests)

    add_executable(bitling_wave_units_tests tests/wave_units.cpp)
    target_link_libraries(bitling_wave_units_tests PRIVATE bitling_sim)
    target_compile_options(bitling_wave_units_tests PRIVATE
        -Wall -Wextra -Wpedantic -UNDEBUG)
    add_test(NAME wave_units COMMAND bitling_wave_units_tests)

    add_executable(bitling_wave_desk_tests tests/wave_desk.cpp)
    target_link_libraries(bitling_wave_desk_tests PRIVATE bitling_sim)
    target_compile_options(bitling_wave_desk_tests PRIVATE
        -Wall -Wextra -Wpedantic -UNDEBUG)
    add_dependencies(bitling_wave_desk_tests bitling_firmware_synth)
    add_test(NAME wave_desk
        COMMAND bitling_wave_desk_tests
            "${PROJECT_BINARY_DIR}/firmware/synth.elf")

    add_executable(bitling_session_tests tests/session.cpp)
    target_link_libraries(bitling_session_tests PRIVATE bitling_workbench_session)
    target_compile_options(bitling_session_tests PRIVATE
        -Wall -Wextra -Wpedantic -UNDEBUG)
    add_dependencies(bitling_session_tests
        bitling_firmware_uart
        bitling_firmware_scope
        bitling_firmware_synth
        bitling_firmware_pet
    )
    add_test(NAME session
        COMMAND bitling_session_tests
            "${PROJECT_BINARY_DIR}/firmware/uart.elf"
            "${PROJECT_BINARY_DIR}/firmware/scope.elf"
            "${PROJECT_BINARY_DIR}/firmware/synth.elf"
            "${PROJECT_BINARY_DIR}/firmware/pet.elf")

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
set(BITLING_WYRM_DIR "" CACHE PATH
    "Optional path to a local Wyrm checkout (otherwise fetched)")

if(BITLING_BUILD_WORKBENCH)
    set(WYRM_MODULES "platform;render2d;render3d;assets;ui;imgui;audio")
    set(BITLING_COMPONENT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/assets/components")
    if(BITLING_WYRM_DIR)
        add_subdirectory("${BITLING_WYRM_DIR}"
                         "${CMAKE_CURRENT_BINARY_DIR}/wyrm"
                         EXCLUDE_FROM_ALL)
    else()
        include(FetchContent)
        FetchContent_Declare(bitling_wyrm
            URL "https://codeload.github.com/Cryptocho/wyrm/tar.gz/2f53431951dca82d85e24bd1658fd659f7959c0c"
            URL_HASH SHA256=069828dbb18c3ecffedae7cb5cbd6ca7c8d6b0d9035a9ba0034e9728288ac1c1
            TLS_VERIFY ON
        )
        FetchContent_MakeAvailable(bitling_wyrm)
        set_property(DIRECTORY "${bitling_wyrm_SOURCE_DIR}"
                     PROPERTY EXCLUDE_FROM_ALL TRUE)
    endif()
    add_subdirectory(src/workbench)
endif()
