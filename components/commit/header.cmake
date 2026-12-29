# AIRFROG_COMMIT, the commit an app is built from, read at every build into
# airfrog_commit.h.

# Provides the component library LIB with airfrog_commit.h.
function(af_commit_header lib)
    set(script "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/commit.cmake")
    set(header "${CMAKE_CURRENT_BINARY_DIR}/airfrog_commit.h")
    add_custom_target(airfrog_commit
        COMMAND "${CMAKE_COMMAND}" "-DDIR=${CMAKE_CURRENT_FUNCTION_LIST_DIR}" "-DOUT=${header}"
            -P "${script}"
        BYPRODUCTS "${header}"
        VERBATIM)
    add_dependencies(${lib} airfrog_commit)
    target_include_directories(${lib} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${script}")
endfunction()
