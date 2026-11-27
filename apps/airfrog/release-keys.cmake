# The release keys and the Airfrog manifest's address the firmware is built
# with: schema.cmake's AF_RELEASE_KEYS and AF_AIRFROG_MANIFEST, or the
# AIRFROG_KEYS and AIRFROG_MANIFEST environment variables when they are set.
# AIRFROG_KEYS is keys of 64 hex digits separated by commas. ci/build.sh and
# ci/qemu.sh also pass both as cache variables, so a change reconfigures the
# build.
#
# Sets AF_KEYS, the keys in lower case, release key first, and AF_MANIFEST.
# The build fails on two keys with the same key ID, a key's first 8 bytes.

set(AIRFROG_KEYS "" CACHE STRING "Release keys in hex, separated by commas")
set(AIRFROG_MANIFEST "" CACHE STRING "The Airfrog manifest's address")

set(AF_KEYS "${AF_RELEASE_KEYS}")
if(NOT "$ENV{AIRFROG_KEYS}" STREQUAL "")
    string(REPLACE "," ";" AF_KEYS "$ENV{AIRFROG_KEYS}")
elseif(NOT "${AIRFROG_KEYS}" STREQUAL "")
    string(REPLACE "," ";" AF_KEYS "${AIRFROG_KEYS}")
endif()
set(AF_MANIFEST "${AF_AIRFROG_MANIFEST}")
if(NOT "$ENV{AIRFROG_MANIFEST}" STREQUAL "")
    set(AF_MANIFEST "$ENV{AIRFROG_MANIFEST}")
elseif(NOT "${AIRFROG_MANIFEST}" STREQUAL "")
    set(AF_MANIFEST "${AIRFROG_MANIFEST}")
endif()

if(NOT AF_KEYS)
    message(FATAL_ERROR "The firmware doesn't have a release key")
endif()
set(key_ids)
set(keys)
foreach(key IN LISTS AF_KEYS)
    string(STRIP "${key}" key)
    string(TOLOWER "${key}" key)
    if(NOT key MATCHES "^[0-9a-f]+$")
        message(FATAL_ERROR "Release key ${key} isn't hex")
    endif()
    string(LENGTH "${key}" length)
    if(NOT length EQUAL 64)
        message(FATAL_ERROR "Release key ${key} isn't 64 hex digits")
    endif()
    string(SUBSTRING "${key}" 0 16 key_id)
    if(key_id IN_LIST key_ids)
        message(FATAL_ERROR "Two release keys have the key ID ${key_id}")
    endif()
    list(APPEND key_ids "${key_id}")
    list(APPEND keys "${key}")
endforeach()
set(AF_KEYS "${keys}")
if(NOT AF_MANIFEST MATCHES "^https?://[^\"\\\\ ]+$")
    message(FATAL_ERROR "${AF_MANIFEST} isn't an http or https address")
endif()
