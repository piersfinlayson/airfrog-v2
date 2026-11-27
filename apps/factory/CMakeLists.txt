cmake_minimum_required(VERSION 3.22)

# The factory app, Airfrog's recovery app, and the released bootloader with
# the recovery hook.
set(PROJECT_VER "0.2.0")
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

project(airfrog-factory)
