set(_bitling_src "${PROJECT_SOURCE_DIR}/src")
set(_bitling_tests "${PROJECT_SOURCE_DIR}/tests")
if(NOT DEFINED BITLING_COMPONENT_DIR)
    set(BITLING_COMPONENT_DIR "${PROJECT_SOURCE_DIR}/assets/components")
endif()
set(_bitling_uart_firmware "${PROJECT_BINARY_DIR}/firmware/uart.elf")
set(_bitling_scope_firmware "${PROJECT_BINARY_DIR}/firmware/scope.elf")

function(bitling_workbench_target target)
    target_compile_features(${target} PRIVATE cxx_std_20)
    target_include_directories(${target} PRIVATE "${_bitling_src}")
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
endfunction()

function(bitling_workbench_paths target)
    target_compile_definitions(${target} PRIVATE
        BITLING_COMPONENT_DIR="${BITLING_COMPONENT_DIR}"
        BITLING_UART_FIRMWARE="${_bitling_uart_firmware}"
        BITLING_SCOPE_FIRMWARE="${_bitling_scope_firmware}"
    )
endfunction()

# Physical pad-to-simulation mapping is deliberately independent of Wyrm.
add_library(bitling_workbench_circuit STATIC circuit.cpp)
bitling_workbench_target(bitling_workbench_circuit)
target_include_directories(bitling_workbench_circuit PUBLIC "${_bitling_src}")
target_link_libraries(bitling_workbench_circuit PUBLIC bitling_sim)

add_library(bitling_workbench_input STATIC interaction.cpp)
bitling_workbench_target(bitling_workbench_input)
target_include_directories(bitling_workbench_input PUBLIC "${_bitling_src}")
target_link_libraries(bitling_workbench_input
    PUBLIC bitling_workbench_circuit wyrm::render3d
)

add_library(bitling_workbench_scene STATIC scene.cpp)
bitling_workbench_target(bitling_workbench_scene)
target_include_directories(bitling_workbench_scene PUBLIC "${_bitling_src}")
target_link_libraries(bitling_workbench_scene
    PUBLIC bitling_workbench_circuit wyrm::render3d wyrm::assets
)

add_executable(bitling_workbench main.cpp)
bitling_workbench_target(bitling_workbench)
bitling_workbench_paths(bitling_workbench)
target_link_libraries(bitling_workbench PRIVATE
    bitling_workbench_input
    bitling_workbench_scene
    wyrm::platform
    wyrm::render3d
    wyrm::assets
    wyrm::imgui
    wyrm::render2d
    wyrm::ui
    wyrm::audio
)
add_dependencies(bitling_workbench bitling_firmware_uart bitling_firmware_scope)

if(BUILD_TESTING)
    find_package(nlohmann_json CONFIG REQUIRED)

    add_executable(bitling_workbench_tests "${_bitling_tests}/workbench.cpp")
    bitling_workbench_target(bitling_workbench_tests)
    target_compile_options(bitling_workbench_tests PRIVATE -UNDEBUG)
    bitling_workbench_paths(bitling_workbench_tests)
    target_link_libraries(bitling_workbench_tests PRIVATE
        bitling_workbench_scene
        bitling_workbench_circuit
        nlohmann_json::nlohmann_json
    )
    add_test(NAME workbench
        COMMAND bitling_workbench_tests "${_bitling_uart_firmware}" "${_bitling_scope_firmware}"
    )
    set_tests_properties(workbench PROPERTIES
        FAIL_REGULAR_EXPRESSION "Validation Error|VUID-|SYNC-HAZARD"
    )
    add_dependencies(bitling_workbench_tests bitling_firmware_uart bitling_firmware_scope)

    add_executable(bitling_workbench_input_tests "${_bitling_tests}/workbench_input.cpp")
    bitling_workbench_target(bitling_workbench_input_tests)
    target_compile_options(bitling_workbench_input_tests PRIVATE -UNDEBUG)
    bitling_workbench_paths(bitling_workbench_input_tests)
    target_link_libraries(bitling_workbench_input_tests PRIVATE bitling_workbench_input)
    add_test(NAME workbench_input COMMAND bitling_workbench_input_tests)

    add_executable(bitling_workbench_runtime_tests "${_bitling_tests}/workbench_runtime.cpp")
    bitling_workbench_target(bitling_workbench_runtime_tests)
    target_compile_options(bitling_workbench_runtime_tests PRIVATE -UNDEBUG)
    bitling_workbench_paths(bitling_workbench_runtime_tests)
    target_link_libraries(bitling_workbench_runtime_tests PRIVATE bitling_workbench_circuit)
    add_test(NAME workbench_runtime
        COMMAND bitling_workbench_runtime_tests "${_bitling_uart_firmware}" "${_bitling_scope_firmware}"
    )
    add_dependencies(bitling_workbench_runtime_tests bitling_firmware_uart bitling_firmware_scope)
endif()
