idf_component_register(
    SRCS api_airfrog.c api_clients.c api_leds.c api_module.c api_net.c
         api_target.c api_values.c ext_command.c extensions.c module.c net.c runtime.c
         storage.c
    INCLUDE_DIRS . include
    REQUIRES esp_common protocol
    PRIV_REQUIRES esp_mm esp_partition esp_timer freertos heap log lwip mbedtls
                  nvs_flash pthread target vfs wamr
)
