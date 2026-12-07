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
    src/cd_cdb.c
    src/cd_toc.c
    src/cd_sense.c
    src/cd_crc32.c
    src/cd_read.c
)

# ---- M0: PSRAM fill / verify / throughput -------------------------------
add_executable(psram_test
    src/main.c
    src/board_init.c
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
pico_add_extra_outputs(psram_test)

# ---- M1: USB host enumeration -------------------------------------------
add_executable(usb_enum
    src/usb_enum.c
    src/board_init.c
    src/cd_msf.c   # pure: turns a block count into mm:ss for the capacity line
)

# src/ also holds tusb_config.h, which TinyUSB includes by name.
target_include_directories(usb_enum PRIVATE src)

target_link_libraries(usb_enum
    pico_stdlib
    tinyusb_host
    hardware_psram
    hardware_clocks
)

target_compile_options(usb_enum PRIVATE -Wall -Wextra)
pico_add_extra_outputs(usb_enum)

# ---- M2: disc detection and table of contents ---------------------------
add_executable(toc_read
    src/toc_read.c
    src/board_init.c
    src/cd_cdb.c    # pure: CDB builders
    src/cd_toc.c    # pure: READ TOC response parser
    src/cd_sense.c  # pure: sense data -> media status
    src/cd_msf.c    # pure: sector counts -> mm:ss
)

# src/ also holds tusb_config.h, which TinyUSB includes by name.
target_include_directories(toc_read PRIVATE src)

target_link_libraries(toc_read
    pico_stdlib
    tinyusb_host
    hardware_psram
    hardware_clocks
)

target_compile_options(toc_read PRIVATE -Wall -Wextra)
pico_add_extra_outputs(toc_read)

# ---- M3: sector reading -------------------------------------------------
# disc.c holds the SCSI runner and disc state machine verified in M2, so M3
# and later milestones build on it rather than on a copy.
add_executable(sector_read
    src/sector_read.c
    src/disc.c
    src/board_init.c
    src/cd_ring.c
    ${CD_PURE_SOURCES}
)

# src/ also holds tusb_config.h, which TinyUSB includes by name.
target_include_directories(sector_read PRIVATE src)

target_link_libraries(sector_read
    pico_stdlib
    tinyusb_host
    hardware_psram
    hardware_clocks
    hardware_xip_cache
)

target_compile_options(sector_read PRIVATE -Wall -Wextra)
pico_add_extra_outputs(sector_read)

# ---- stdio: UART0 to the debug probe for every target -------------------
# No USB serial anywhere: the native USB port is the host port
# (docs/project_proposal.md section 9).
foreach(TGT psram_test usb_enum toc_read sector_read)
    pico_enable_stdio_uart(${TGT} 1)
    pico_enable_stdio_usb(${TGT} 0)
endforeach()
