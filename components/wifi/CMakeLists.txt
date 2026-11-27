idf_component_register(
    SRCS wifi.c dns.c
    INCLUDE_DIRS .
    PRIV_INCLUDE_DIRS lwip
    REQUIRES esp_netif
    PRIV_REQUIRES esp_event esp_timer esp_wifi lwip nvs_flash
)

# lwIP calls wifi_ip4_input() for every IPv4 packet it receives.
idf_component_get_property(lwip lwip COMPONENT_LIB)
target_compile_definitions(${lwip} PRIVATE
    "ESP_IDF_LWIP_HOOK_FILENAME=\"airfrog_lwip_hooks.h\"")
target_include_directories(${lwip} PRIVATE "${CMAKE_CURRENT_LIST_DIR}/lwip")
