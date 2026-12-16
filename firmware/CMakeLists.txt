find_program(BITLING_CLANG clang REQUIRED)
find_program(BITLING_MOLD mold REQUIRED)

set(_bitling_guest_flags
    --target=riscv32-unknown-elf
    -mabi=ilp32
    -std=c11
    -ffreestanding
    -fno-builtin
    -fno-stack-protector
    -fno-pic
    -fno-asynchronous-unwind-tables
    -fno-unwind-tables
    -msmall-data-limit=0
    -O2
    -Wall
    -Wextra
    -Wpedantic
    "-I${CMAKE_CURRENT_SOURCE_DIR}/sdk"
)

function(add_bitling_firmware name)
    set(guest_arch rv32i)
    if(ARGC GREATER 1)
        set(guest_arch "${ARGV1}")
    endif()
    set(extra_dependencies)
    if(ARGC GREATER 2)
        set(extra_dependencies "${ARGV2}")
    endif()

    set(source "${CMAKE_CURRENT_SOURCE_DIR}/boards/${name}/main.c")
    set(output "${CMAKE_CURRENT_BINARY_DIR}/${name}.elf")
    set(object_dir "${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/${name}.dir")
    set(main_object "${object_dir}/main.o")
    set(start_object "${object_dir}/crt0.o")

    add_custom_command(
        OUTPUT "${output}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${object_dir}"
        COMMAND "${BITLING_CLANG}" ${_bitling_guest_flags}
                "-march=${guest_arch}"
                -c "${source}" -o "${main_object}"
        COMMAND "${BITLING_CLANG}" --target=riscv32-unknown-elf
                "-march=${guest_arch}" -mabi=ilp32 -c
                "${CMAKE_CURRENT_SOURCE_DIR}/sdk/crt0.S" -o "${start_object}"
        COMMAND "${BITLING_MOLD}" -m elf32lriscv -static
                --entry=_start --image-base=0x00000000
                --section-start=.data=0x20000000
                -z norelro --no-eh-frame-hdr --no-undefined
                "${start_object}" "${main_object}" -o "${output}"
        DEPENDS
            "${source}"
            "${CMAKE_CURRENT_SOURCE_DIR}/sdk/bitling_mmio.h"
            "${CMAKE_CURRENT_SOURCE_DIR}/sdk/crt0.S"
            ${extra_dependencies}
        VERBATIM
        COMMENT "Building ${guest_arch} ${name} firmware"
    )

    add_custom_target(bitling_firmware_${name} DEPENDS "${output}")
endfunction()

add_bitling_firmware(blink)
add_bitling_firmware(uart)
add_bitling_firmware(scope)
add_bitling_firmware(pingpong)
add_bitling_firmware(synth rv32imf)
add_bitling_firmware(pet)
add_bitling_firmware(motherboard rv32ima_zicsr
    "${CMAKE_CURRENT_SOURCE_DIR}/sdk/bitling_system.h")
add_bitling_firmware(terminal rv32imf
    "${CMAKE_CURRENT_SOURCE_DIR}/sdk/bitling_system.h")
add_bitling_firmware(radio rv32imf
    "${CMAKE_CURRENT_SOURCE_DIR}/sdk/bitling_system.h")
add_bitling_firmware(bus_test rv32i
    "${CMAKE_CURRENT_SOURCE_DIR}/sdk/bitling_bus.h")
add_bitling_firmware(i2c_test rv32i
    "${CMAKE_CURRENT_SOURCE_DIR}/sdk/bitling_bus.h")

add_custom_target(firmware ALL
    DEPENDS
        bitling_firmware_blink
        bitling_firmware_uart
        bitling_firmware_scope
        bitling_firmware_pingpong
        bitling_firmware_synth
        bitling_firmware_pet
        bitling_firmware_motherboard
        bitling_firmware_terminal
        bitling_firmware_radio
        bitling_firmware_bus_test
        bitling_firmware_i2c_test
)
