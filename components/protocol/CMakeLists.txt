# Monocypher's Ed25519 and SHA-512, from ci/fetch-monocypher.sh.
set(monocypher "${CMAKE_CURRENT_LIST_DIR}/../../build/monocypher/src")
if(NOT EXISTS "${monocypher}/monocypher.c")
    message(FATAL_ERROR "${monocypher} doesn't have Monocypher. Run ci/fetch-monocypher.sh")
endif()

idf_component_register(
    SRCS sha256.c proto.c command.c relay.c serial.c signature.c
         "${monocypher}/monocypher.c" "${monocypher}/optional/monocypher-ed25519.c"
    INCLUDE_DIRS . "${monocypher}" "${monocypher}/optional"
)
