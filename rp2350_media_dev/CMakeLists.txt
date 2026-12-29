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

# ---- TinyUSB host port: run bulk on EPX ---------------------------------
# The SDK's host port puts every non-control endpoint on an "interrupt"
# endpoint slot, which is single buffered and started once per USB frame.
# That caps bulk at one 64-byte packet per 1 ms frame -- 64 kB/s, measured at
# 54.6 kB/s on hardware, against the 176.4 kB/s a CD needs for real-time
# playback. external/tinyusb_epx holds patched copies of the two port files
# that put bulk on the EPX hardware instead, which is double buffered and
# runs packets back to back. The Pico SDK itself is left untouched.
#
# Turn this off for a baseline measurement against the stock port:
#   cmake -DMEDIA_TINYUSB_EPX_BULK=OFF ..
option(MEDIA_TINYUSB_EPX_BULK "Build the patched host port that runs bulk on EPX" ON)

if(NOT PICO_TINYUSB_PATH)
    set(PICO_TINYUSB_PATH ${PICO_SDK_PATH}/lib/tinyusb)
endif()
set(MEDIA_TUSB_PORT_DIR ${PICO_TINYUSB_PATH}/src/portable/raspberrypi/rp2040)
set(MEDIA_TUSB_EPX_DIR ${CMAKE_CURRENT_LIST_DIR}/external/tinyusb_epx)

if(MEDIA_TINYUSB_EPX_BULK)
    if(NOT TARGET tinyusb_host_base)
        message(FATAL_ERROR "tinyusb_host_base is not defined; cannot swap the host port.")
    endif()

    # Fail the configure step rather than quietly build a stale patch if an
    # SDK update moves the files this copy was taken from.
    file(STRINGS ${MEDIA_TUSB_EPX_DIR}/UPSTREAM-md5.txt MEDIA_TUSB_MD5_LINES)
    foreach(LINE IN LISTS MEDIA_TUSB_MD5_LINES)
        string(REGEX MATCH "^[0-9a-f]+" MEDIA_TUSB_MD5_WANT "${LINE}")
        string(REGEX REPLACE "^[0-9a-f]+ +" "" MEDIA_TUSB_MD5_FILE "${LINE}")
        file(MD5 ${MEDIA_TUSB_PORT_DIR}/${MEDIA_TUSB_MD5_FILE} MEDIA_TUSB_MD5_GOT)
        if(NOT MEDIA_TUSB_MD5_GOT STREQUAL MEDIA_TUSB_MD5_WANT)
            message(FATAL_ERROR
                "${MEDIA_TUSB_MD5_FILE} in the Pico SDK has changed: "
                "${MEDIA_TUSB_MD5_GOT}, expected ${MEDIA_TUSB_MD5_WANT}. "
                "external/tinyusb_epx was patched from the older copy. "
                "Re-vendor it (see external/tinyusb_epx/README.md), or "
                "configure with -DMEDIA_TINYUSB_EPX_BULK=OFF.")
        endif()
    endforeach()

    # tinyusb_host_base is an INTERFACE library, so its source list can be
    # rewritten in place: drop the SDK's two port files, add ours.
    get_target_property(MEDIA_TUH_SOURCES tinyusb_host_base INTERFACE_SOURCES)
    set(MEDIA_TUH_KEPT "")
    set(MEDIA_TUH_DROPPED 0)
    foreach(SRC IN LISTS MEDIA_TUH_SOURCES)
        if(SRC MATCHES "/(hcd_rp2040|rp2040_usb)\\.c$")
            math(EXPR MEDIA_TUH_DROPPED "${MEDIA_TUH_DROPPED} + 1")
        else()
            list(APPEND MEDIA_TUH_KEPT ${SRC})
        endif()
    endforeach()
    if(NOT MEDIA_TUH_DROPPED EQUAL 2)
        message(FATAL_ERROR
            "expected to replace 2 host port sources, matched ${MEDIA_TUH_DROPPED}")
    endif()
    list(APPEND MEDIA_TUH_KEPT
        ${MEDIA_TUSB_EPX_DIR}/hcd_rp2040_epx.c
        ${MEDIA_TUSB_EPX_DIR}/rp2040_usb_epx.c
    )
    set_target_properties(tinyusb_host_base PROPERTIES
        INTERFACE_SOURCES "${MEDIA_TUH_KEPT}")

    # The vendored files include "rp2040_usb.h" by name, which used to
    # resolve relative to their own directory in the SDK.
    target_include_directories(tinyusb_host_base INTERFACE
        ${MEDIA_TUSB_PORT_DIR}
        ${MEDIA_TUSB_EPX_DIR}
    )

    # The same suppressions the SDK applies to its own copy of rp2040_usb.c.
    if(PICO_C_COMPILER_IS_GNU)
        set_source_files_properties(${MEDIA_TUSB_EPX_DIR}/rp2040_usb_epx.c
            PROPERTIES COMPILE_FLAGS "-Wno-stringop-overflow -Wno-array-bounds")
    endif()

    # Lets firmware print hcd_rp2040_epx_conflicts without breaking the
    # -DMEDIA_TINYUSB_EPX_BULK=OFF build, where that symbol does not exist.
    target_compile_definitions(tinyusb_host_base INTERFACE MEDIA_TINYUSB_EPX_BULK=1)

    message(STATUS "TinyUSB host port: patched copy in external/tinyusb_epx (bulk on EPX)")
else()
    message(STATUS "TinyUSB host port: stock SDK copy (bulk capped at 64 kB/s)")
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
    src/cd_tone.c
    src/cd_player.c
    src/font5x7.c
    src/ssd1306_fb.c
    src/ui.c
    src/sh1122_fb.c
    src/panel.c
    src/buttons.c
    src/cd_seek.c
    src/cd_c2.c
    src/cd_text.c
    src/i2c_dev.c
)

# ---- M0: PSRAM fill / verify / throughput -------------------------------
# ---- Accept ATAPI optical drives ----------------------------------------
# TinyUSB's msch_open() claims an interface only at subclass 0x06 (SCSI
# transparent). Many USB optical drives declare 0x02 (SFF-8020i / MMC) and
# are otherwise identical -- one of the two drives on this desk does. Rather
# than vendor msc_host.c for one predicate, rename its msch_open() and let
# src/msc_atapi.c stand in front of it: usbh.c's class driver table is the
# only reference, and usbh.c is compiled without this define.
get_target_property(MEDIA_TUH_ALL tinyusb_host_base INTERFACE_SOURCES)
set(MEDIA_TUH_MSC "")
foreach(SRC IN LISTS MEDIA_TUH_ALL)
    if(SRC MATCHES "/msc_host\\.c$")
        list(APPEND MEDIA_TUH_MSC ${SRC})
    endif()
endforeach()
list(LENGTH MEDIA_TUH_MSC MEDIA_TUH_MSC_COUNT)
if(NOT MEDIA_TUH_MSC_COUNT EQUAL 1)
    message(FATAL_ERROR
        "expected exactly 1 msc_host.c in tinyusb_host_base, found "
        "${MEDIA_TUH_MSC_COUNT}. src/msc_atapi.c would define a second "
        "msch_open() and the link would fail; see that file's header.")
endif()
set_source_files_properties(${MEDIA_TUH_MSC} PROPERTIES
    COMPILE_DEFINITIONS "msch_open=msch_open_scsi_only")
message(STATUS "TinyUSB MSC host: ATAPI subclasses adapted via src/msc_atapi.c")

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
    src/msc_atapi.c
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
    src/msc_atapi.c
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
    src/msc_atapi.c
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

# ---- M4: I2S output ------------------------------------------------------
# Core 0 runs the console, core 1 owns the PIO, the DMA and DMA_IRQ_1.
add_executable(i2s_test
    src/i2s_test.c
    src/board_init.c
    src/cd_ring.c
    src/i2s.c
    ${CD_PURE_SOURCES}
)

# Generates i2s.pio.h, which src/i2s.c includes.
pico_generate_pio_header(i2s_test ${CMAKE_CURRENT_LIST_DIR}/src/i2s.pio)

target_include_directories(i2s_test PRIVATE src)

target_link_libraries(i2s_test
    pico_stdlib
    pico_multicore
    hardware_pio
    hardware_dma
    hardware_psram
    hardware_clocks
    hardware_xip_cache
)

target_compile_options(i2s_test PRIVATE -Wall -Wextra)
pico_add_extra_outputs(i2s_test)

# ---- M5: playback --------------------------------------------------------
# The first target that runs both halves at once: core 0 reads the drive and
# fills the ring, core 1 drains it through I2S.
add_executable(play
    src/play.c
    src/disc.c
    src/msc_atapi.c
    src/ssd1306.c
    src/i2c_bus.c
    src/sh1122.c
    src/board_init.c
    src/cd_ring.c
    src/i2s.c
    ${CD_PURE_SOURCES}
)

pico_generate_pio_header(play ${CMAKE_CURRENT_LIST_DIR}/src/i2s.pio)

# src/ also holds tusb_config.h, which TinyUSB includes by name.
target_include_directories(play PRIVATE src)

target_link_libraries(play
    pico_stdlib
    pico_multicore
    tinyusb_host
    hardware_i2c
    hardware_spi
    hardware_pio
    hardware_dma
    hardware_psram
    hardware_clocks
    hardware_xip_cache
)

target_compile_options(play PRIVATE -Wall -Wextra)
pico_add_extra_outputs(play)

# ---- stdio: UART0 to the debug probe for every target -------------------
# No USB serial anywhere: the native USB port is the host port
# (docs/project_proposal.md section 9).
foreach(TGT psram_test usb_enum toc_read sector_read i2s_test play)
    pico_enable_stdio_uart(${TGT} 1)
    pico_enable_stdio_usb(${TGT} 0)
endforeach()
