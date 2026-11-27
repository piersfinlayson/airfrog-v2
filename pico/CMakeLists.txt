cmake_minimum_required(VERSION 3.13)

include(${PICO_SDK_PATH}/external/pico_sdk_import.cmake)

project(airfrog_pico C CXX ASM)
pico_sdk_init()

set(onerom "${CMAKE_CURRENT_LIST_DIR}/../onerom/src")
set(components "${CMAKE_CURRENT_LIST_DIR}/../components")

# One ROM's serial firmware with a Pico's pins and USB identity. It runs from
# RAM, as One ROM's does.
add_executable(pico-airfrog-serial-adapter
    ${onerom}/serial.c ${onerom}/usb_serial.c src/settings.c)
pico_set_binary_type(pico-airfrog-serial-adapter copy_to_ram)
pico_generate_pio_header(pico-airfrog-serial-adapter "${onerom}/uart.pio")
target_include_directories(pico-airfrog-serial-adapter PRIVATE
    "${onerom}" "${components}/protocol")
target_compile_options(pico-airfrog-serial-adapter PRIVATE -Wall -Wextra -Werror)
target_compile_definitions(pico-airfrog-serial-adapter PRIVATE
    USB_PRODUCT=AF_RECOVERY_PICO_USB_PRODUCT)
target_link_libraries(pico-airfrog-serial-adapter pico_stdlib pico_bootrom pico_unique_id hardware_pio
    tinyusb_device)
pico_enable_stdio_uart(pico-airfrog-serial-adapter 0)
pico_enable_stdio_usb(pico-airfrog-serial-adapter 0)
pico_add_extra_outputs(pico-airfrog-serial-adapter)
