set(_bitling_src "${PROJECT_SOURCE_DIR}/src")
set(_bitling_tests "${PROJECT_SOURCE_DIR}/tests")
set(_bitling_firmware_dir "${PROJECT_BINARY_DIR}/firmware")
set(_bitling_uart_firmware "${_bitling_firmware_dir}/uart.elf")
set(_bitling_scope_firmware "${_bitling_firmware_dir}/scope.elf")
set(_bitling_synth_firmware "${_bitling_firmware_dir}/synth.elf")
set(_bitling_pet_firmware "${_bitling_firmware_dir}/pet.elf")
if(NOT DEFINED BITLING_COMPONENT_DIR)
    set(BITLING_COMPONENT_DIR "${PROJECT_SOURCE_DIR}/assets/components")
endif()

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
        BITLING_SYNTH_FIRMWARE="${_bitling_synth_firmware}"
        BITLING_PET_FIRMWARE="${_bitling_pet_firmware}"
        BITLING_TERMINAL_FIRMWARE="${_bitling_firmware_dir}/terminal.elf"
        BITLING_RADIO_FIRMWARE="${_bitling_firmware_dir}/radio.elf"
        BITLING_MOTHERBOARD_FIRMWARE="${_bitling_firmware_dir}/motherboard.elf"
    )
endfunction()

add_library(bitling_workbench_input STATIC interaction.cpp)
bitling_workbench_target(bitling_workbench_input)
target_include_directories(bitling_workbench_input PUBLIC "${_bitling_src}")
target_link_libraries(bitling_workbench_input
    PUBLIC bitling_workbench_session wyrm::render3d
)

add_library(bitling_workbench_scene STATIC scene.cpp)
bitling_workbench_target(bitling_workbench_scene)
target_include_directories(bitling_workbench_scene PUBLIC "${_bitling_src}")
target_link_libraries(bitling_workbench_scene
    PUBLIC bitling_workbench_session wyrm::render3d wyrm::assets
)

add_library(bitling_workbench_toolbar STATIC toolbar.cpp)
bitling_workbench_target(bitling_workbench_toolbar)
target_include_directories(bitling_workbench_toolbar PUBLIC "${_bitling_src}")
target_link_libraries(bitling_workbench_toolbar
    PUBLIC bitling_workbench_session wyrm::ui wyrm::render2d
)

add_library(bitling_workbench_audio STATIC audio.cpp soundscape.cpp)
bitling_workbench_target(bitling_workbench_audio)
target_include_directories(bitling_workbench_audio PUBLIC "${_bitling_src}")
target_link_libraries(bitling_workbench_audio
    PUBLIC bitling_workbench_session
    PRIVATE wyrm::audio
)

add_executable(bitling_workbench main.cpp)
bitling_workbench_target(bitling_workbench)
bitling_workbench_paths(bitling_workbench)
target_link_libraries(bitling_workbench PRIVATE
    bitling_workbench_input
    bitling_workbench_scene
    bitling_workbench_toolbar
    bitling_workbench_audio
    wyrm::platform
    wyrm::render3d
    wyrm::assets
    wyrm::imgui
    wyrm::render2d
    wyrm::ui
    wyrm::audio
)
add_dependencies(bitling_workbench
    bitling_firmware_uart
    bitling_firmware_scope
    bitling_firmware_synth
    bitling_firmware_pet
    bitling_firmware_terminal
    bitling_firmware_radio
    bitling_firmware_motherboard
)

if(BUILD_TESTING)
    add_executable(bitling_workbench_tests "${_bitling_tests}/workbench.cpp")
    bitling_workbench_target(bitling_workbench_tests)
    target_compile_options(bitling_workbench_tests PRIVATE -UNDEBUG)
    bitling_workbench_paths(bitling_workbench_tests)
    target_link_libraries(bitling_workbench_tests PRIVATE
        bitling_workbench_scene
        bitling_workbench_session
    )
    add_test(NAME workbench
        COMMAND bitling_workbench_tests
            "${_bitling_uart_firmware}"
            "${_bitling_scope_firmware}"
            "${_bitling_synth_firmware}"
            "${_bitling_pet_firmware}"
            "${PROJECT_BINARY_DIR}/workbench-offscreen.png"
    )
    set_tests_properties(workbench PROPERTIES
        FAIL_REGULAR_EXPRESSION "Validation Error|VUID-|SYNC-HAZARD"
    )
    add_dependencies(bitling_workbench_tests
        bitling_firmware_uart
        bitling_firmware_scope
        bitling_firmware_synth
        bitling_firmware_pet
        bitling_firmware_terminal
        bitling_firmware_radio
        bitling_firmware_motherboard
    )

    add_test(NAME workbench_m3
        COMMAND bitling_workbench_tests
            "${_bitling_scope_firmware}"
            "${_bitling_synth_firmware}"
            "${_bitling_pet_firmware}"
            "${_bitling_firmware_dir}/terminal.elf"
            "${_bitling_firmware_dir}/radio.elf"
            "${_bitling_firmware_dir}/motherboard.elf"
            "${PROJECT_BINARY_DIR}/workbench-m3-offscreen.png"
    )
    set_tests_properties(workbench_m3 PROPERTIES
        FAIL_REGULAR_EXPRESSION "Validation Error|VUID-|SYNC-HAZARD"
    )

    add_executable(bitling_workbench_input_tests "${_bitling_tests}/workbench_input.cpp")
    bitling_workbench_target(bitling_workbench_input_tests)
    target_compile_options(bitling_workbench_input_tests PRIVATE -UNDEBUG)
    target_link_libraries(bitling_workbench_input_tests PRIVATE bitling_workbench_input)
    add_test(NAME workbench_input
        COMMAND bitling_workbench_input_tests
            "${_bitling_uart_firmware}"
            "${_bitling_scope_firmware}"
            "${_bitling_synth_firmware}"
            "${_bitling_pet_firmware}"
            "${_bitling_firmware_dir}/terminal.elf"
            "${_bitling_firmware_dir}/radio.elf"
            "${_bitling_firmware_dir}/motherboard.elf"
    )
    add_dependencies(bitling_workbench_input_tests
        bitling_firmware_uart
        bitling_firmware_scope
        bitling_firmware_synth
        bitling_firmware_pet
        bitling_firmware_terminal
        bitling_firmware_radio
        bitling_firmware_motherboard
    )

    add_executable(bitling_workbench_toolbar_tests
        "${_bitling_tests}/workbench_toolbar.cpp")
    bitling_workbench_target(bitling_workbench_toolbar_tests)
    target_compile_options(bitling_workbench_toolbar_tests PRIVATE -UNDEBUG)
    target_link_libraries(bitling_workbench_toolbar_tests PRIVATE
        bitling_workbench_toolbar
        bitling_workbench_input
    )
    add_test(NAME workbench_toolbar
        COMMAND bitling_workbench_toolbar_tests
            "${_bitling_uart_firmware}"
            "${_bitling_scope_firmware}"
            "${_bitling_synth_firmware}"
            "${_bitling_pet_firmware}"
            "${_bitling_firmware_dir}/terminal.elf"
            "${_bitling_firmware_dir}/radio.elf"
            "${_bitling_firmware_dir}/motherboard.elf"
    )
    add_dependencies(bitling_workbench_toolbar_tests
        bitling_firmware_uart
        bitling_firmware_scope
        bitling_firmware_synth
        bitling_firmware_pet
        bitling_firmware_terminal
        bitling_firmware_radio
        bitling_firmware_motherboard
    )

    add_executable(bitling_workbench_runtime_tests "${_bitling_tests}/workbench_runtime.cpp")
    bitling_workbench_target(bitling_workbench_runtime_tests)
    target_compile_options(bitling_workbench_runtime_tests PRIVATE -UNDEBUG)
    target_link_libraries(bitling_workbench_runtime_tests PRIVATE bitling_workbench_session)
    add_test(NAME workbench_runtime
        COMMAND bitling_workbench_runtime_tests
            "${_bitling_uart_firmware}"
            "${_bitling_scope_firmware}"
            "${_bitling_synth_firmware}"
            "${_bitling_pet_firmware}"
    )
    add_dependencies(bitling_workbench_runtime_tests
        bitling_firmware_uart
        bitling_firmware_scope
        bitling_firmware_synth
        bitling_firmware_pet
    )

    add_executable(bitling_workbench_audio_tests "${PROJECT_SOURCE_DIR}/tests/audio.cpp")
    bitling_workbench_target(bitling_workbench_audio_tests)
    target_compile_options(bitling_workbench_audio_tests PRIVATE -UNDEBUG)
    target_link_libraries(bitling_workbench_audio_tests PRIVATE
        bitling_workbench_audio
        bitling_workbench_session
        wyrm::audio
    )
    add_test(NAME workbench_audio COMMAND bitling_workbench_audio_tests)
endif()
