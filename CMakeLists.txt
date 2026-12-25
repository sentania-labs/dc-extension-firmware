# Generated Cmake Pico project file

cmake_minimum_required(VERSION 3.13)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Initialise pico_sdk from installed location
# (note this can come from environment, CMake cache etc)

# == DO NOT EDIT THE FOLLOWING LINES for the Raspberry Pi Pico VS Code Extension to work ==
if(WIN32)
    set(USERHOME $ENV{USERPROFILE})
else()
    set(USERHOME $ENV{HOME})
endif()
set(sdkVersion 2.0.0)
set(toolchainVersion 13_2_Rel1)
set(picotoolVersion 2.0.0)
set(picoVscode ${USERHOME}/.pico-sdk/cmake/pico-vscode.cmake)
if (EXISTS ${picoVscode})
    include(${picoVscode})
endif()
# ====================================================================================
set(PICO_BOARD pico CACHE STRING "Board type")

# The .uf2 is made by tools/mkupd.py (first stage + firmware), picotool is not needed
set(PICO_NO_PICOTOOL 1)
# The version of the stock firmware this one is based on. Every build adds a tag, the plain
# version is the stock firmware. CI: -DJETKVM_VERSION_SUFFIX=-dev<UTC yyyymmddHHMM>
set(JETKVM_VERSION 0.2.0)
set(JETKVM_VERSION_SUFFIX "-dev0" CACHE STRING "Added to the version, -dev<UTC yyyymmddHHMM>")
if (NOT JETKVM_VERSION_SUFFIX MATCHES "^-dev[0-9]+$")
    message(FATAL_ERROR "JETKVM_VERSION_SUFFIX is '${JETKVM_VERSION_SUFFIX}', not -dev<yyyymmddHHMM>")
endif()
# For the 16 byte field in the image: without the time if that does not fit
set(JETKVM_DESC_VERSION ${JETKVM_VERSION}-dev)
set(JETKVM_VERSION ${JETKVM_VERSION}${JETKVM_VERSION_SUFFIX})
string(LENGTH "${JETKVM_VERSION}" versionLength)
if (versionLength LESS 16)
    set(JETKVM_DESC_VERSION ${JETKVM_VERSION})
endif()

# Pull in Raspberry Pi Pico SDK (must be before project)
include(pico_sdk_import.cmake)

project(jetkvm-dc C CXX ASM)

# Initialise the Raspberry Pi Pico SDK
pico_sdk_init()

# Add executable. Default name is the project name.

add_executable(jetkvm-dc jetkvm-dc.c driver_ina219.c flash_store.c sampler.c stats.c uart_update.c update_image.c)

pico_set_program_name(jetkvm-dc "jetkvm-dc")
pico_set_program_version(jetkvm-dc "${JETKVM_VERSION}")

# The firmware runs behind the first stage, see update_image.h
pico_set_linker_script(jetkvm-dc ${CMAKE_CURRENT_LIST_DIR}/memmap_app.ld)

# The firmware has its own early resets that keep the power pin through an update,
# see pwr_keep_early_resets in jetkvm-dc.c. The first stage keeps those of the SDK.
target_compile_definitions(jetkvm-dc PRIVATE PICO_RUNTIME_SKIP_INIT_EARLY_RESETS=1)
target_compile_definitions(jetkvm-dc PRIVATE JETKVM_DESC_VERSION="${JETKVM_DESC_VERSION}")

# Modify the below lines to enable/disable output over UART/USB
pico_enable_stdio_uart(jetkvm-dc 0)
pico_enable_stdio_usb(jetkvm-dc 1)

# Add the standard library to the build
target_link_libraries(jetkvm-dc
        pico_stdlib)

# Add the standard include files to the build
target_include_directories(jetkvm-dc PRIVATE
  ${CMAKE_CURRENT_LIST_DIR}
)

# Add any user requested libraries
target_link_libraries(jetkvm-dc 
        hardware_watchdog
        hardware_i2c
        hardware_flash
        hardware_resets
        hardware_sync
        )

pico_add_extra_outputs(jetkvm-dc)

# First stage: finishes an interrupted install and starts the firmware
add_executable(jetkvm-dc-boot boot/stage1.c update_image.c)

target_include_directories(jetkvm-dc-boot PRIVATE
  ${CMAKE_CURRENT_LIST_DIR}
)

target_link_libraries(jetkvm-dc-boot
        pico_runtime
        pico_bootrom
        hardware_flash
        hardware_sync
        )

pico_add_extra_outputs(jetkvm-dc-boot)

# The code that rewrites the firmware must not be turned into library calls
set_source_files_properties(update_image.c PROPERTIES COMPILE_OPTIONS "-fno-tree-loop-distribute-patterns;-fno-jump-tables")

# jetkvm-dc-<version>.uf2 for a flash by hand, jetkvm-dc-<version>.upd for updates over the UART
find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_custom_target(jetkvm-dc-image ALL
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/tools/check_ramfuncs.py
            ${CMAKE_OBJDUMP} $<TARGET_FILE:jetkvm-dc> upd_apply
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/tools/check_image.py
            ${CMAKE_OBJDUMP} $<TARGET_FILE:jetkvm-dc>
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/tools/mkupd.py
            jetkvm-dc.bin jetkvm-dc-${JETKVM_VERSION}.upd
            --boot jetkvm-dc-boot.bin --uf2 jetkvm-dc-${JETKVM_VERSION}.uf2
    DEPENDS jetkvm-dc jetkvm-dc-boot
    VERBATIM)

#The default XOSC startup time is 1ms, which is too short for our XOSC
add_compile_definitions(
    PICO_XOSC_STARTUP_DELAY_MULTIPLIER=64
)