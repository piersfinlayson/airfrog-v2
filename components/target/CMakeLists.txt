idf_component_register(
    SRCS connector.c rules.c target.c
    INCLUDE_DIRS .
    REQUIRES bootrom pins protocol
)
