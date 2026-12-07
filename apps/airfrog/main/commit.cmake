# Writes OUT, a C header that defines AIRFROG_COMMIT as the abbreviated ID of
# HEAD in the git repository at DIR, or as "" outside a git repository. OUT is
# rewritten only when the ID changes, so the files that include it recompile
# only after a new commit.
#
# Usage: cmake -DDIR=DIR -DOUT=OUT -P commit.cmake

cmake_minimum_required(VERSION 3.16)

execute_process(
    COMMAND git rev-parse --short HEAD
    WORKING_DIRECTORY "${DIR}"
    OUTPUT_VARIABLE commit
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET
    RESULT_VARIABLE result)
if(NOT result EQUAL 0)
    set(commit "")
endif()

set(text "#define AIRFROG_COMMIT \"${commit}\"\n")
set(old "")
if(EXISTS "${OUT}")
    file(READ "${OUT}" old)
endif()
if(NOT old STREQUAL text)
    file(WRITE "${OUT}" "${text}")
endif()
