idf_component_register(
    SRCS factory.c image_commit.c
    PRIV_REQUIRES
        bootloader_support
        esp_app_format
        esp_driver_gpio
        esp_partition
        esp_timer
        i2c
        pins
        protocol
        recovery
)
include("${CMAKE_CURRENT_LIST_DIR}/../../../components/commit/header.cmake")
af_commit_header(${COMPONENT_LIB})
target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra)

# image_commit.c's af_image_commit isn't referenced, so the linker would leave
# it out of the image.
target_link_libraries(${COMPONENT_LIB} INTERFACE "-u af_image_commit")
