cmake_minimum_required(VERSION 3.13)

set(PICO_SDK_PATH "/home/chris/pico-sdk" CACHE PATH "Path to the Pico SDK")

# boards/rp2350_media_dev.h carries every pin assignment, the RP2350B variant
# selection, and PICO_PSRAM_SIZE_BYTES. The PSRAM linker region is generated
# from that CMake variable, which is what makes __uninitialized_psram work.
set(PICO_BOARD rp2350_media_dev CACHE STRING "Board type")
set(PICO_BOARD_HEADER_DIRS ${CMAKE_CURRENT_LIST_DIR}/boards)

include(pico_sdk_import.cmake)

project(rp2350_media_dev C CXX ASM)
set(CMAKE_C_STANDARD 11)

pico_sdk_init()

if(NOT PICO_RP2350)
    message(FATAL_ERROR "RP2350 only: this project needs the QMI CS1 PSRAM window.")
endif()

# Pure logic, no SDK dependencies. Also compiled by tests/ with plain gcc.
set(CD_PURE_SOURCES
    src/cd_ring_math.c
    src/cd_audio.c
    src/cd_msf.c
)

add_executable(psram_test
    src/main.c
    src/cd_ring.c
    ${CD_PURE_SOURCES}
)

target_include_directories(psram_test PRIVATE src)

target_link_libraries(psram_test
    pico_stdlib
    hardware_psram
    hardware_clocks
    hardware_xip_cache
)

target_compile_options(psram_test PRIVATE -Wall -Wextra)

# Console on UART0 to the debug probe. No USB serial: the native USB port is
# reserved for host mode (docs/project_proposal.md section 9).
pico_enable_stdio_uart(psram_test 1)
pico_enable_stdio_usb(psram_test 0)

pico_add_extra_outputs(psram_test)
