# components/recovery's hook logic, compiled into the bootloader. The
# bootloader doesn't build the app's components.
set(recovery "${CMAKE_CURRENT_LIST_DIR}/../../../../components/recovery")
set(pins "${CMAKE_CURRENT_LIST_DIR}/../../../../components/pins")
# recovery.h's constants from airfrog_awp.h.
set(protocol "${CMAKE_CURRENT_LIST_DIR}/../../../../components/protocol")
idf_component_register(
    SRCS hook.c "${recovery}/pattern.c"
    INCLUDE_DIRS "${recovery}" "${pins}" "${protocol}"
    REQUIRES bootloader_support esp_hal_wdt esp_hal_gpio esp_hw_support esp_rom log spi_flash)

# pins.h's model, from components/pins/model.cmake.
target_compile_definitions(${COMPONENT_LIB} PRIVATE "AF_MODEL_${AF_MODEL_CONSTANT}")

# The bootloader's hooks are weak, so the linker leaves this library out
# unless a symbol in it is referenced.
target_link_libraries(${COMPONENT_LIB} INTERFACE "-u bootloader_after_init")
