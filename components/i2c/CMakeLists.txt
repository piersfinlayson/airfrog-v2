idf_component_register(
    SRCS i2c_bus.c
    INCLUDE_DIRS .
    REQUIRES protocol
    PRIV_REQUIRES esp_driver_gpio esp_driver_i2c esp_timer pins
)
