find_package(nlohmann_json 3.2.0 REQUIRED)
find_package(PNG REQUIRED)
find_package(Threads REQUIRED)

add_library(bitling_daemon_client client.cpp)
target_include_directories(bitling_daemon_client PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(bitling_daemon_client PUBLIC nlohmann_json::nlohmann_json)
target_compile_options(bitling_daemon_client PRIVATE -Wall -Wextra -Wpedantic)

add_library(bitling_daemon_runtime
    frame.cpp
    host_socket.cpp
    layout_json.cpp
    peer.cpp
    rsp.cpp
    rsp_listener.cpp
    server.cpp
    workspace.cpp
)
target_include_directories(bitling_daemon_runtime
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../sim"
)
target_link_libraries(bitling_daemon_runtime
    PUBLIC bitling_sim bitling_daemon_client nlohmann_json::nlohmann_json PNG::PNG
    PRIVATE Threads::Threads
)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_libraries(bitling_daemon_runtime PRIVATE util)
endif()
target_compile_options(bitling_daemon_runtime PRIVATE -Wall -Wextra -Wpedantic)

add_executable(bitlingd main.cpp)
target_link_libraries(bitlingd PRIVATE bitling_daemon_runtime)
target_compile_options(bitlingd PRIVATE -Wall -Wextra -Wpedantic)
target_compile_definitions(bitlingd PRIVATE
    BITLING_FIRMWARE_DIR="${PROJECT_BINARY_DIR}/firmware")
foreach(firmware_target IN ITEMS
        bitling_firmware_uart bitling_firmware_scope
        bitling_firmware_synth bitling_firmware_pet
        bitling_firmware_motherboard bitling_firmware_terminal
        bitling_firmware_radio)
    if(TARGET ${firmware_target})
        add_dependencies(bitlingd ${firmware_target})
    endif()
endforeach()

add_executable(bitlingctl ctl.cpp)
target_link_libraries(bitlingctl PRIVATE bitling_daemon_client)
target_compile_options(bitlingctl PRIVATE -Wall -Wextra -Wpedantic)

if(BUILD_TESTING)
    add_executable(bitling_client_timeout_tests
        "${CMAKE_CURRENT_SOURCE_DIR}/../../tests/client_timeout.cpp")
    target_link_libraries(bitling_client_timeout_tests PRIVATE
        bitling_daemon_client Threads::Threads)
    target_compile_options(bitling_client_timeout_tests PRIVATE
        -Wall -Wextra -Wpedantic)
    add_test(NAME daemon_client_timeout COMMAND bitling_client_timeout_tests)
    set_tests_properties(daemon_client_timeout PROPERTIES TIMEOUT 15)

    add_executable(bitling_daemon_tests "${CMAKE_CURRENT_SOURCE_DIR}/../../tests/daemon.cpp")
    target_link_libraries(bitling_daemon_tests PRIVATE
        bitling_daemon_client Threads::Threads)
    target_compile_options(bitling_daemon_tests PRIVATE -Wall -Wextra -Wpedantic)
    add_dependencies(bitling_daemon_tests bitlingd bitlingctl)
    if(TARGET bitling_firmware_pingpong)
        add_dependencies(bitling_daemon_tests bitling_firmware_pingpong)
    add_test(NAME daemon_test5
            COMMAND bitling_daemon_tests
                "$<TARGET_FILE:bitlingd>"
                "$<TARGET_FILE:bitlingctl>"
                "${PROJECT_BINARY_DIR}/firmware/pingpong.elf")
    else()
        add_test(NAME daemon_ipc
            COMMAND bitling_daemon_tests
                "$<TARGET_FILE:bitlingd>"
                "$<TARGET_FILE:bitlingctl>")
    endif()

    add_executable(bitling_daemon_m3_tests
        "${CMAKE_CURRENT_SOURCE_DIR}/../../tests/daemon_m3.cpp")
    target_link_libraries(bitling_daemon_m3_tests PRIVATE
        bitling_daemon_client Threads::Threads)
    target_compile_options(bitling_daemon_m3_tests PRIVATE
        -Wall -Wextra -Wpedantic)
    add_dependencies(bitling_daemon_m3_tests bitlingd bitlingctl)
    if(TARGET bitling_firmware_pingpong)
        add_dependencies(bitling_daemon_m3_tests bitling_firmware_pingpong)
        add_test(NAME daemon_m3
            COMMAND bitling_daemon_m3_tests
                "$<TARGET_FILE:bitlingd>"
                "$<TARGET_FILE:bitlingctl>"
                "${PROJECT_BINARY_DIR}/firmware/pingpong.elf")
        set_tests_properties(daemon_m3 PROPERTIES TIMEOUT 60)
    endif()

    add_executable(bitling_rsp_tests "${CMAKE_CURRENT_SOURCE_DIR}/../../tests/rsp.cpp")
    target_link_libraries(bitling_rsp_tests PRIVATE bitling_daemon_runtime)
    target_compile_options(bitling_rsp_tests PRIVATE -Wall -Wextra -Wpedantic -UNDEBUG)
    add_test(NAME rsp COMMAND bitling_rsp_tests)

    add_executable(bitling_host_socket_tests
        "${CMAKE_CURRENT_SOURCE_DIR}/../../tests/host_socket.cpp")
    target_link_libraries(bitling_host_socket_tests PRIVATE bitling_daemon_runtime)
    target_compile_options(bitling_host_socket_tests PRIVATE
        -Wall -Wextra -Wpedantic -UNDEBUG)
    add_test(NAME host_socket COMMAND bitling_host_socket_tests)

    add_executable(bitling_peer_tests
        "${CMAKE_CURRENT_SOURCE_DIR}/../../tests/peer.cpp")
    target_link_libraries(bitling_peer_tests PRIVATE bitling_daemon_runtime)
    target_compile_options(bitling_peer_tests PRIVATE
        -Wall -Wextra -Wpedantic -UNDEBUG)
    add_test(NAME peer COMMAND bitling_peer_tests)
endif()
