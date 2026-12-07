cmake_minimum_required(VERSION 3.13)

set(PICO_SDK_PATH "/home/chris/pico-sdk" CACHE PATH "Path to the Pico SDK")

# Default to a bare RP2350B so GPIO 47 is probed too. Override on the command
# line for a real board, e.g. -DPICO_BOARD=pimoroni_pico_plus2_rp2350
# or -DPICO_BOARD=pico2 for an RP2350A part.
set(PICO_BOARD rp2350b_generic CACHE STRING "Board type")
set(PICO_BOARD_HEADER_DIRS ${CMAKE_CURRENT_LIST_DIR}/boards)

include(pico_sdk_import.cmake)

project(psram_cs_probe C CXX ASM)
set(CMAKE_C_STANDARD 11)

pico_sdk_init()

if(NOT PICO_RP2350)
    message(FATAL_ERROR "This program is RP2350-only (needs the QMI XIP_CS1n window).")
endif()

add_executable(psram_cs_probe psram_cs_probe.c)

target_link_libraries(psram_cs_probe
    pico_stdlib
    hardware_psram
    hardware_flash
    hardware_clocks
    hardware_xip_cache
)

target_compile_definitions(psram_cs_probe PRIVATE
    # Let the SDK runtime bring PSRAM up on its own at boot, so the report can
    # cross-check its answer against our per-pin scan.
    PICO_AUTO_DETECT_PSRAM=1

    # Crucial for a probe tool: by default the SDK refuses to test any CS pin
    # that the board header claims for something else (GPIO 0 is UART0 TX on
    # most boards, GPIO 19 is SPI0 TX on a Pico 2). We want all of them tried.
    PICO_AUTO_DETECT_PSRAM_CS_SKIP_DEFAULTS=0
)

# USB CDC only: probing GPIO 0 would wreck a UART console.
pico_enable_stdio_usb(psram_cs_probe 1)
pico_enable_stdio_uart(psram_cs_probe 0)

pico_add_extra_outputs(psram_cs_probe)
