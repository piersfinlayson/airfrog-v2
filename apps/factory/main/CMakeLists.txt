idf_component_register(
    SRCS factory.c
    PRIV_REQUIRES
        bootloader_support
        esp_driver_gpio
        esp_partition
        esp_timer
        i2c
        pins
        recovery
)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra)
