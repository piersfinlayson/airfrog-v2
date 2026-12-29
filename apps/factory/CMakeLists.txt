cmake_minimum_required(VERSION 3.22)

# The factory app, Airfrog's recovery app, and the released bootloader with
# the recovery hook.
# The factory app's version.
set(version_file "${CMAKE_CURRENT_LIST_DIR}/version")
file(STRINGS "${version_file}" PROJECT_VER LIMIT_COUNT 1)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${version_file}")
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../components")
# AIRFROG_SDKCONFIG_EXTRA is a list of further defaults files, for example
# sdkconfig.qemu.
set(SDKCONFIG_DEFAULTS
    "${CMAKE_CURRENT_LIST_DIR}/../../sdkconfig.defaults"
    "${CMAKE_CURRENT_LIST_DIR}/../../sdkconfig.boot"
    "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.defaults"
    ${AIRFROG_SDKCONFIG_EXTRA})
# Only main and the components it requires.
set(COMPONENTS main)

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

# The project name the Airfrog firmware identifies the factory app by.
set(image_header "${CMAKE_CURRENT_LIST_DIR}/../../components/protocol/airfrog_image.h")
file(STRINGS "${image_header}" factory_project REGEX "^#define AF_FACTORY_PROJECT ")
string(REGEX REPLACE "^.*\"(.*)\"$" "\\1" factory_project "${factory_project}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${image_header}")
project(${factory_project})
