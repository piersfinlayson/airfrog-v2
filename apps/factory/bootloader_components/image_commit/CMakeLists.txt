# The commit the bootloader is built from, in its image.
idf_component_register(
    SRCS image_commit.c
    # airfrog_image.h
    PRIV_INCLUDE_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../../../components/protocol"
    PRIV_REQUIRES bootloader_support esp_bootloader_format)
include("${CMAKE_CURRENT_LIST_DIR}/../../../../components/commit/header.cmake")
af_commit_header(${COMPONENT_LIB})
target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra)

# Nothing references af_bootloader_commit, so without -u the linker would leave
# it out of the image.
target_link_libraries(${COMPONENT_LIB} INTERFACE "-u af_bootloader_commit")
target_linker_script(${COMPONENT_LIB} INTERFACE "${CMAKE_CURRENT_LIST_DIR}/image_commit.ld")
