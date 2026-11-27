idf_component_register(
    SRCS board.c
    INCLUDE_DIRS .
    PRIV_REQUIRES esp_driver_gpio pins probe
)
