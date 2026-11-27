cmake_minimum_required(VERSION 3.13)

# boards/onerom_fire.h, pico-sdk's board for One ROM's Fire boards.
set(PICO_BOARD onerom_fire)
set(PICO_BOARD_HEADER_DIRS "${CMAKE_CURRENT_LIST_DIR}/boards")

include(${PICO_SDK_PATH}/external/pico_sdk_import.cmake)

project(airfrog_onerom C CXX ASM)
pico_sdk_init()

set(components "${CMAKE_CURRENT_LIST_DIR}/../components")

# The settings block's offset, from the generated airfrog_recovery.h.
file(STRINGS "${components}/protocol/airfrog_recovery.h" settings_offset
    REGEX "^#define AF_RECOVERY_SETTINGS_OFFSET ")
string(REGEX REPLACE "^#define AF_RECOVERY_SETTINGS_OFFSET (0x[0-9A-Fa-f]+)u$" "\\1"
    settings_offset "${settings_offset}")
if(NOT settings_offset MATCHES "^0x[0-9A-Fa-f]+$")
    message(FATAL_ERROR "airfrog_recovery.h doesn't define AF_RECOVERY_SETTINGS_OFFSET")
endif()

# pico-sdk's linker script with .settings at the settings block's offset from
# the image's start. The link fails if the sections before it are longer.
function(settings_linker_script target sdk_script)
    file(READ "${PICO_SDK_PATH}/src/rp2_common/pico_crt0/rp2350/${sdk_script}" text)
    set(anchor "__embedded_block_end = .;")
    string(FIND "${text}" "${anchor}" at)
    if(at EQUAL -1)
        message(FATAL_ERROR "${sdk_script} doesn't contain ${anchor}")
    endif()
    string(REPLACE "${anchor}"
        "${anchor}\n        . = __logical_binary_start + ${settings_offset};\n        KEEP (*(.settings))"
        text "${text}")
    set(script "${CMAKE_CURRENT_BINARY_DIR}/${target}.ld")
    file(WRITE "${script}" "${text}")
    pico_set_linker_script(${target} "${script}")
endfunction()

add_executable(onerom-airfrog-recovery src/recovery.c src/oricp.c src/settings.c)
target_include_directories(onerom-airfrog-recovery PRIVATE
    src "${components}/recovery" "${components}/protocol")
# -fno-tree-loop-distribute-patterns keeps loops in the RAM functions from
# becoming calls to memset() and memcpy(), which are in flash.
target_compile_options(onerom-airfrog-recovery PRIVATE -Wall -Wextra -Werror
    -fno-tree-loop-distribute-patterns)
# pico-sdk's linker script places .time_critical sections in RAM.
target_compile_definitions(onerom-airfrog-recovery PRIVATE
    "ORICP_RAM=__attribute__((section(\".time_critical.oricp\")))")
target_link_libraries(onerom-airfrog-recovery pico_stdlib hardware_flash hardware_i2c)
settings_linker_script(onerom-airfrog-recovery memmap_default.ld)
pico_add_extra_outputs(onerom-airfrog-recovery)

add_executable(onerom-airfrog-serial-recovery src/serial.c src/usb_serial.c src/settings.c)
pico_set_binary_type(onerom-airfrog-serial-recovery no_flash)
pico_generate_pio_header(onerom-airfrog-serial-recovery "${CMAKE_CURRENT_LIST_DIR}/src/uart.pio")
target_include_directories(onerom-airfrog-serial-recovery PRIVATE src "${components}/protocol")
target_compile_options(onerom-airfrog-serial-recovery PRIVATE -Wall -Wextra -Werror)
target_link_libraries(onerom-airfrog-serial-recovery pico_stdlib pico_bootrom pico_unique_id hardware_pio
    tinyusb_device)
settings_linker_script(onerom-airfrog-serial-recovery memmap_no_flash.ld)
pico_add_extra_outputs(onerom-airfrog-serial-recovery)
