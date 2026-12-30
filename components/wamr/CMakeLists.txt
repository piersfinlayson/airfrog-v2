# WAMR's runtime from the checkout ci/fetch-wamr.sh makes, built with the
# platform layer in platform/: AOT only, with reference types and the thread
# manager, whose terminate flag the AOT code checks, and without shared
# memory, libc-builtin or WASI. AIRFROG_WAMR_DIR is another checkout of the same commit,
# with wamr/patches/runtime/ applied.
if(NOT DEFINED AIRFROG_WAMR_DIR)
    get_filename_component(AIRFROG_WAMR_DIR "${CMAKE_CURRENT_LIST_DIR}/../../build/wamr" ABSOLUTE)
endif()
set(WAMR_ROOT_DIR "${AIRFROG_WAMR_DIR}")
if(NOT EXISTS "${WAMR_ROOT_DIR}/core/version.h")
    message(FATAL_ERROR "WAMR isn't in ${WAMR_ROOT_DIR}. Run ci/fetch-wamr.sh.")
endif()

if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    if(CONFIG_IDF_TARGET_ARCH_RISCV)
        set(WAMR_BUILD_TARGET "RISCV32_ILP32")
    else()
        set(WAMR_BUILD_TARGET "XTENSA")
    endif()
    set(WAMR_BUILD_PLATFORM "esp-idf")
    set(WAMR_BUILD_AOT 1)
    set(WAMR_BUILD_INTERP 0)
    set(WAMR_BUILD_JIT 0)
    set(WAMR_BUILD_FAST_JIT 0)
    set(WAMR_BUILD_LIBC_BUILTIN 0)
    set(WAMR_BUILD_LIBC_WASI 0)
    set(WAMR_BUILD_SIMD 0)
    # wamrc marks a module with reference types unless it is run with
    # --disable-ref-types.
    set(WAMR_BUILD_REF_TYPES 1)
    set(WAMR_BUILD_THREAD_MGR 1)
    set(WAMR_BUILD_SHARED_MEMORY 0)
    set(SHARED_PLATFORM_CONFIG ${CMAKE_CURRENT_LIST_DIR}/platform/shared_platform.cmake)
    include(${WAMR_ROOT_DIR}/build-scripts/runtime_lib.cmake)
    set(srcs ${WAMR_RUNTIME_LIB_SOURCE} ${PLATFORM_SHARED_SOURCE})
    set(incs ${IWASM_DIR}/include)
    set(priv_incs ${UTILS_SHARED_DIR} ${PLATFORM_SHARED_DIR}
                  ${PLATFORM_SHARED_DIR}/../include ${IWASM_COMMON_DIR})
endif()

idf_component_register(SRCS ${srcs}
                       INCLUDE_DIRS ${incs}
                       PRIV_INCLUDE_DIRS ${priv_incs}
                       PRIV_REQUIRES pthread esp_timer esp_mm heap)

if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    # WAMR's own warnings, and picolibc not declaring everything WAMR's
    # platform header expects.
    target_compile_options(${COMPONENT_LIB} PRIVATE -w
        "$<$<COMPILE_LANGUAGE:C>:SHELL:-include sys/stat.h>")
    # AF_WAMR_VERSION is wamr/version as major, minor, patch. The checkout
    # must be that version.
    set(version_file "${CMAKE_CURRENT_LIST_DIR}/../../wamr/version")
    file(STRINGS "${version_file}" version LIMIT_COUNT 1)
    file(STRINGS "${WAMR_ROOT_DIR}/core/version.h" lines REGEX "^#define WAMR_VERSION_")
    set(checkout "")
    foreach(part MAJOR MINOR PATCH)
        string(REGEX REPLACE ".*WAMR_VERSION_${part} ([0-9]+).*" "\\1" v "${lines}")
        list(APPEND checkout "${v}")
    endforeach()
    list(JOIN checkout "." checkout)
    if(NOT checkout STREQUAL version)
        message(FATAL_ERROR "WAMR in ${WAMR_ROOT_DIR} is ${checkout}, not wamr/version's ${version}. Run ci/fetch-wamr.sh.")
    endif()
    file(STRINGS "${WAMR_ROOT_DIR}/core/iwasm/aot/aot_loader.c" patched REGEX "os_get_ibus_mirror")
    if(NOT patched)
        message(FATAL_ERROR "WAMR in ${WAMR_ROOT_DIR} doesn't have wamr/patches/runtime/. Run ci/fetch-wamr.sh.")
    endif()
    string(REPLACE "." "," version "${version}")
    target_compile_definitions(${COMPONENT_LIB} INTERFACE "AF_WAMR_VERSION=${version}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${version_file}" "${WAMR_ROOT_DIR}/core/version.h")
endif()
