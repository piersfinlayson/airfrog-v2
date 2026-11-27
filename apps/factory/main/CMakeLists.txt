idf_component_register(
    SRCS factory.c
    PRIV_REQUIRES
        bootloader_support
        esp_partition
        i2c
        recovery
)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra)
