cmake_minimum_required(VERSION 3.22)

set(PROJECT_VER "0.2.0")
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../components")
# ESP-IDF's esp_http_server with esp-idf/patches/esp_http_server-close.patch
# applied, copied into the build directory in place of ESP-IDF's.
set(patched_dir "${CMAKE_BINARY_DIR}/patched")
set(http_patch "${CMAKE_CURRENT_LIST_DIR}/../../esp-idf/patches/esp_http_server-close.patch")
file(REMOVE_RECURSE "${patched_dir}")
file(COPY "$ENV{IDF_PATH}/components/esp_http_server" DESTINATION "${patched_dir}")
# git apply in a repository applies paths relative to its root.
# GIT_CEILING_DIRECTORIES keeps it from finding a repository around the build
# directory.
execute_process(
    COMMAND ${CMAKE_COMMAND} -E env "GIT_CEILING_DIRECTORIES=${CMAKE_BINARY_DIR}"
        git apply -p2 "${http_patch}"
    WORKING_DIRECTORY "${patched_dir}"
    RESULT_VARIABLE result
    ERROR_VARIABLE error)
if(NOT result EQUAL 0)
    message(FATAL_ERROR "${http_patch} doesn't apply to $ENV{IDF_PATH}:\n${error}")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${http_patch}")
list(APPEND EXTRA_COMPONENT_DIRS "${patched_dir}/esp_http_server")
# AIRFROG_SDKCONFIG_EXTRA is a further defaults file, for example
# sdkconfig.qemu.
set(SDKCONFIG_DEFAULTS
    "${CMAKE_CURRENT_LIST_DIR}/../../sdkconfig.defaults"
    "${CMAKE_CURRENT_LIST_DIR}/../../sdkconfig.boot"
    "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.defaults"
    ${AIRFROG_SDKCONFIG_EXTRA})

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
include("${CMAKE_CURRENT_LIST_DIR}/../../components/pins/model.cmake")

# The component manager writes a lock per target, so building one target
# doesn't rewrite the other's.
idf_build_set_property(DEPENDENCIES_LOCK
    "${CMAKE_CURRENT_LIST_DIR}/dependencies.lock.${IDF_TARGET}")

# ESP-IDF builds with -Werror but exempts these warnings. Removing the
# exemptions makes every warning fail the build.
foreach(exemption
        -Wno-error=unused-function
        -Wno-error=unused-variable
        -Wno-error=unused-but-set-variable
        -Wno-error=deprecated-declarations
        -Wno-error=extra)
    idf_build_replace_option_from_property(COMPILE_OPTIONS "${exemption}" "")
endforeach()

# schema.cmake sets AF_PROJECT, which ESP-IDF writes into the images.
include("${CMAKE_CURRENT_LIST_DIR}/schema.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/release-keys.cmake")
project(${AF_PROJECT})

# FD_SETSIZE is CONFIG_LWIP_MAX_SOCKETS and the 6 file descriptors ESP-IDF
# requires below lwIP's sockets for its console
# (lwip/port/esp32xx/vfs_lwip.c:27). The configuration is read by project(),
# and every component's definitions are evaluated after it.
math(EXPR fd_setsize "${CONFIG_LWIP_MAX_SOCKETS} + 6")
idf_build_set_property(COMPILE_DEFINITIONS "FD_SETSIZE=${fd_setsize}" APPEND)
