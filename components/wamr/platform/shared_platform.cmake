# WAMR's esp-idf platform without its file and socket sources and its memmap.
# WAMR's memmap defines WASM_MEM_DUAL_BUS_MIRROR from the ESP-IDF 4 symbol
# CONFIG_ESP32S3_SPIRAM_SUPPORT, which ESP-IDF 6 still sets as an alias of
# CONFIG_SPIRAM. Its mirror offset is wrong for the S3's address map.
set(PLATFORM_SHARED_DIR ${WAMR_ROOT_DIR}/core/shared/platform/esp-idf)

add_definitions(-DBH_PLATFORM_ESP_IDF)
include_directories(${PLATFORM_SHARED_DIR} ${PLATFORM_SHARED_DIR}/../include)

set(source_all
    ${PLATFORM_SHARED_DIR}/espidf_clock.c
    ${PLATFORM_SHARED_DIR}/espidf_malloc.c
    ${PLATFORM_SHARED_DIR}/espidf_platform.c
    ${PLATFORM_SHARED_DIR}/espidf_thread.c
    ${CMAKE_CURRENT_LIST_DIR}/airfrog_memmap.c)

include(${WAMR_ROOT_DIR}/core/shared/platform/common/libc-util/platform_common_libc_util.cmake)
set(PLATFORM_SHARED_SOURCE ${source_all} ${PLATFORM_COMMON_LIBC_UTIL_SOURCE} ${PLATFORM_COMMON_MATH_SOURCE})
