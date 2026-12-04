cmake_minimum_required(VERSION 3.28)

# Every find_package(Python3), the SDK's too, takes the first python3 on PATH: the
# toolchain bundle's once its environment is set up. Under the SDK's older policies
# FindPython prefers the newest version, and by default macOS frameworks and Windows
# registry entries come before PATH.
set(Python3_FIND_STRATEGY LOCATION)
set(Python3_FIND_FRAMEWORK LAST)
set(Python3_FIND_REGISTRY LAST)

# Make sure every git submodule the build needs is checked out.
find_package(Git QUIET)
if(Git_FOUND AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/.git")
    # Check the status of git submodules first so a routine configure never hits the network.
    execute_process(
        COMMAND ${GIT_EXECUTABLE} submodule status --recursive
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        OUTPUT_VARIABLE _fw_submodules
        RESULT_VARIABLE _fw_git_status
        ERROR_QUIET
    )

    # A line starting with '-' is a submodule that has not been initialised
    if(NOT _fw_git_status EQUAL 0 OR _fw_submodules MATCHES "(^|\n)-")
        message(STATUS "Fetching missing git submodules")
        execute_process(
            COMMAND ${GIT_EXECUTABLE} submodule update --init --recursive --depth 1
            WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
            RESULT_VARIABLE _fw_git_status
        )

        # Error out here, not in the build step (on empty globs)
        if(NOT _fw_git_status EQUAL 0)
            message(FATAL_ERROR
                "git submodule update --init --recursive failed (${_fw_git_status}). "
                "Run it by hand in ${CMAKE_CURRENT_SOURCE_DIR} and re-run cmake.")
        endif()
    else()
        # '+' is a submodule checked out at another commit than this tree records
        # (e.g. after a pull that moved it), 'U' one with merge conflicts. Only
        # warn: it may just as well be work in progress inside the submodule, and
        # configure must not throw that away.
        string(REPLACE "\n" ";" _fw_lines "${_fw_submodules}")
        set(_fw_stale "")
        foreach(_fw_line IN LISTS _fw_lines)
            if(_fw_line MATCHES "^[+U][0-9a-f]+ ([^ ]+)")
                list(APPEND _fw_stale "${CMAKE_MATCH_1}")
            endif()
        endforeach()
        if(_fw_stale)
            list(JOIN _fw_stale ", " _fw_stale)
            message(WARNING
                "Submodules not at the commit this tree records: ${_fw_stale}. "
                "Unless that is intentional, run "
                "'git submodule update --init --recursive'.")
        endif()
    endif()
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
# No C++ modules here; clangd rejects the module-scan flags CMake adds for GCC
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

set(FW_TARGET "f2" CACHE STRING "Hardware target, a directory under targets/")
set(FIRMWARE_ORIGIN "Official" CACHE STRING "Firmware origin")

# version.c reports the target as a bare number, so f1 -> 1
if(NOT FW_TARGET MATCHES "^f([0-9]+)$")
    message(FATAL_ERROR "FW_TARGET '${FW_TARGET}' must follow the f<number> convention")
endif()
set(FIRMWARE_TARGET "${CMAKE_MATCH_1}")

# Initialise pico_sdk from installed location
# (note this can come from environment, CMake cache etc)

# The pinned tools are in toolchain.json; the version lines below copy it for the
# Raspberry Pi Pico VS Code extension. scripts/toolchain/toolchain.py keeps them in
# sync, and cmake/toolchain_check.cmake checks them on every configure.
# == DO NOT EDIT THE FOLLOWING LINES for the Raspberry Pi Pico VS Code Extension to work ==
if(WIN32)
    set(USERHOME $ENV{USERPROFILE})
else()
    set(USERHOME $ENV{HOME})
endif()
set(sdkVersion 2.3.1)
set(toolchainVersion 14_2_Rel1)
set(picotoolVersion 2.3.1)
set(picoVscode ${USERHOME}/.pico-sdk/cmake/pico-vscode.cmake)
if (EXISTS ${picoVscode})
    include(${picoVscode})
endif()
# ====================================================================================

# Define our board
set(PICO_BOARD_HEADER_DIRS ${CMAKE_CURRENT_LIST_DIR}/targets/ CACHE STRING "Board header directories" FORCE)
set(PICO_BOARD "board_mcu_2350" CACHE STRING "Board type" FORCE)
set(TINYUSB_OPT_OS OPT_OS_FREERTOS CACHE STRING "TinyUSB OS option")

# Pull in Raspberry Pi Pico SDK (must be before project)
include("${CMAKE_CURRENT_LIST_DIR}/cmake/toolchain_find.cmake")
include("lib/sdk/pico_sdk_import.cmake")

project(flipperone-mcu-firmware C CXX ASM)

# The same tree has to give the same bytes elsewhere: the image records __FILE__
# paths and the ELF records them again in its debug info. GCC checks the maps in
# reverse order, so the build directory goes last: it usually sits inside the
# source tree and has to win. Debuggers find the real files with
# `set substitute-path`; see docs/Debugging.md.
set(FW_PATH_MAPS "-ffile-prefix-map=${CMAKE_SOURCE_DIR}=/src")
# __FILE__ keeps the path CMake was given, the debug comp_dir is the real one.
file(REAL_PATH "${CMAKE_SOURCE_DIR}" _fw_real_src)
if(NOT "${_fw_real_src}" STREQUAL "${CMAKE_SOURCE_DIR}")
    list(APPEND FW_PATH_MAPS "-ffile-prefix-map=${_fw_real_src}=/src")
endif()
list(APPEND FW_PATH_MAPS "-ffile-prefix-map=${CMAKE_BINARY_DIR}=/build")
file(REAL_PATH "${CMAKE_BINARY_DIR}" _fw_real_build)
if(NOT "${_fw_real_build}" STREQUAL "${CMAKE_BINARY_DIR}")
    list(APPEND FW_PATH_MAPS "-ffile-prefix-map=${_fw_real_build}=/build")
endif()
if(PICO_SDK_PATH)
    list(APPEND FW_PATH_MAPS "-ffile-prefix-map=${PICO_SDK_PATH}=/sdk")
endif()
if(PICO_TOOLCHAIN_PATH)
    list(APPEND FW_PATH_MAPS "-ffile-prefix-map=${PICO_TOOLCHAIN_PATH}=/toolchain")
endif()
add_compile_options(${FW_PATH_MAPS})

# Initialise the Raspberry Pi Pico SDK
pico_sdk_init()

include("${CMAKE_CURRENT_LIST_DIR}/cmake/toolchain_check.cmake")

# build/current follows the preset configured or built last
set(FW_SOURCE_DIR "${CMAKE_SOURCE_DIR}")
set(FW_BUILD_DIR "${CMAKE_BINARY_DIR}")
include("${CMAKE_CURRENT_LIST_DIR}/cmake/build_link.cmake")
add_custom_target(build_link
    COMMAND ${CMAKE_COMMAND} -DFW_SOURCE_DIR=${FW_SOURCE_DIR} -DFW_BUILD_DIR=${FW_BUILD_DIR}
        -P "${CMAKE_CURRENT_LIST_DIR}/cmake/build_link.cmake"
    COMMENT "Linking build/current"
    VERBATIM)

# Enable warnings and treat as errors
add_compile_options(-fno-strict-aliasing)
add_compile_options(-Werror -Wall)

# FreeRTOS has some warnings that we need to disable for now
# TODO: disable these only for FreeRTOS files, not the whole project
add_compile_options(-Wno-unused-variable)
add_compile_options(-Wno-unused-but-set-variable)

# clay.c has some warnings also
add_compile_options(-Wno-unknown-pragmas)

# Debug builds: the Pico SDK sets -Og -g; NDEBUG keeps assert() out, FURI_DEBUG turns furi_assert on
add_compile_definitions($<$<CONFIG:Debug>:NDEBUG> $<$<CONFIG:Debug>:FURI_DEBUG>)

# The set of sources and include directories is described by the target, see
# targets/target_api.cmake for how a target inherits from another one.
include("${CMAKE_CURRENT_LIST_DIR}/targets/target_api.cmake")
fw_load(${FW_TARGET})
fw_resolve()

add_executable(${PROJECT_NAME}
    ${FW_SOURCES}
    # Nanopb Protocol Buffers runtime library. Listed by hand rather than through
    # the target descriptor because lib/nanopb is a submodule: a glob over one
    # that has not been fetched expands to nothing instead of failing.
    ${CMAKE_CURRENT_LIST_DIR}/lib/nanopb/pb_common.c
    ${CMAKE_CURRENT_LIST_DIR}/lib/nanopb/pb_encode.c
    ${CMAKE_CURRENT_LIST_DIR}/lib/nanopb/pb_decode.c
    # The OTP block signatures (furi_hal_otp.c)
    ${CMAKE_CURRENT_LIST_DIR}/lib/micro-ecc/uECC.c
)
target_include_directories(${PROJECT_NAME} PRIVATE ${CMAKE_CURRENT_LIST_DIR}/lib/micro-ecc)
# secp256r1 only, in plain C: its Thumb-2 assembly is not used
set_source_files_properties(${CMAKE_CURRENT_LIST_DIR}/lib/micro-ecc/uECC.c PROPERTIES COMPILE_DEFINITIONS
    "uECC_SUPPORTS_secp160r1=0;uECC_SUPPORTS_secp192r1=0;uECC_SUPPORTS_secp224r1=0;uECC_SUPPORTS_secp256k1=0;uECC_PLATFORM=uECC_arch_other")
set_source_files_properties(${CMAKE_CURRENT_LIST_DIR}/lib/micro-ecc/uECC.c PROPERTIES COMPILE_OPTIONS -Wno-maybe-uninitialized)
# Also for a build of only this target
add_dependencies(${PROJECT_NAME} build_link)

target_compile_definitions(${PROJECT_NAME} PRIVATE 
    PICO_DEFAULT_UART_TX_PIN=0
    PICO_DEFAULT_UART_RX_PIN=1
    PICO_DEFAULT_UART_BAUD_RATE=230400
    PARAM_ASSERTIONS_ENABLE_ALL=1
    USE_PRINTF
    USE_DBG_PRINTF
    PICO_USE_MALLOC_MUTEX=0
    # https://www.raspberrypi.com/documentation/pico-sdk/high_level.html 
    # Set PICO_FLASH_ASSUME_CORE1_SAFE=1 to explicitly say that core 1 is never using flash. 
    # TODO: When enabling multi-core, this needs to be disabled and the correct flash access mechanism implemented
    PICO_FLASH_ASSUME_CORE1_SAFE=1
    #PICO_USE_SW_SPIN_LOCKS=0
)
# TBYB: a new image boots only via a flash-update boot and commits by buying. The
# recovery image is this same build with the bit cleared after the link; see the
# recovery target below.
target_compile_definitions(${PROJECT_NAME} PRIVATE PICO_CRT0_IMAGE_TYPE_TBYB=1)
pico_add_linker_script_override_path(${PROJECT_NAME} "${CMAKE_CURRENT_LIST_DIR}/targets")
# Link-time heap symbols (__heap_start__, __heap_end__, __heap_size__).
# Must come after the SDK's --script= so that __heap_start/__heap_end and
# .stack_dummy (all defined in memmap_default.ld) are already resolved.
# Using LINKER:-T, preserves ordering against the SDK's -Wl,--script=.
fw_find_file(linker_symbols.ld LINKER_SYMBOLS_LD)
target_link_options(${PROJECT_NAME} PRIVATE "LINKER:-T,${LINKER_SYMBOLS_LD}")
set_target_properties(${PROJECT_NAME} PROPERTIES LINK_DEPENDS ${LINKER_SYMBOLS_LD})

# Route newlib's reentrant allocators (_malloc_r and friends) to the Furi heap.
# pico_malloc only wraps malloc/free/calloc/realloc. Newlib internal users
# (stdio buffering via __smakebuf_r, %f formatting via _dtoa_r, strdup, fopen,
# etc.) go through the _r variants, which otherwise fall back to _sbrk over
# the .heap section that overlaps the start of the Furi heap. memmgr.c already
# provides __wrap__malloc_r/__wrap__free_r/__wrap__calloc_r/__wrap__realloc_r.
target_link_options(${PROJECT_NAME} PRIVATE
    "LINKER:--wrap=_malloc_r"
    "LINKER:--wrap=_free_r"
    "LINKER:--wrap=_calloc_r"
    "LINKER:--wrap=_realloc_r"
)

pico_set_program_name(${PROJECT_NAME} "${PROJECT_NAME}")

# Version: git tag on HEAD wins, FW_IMAGE_* is the dev fallback; packs the
# picobin version word (see cmake/fw_version.cmake).
include("${CMAKE_CURRENT_LIST_DIR}/cmake/fw_version.cmake")

# Build metadata for version.c (commit, branch, dirty flag...) as a
# build-time generated version.inc.h, not the configure-time corelibs
include("${CMAKE_CURRENT_LIST_DIR}/scripts/cmake/version.cmake")

# Modify the below lines to enable/disable output over UART/USB
pico_enable_stdio_uart(${PROJECT_NAME} 0)
pico_enable_stdio_usb(${PROJECT_NAME} 0)

# Add the standard include files to the build
target_include_directories(${PROJECT_NAME} PRIVATE
    ${FW_INCLUDES}
    ${CMAKE_CURRENT_LIST_DIR}/lib/nanopb
    ${CMAKE_BINARY_DIR}/generated/proto
)

add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/lib/uart_pio)
add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/lib/corelibs/lib)
add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/lib/drivers/ws2812)
add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/lib/drivers/pio_get_frame)
add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/lib/drivers/i2c_master_pio)
add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/lib/freertos)
add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/lib/pico-kvstore)
add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/lib/rtt)
add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/assets)
add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/lib/cli)
add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/lib/containers)

# Add the standard library to the build
# TODO: add to targets system
target_link_libraries(${PROJECT_NAME}
    cmsis_core
    pico_stdlib
    hardware_pwm
    hardware_spi
    hardware_i2c
    hardware_adc
    hardware_dma
    hardware_uart
    hardware_watchdog
    hardware_clocks
    pico_unique_id
    pico_sha256
    uart_pio
    tinyusb_device
    cli
    containers
    ws2812
    pio_get_frame
    pio_i2c
    freertos
    assets
    mlib
    kvstore
    kvstore_logkvs
    blockdevice_flash
    rtt
)

pico_add_extra_outputs(${PROJECT_NAME})

# The I2C slave ISR runs above FURI_CRITICAL, also during flash erase/program:
# its whole path must be in RAM. Checked on every link, see the script header.
find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/scripts/isr_ram_check.py --quiet
            --nm ${CMAKE_NM} --objdump ${CMAKE_OBJDUMP} $<TARGET_FILE:${PROJECT_NAME}>
    COMMENT "Checking that the I2C ISR path is RAM-only"
    VERBATIM)

# Build partition table .bin and .u2f
pico_init_picotool()
if(picotool_FOUND)
    add_custom_target(partition_table ALL
        COMMAND picotool partition create ${CMAKE_CURRENT_LIST_DIR}/targets/partition_table.json ${CMAKE_CURRENT_BINARY_DIR}/partition_table.bin
        COMMAND picotool partition create ${CMAKE_CURRENT_LIST_DIR}/targets/partition_table.json ${CMAKE_CURRENT_BINARY_DIR}/partition_table.uf2
        BYPRODUCTS ${CMAKE_CURRENT_BINARY_DIR}/partition_table.bin
        BYPRODUCTS ${CMAKE_CURRENT_BINARY_DIR}/partition_table.uf2
        COMMENT "Building partition table"
    )
    add_dependencies(${PROJECT_NAME} partition_table)

    # The recovery image has to boot on a plain reset, so it goes out with the TBYB
    # bit of the image type cleared: same bytes otherwise, no second build of the
    # tree. It combines the partition table and the firmware into one UF2.
    add_custom_target(recovery ALL
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/scripts/mcu_recovery_image.py
            ${CMAKE_CURRENT_BINARY_DIR}/${PROJECT_NAME}.uf2
            ${CMAKE_CURRENT_BINARY_DIR}/${PROJECT_NAME}-recovery.uf2
        COMMAND picotool uf2 combine
            ${CMAKE_CURRENT_BINARY_DIR}/partition_table.uf2
            ${CMAKE_CURRENT_BINARY_DIR}/${PROJECT_NAME}-recovery.uf2
            ${CMAKE_CURRENT_BINARY_DIR}/recovery.uf2
            --partition 0
        BYPRODUCTS
            ${CMAKE_CURRENT_BINARY_DIR}/${PROJECT_NAME}-recovery.uf2
            ${CMAKE_CURRENT_BINARY_DIR}/recovery.uf2
        COMMENT "Building recovery image"
        VERBATIM
    )
    add_dependencies(recovery ${PROJECT_NAME} partition_table)
else()
    message(WARNING "picotool not found, partition table and recovery image will not be built")
endif()
# The binary name is the same for every board, so say which one this is. A custom
# target produces no output, so it is always out of date and reports on every
# build, not only when the firmware actually relinks.
add_custom_target(firmware_target ALL
    COMMAND ${CMAKE_COMMAND} -E echo "Compiled firmware for target '${FW_TARGET}'"
    COMMENT "Firmware target"
    VERBATIM)
add_dependencies(firmware_target ${PROJECT_NAME})
