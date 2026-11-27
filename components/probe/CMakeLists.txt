idf_component_register(
    SRCS probe.c
    INCLUDE_DIRS .
    PRIV_REQUIRES esp_driver_gpio pins
)
