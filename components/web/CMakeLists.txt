idf_component_register(
    SRCS web.c
    INCLUDE_DIRS .
    REQUIRES esp_http_server
    PRIV_REQUIRES esp_timer lwip wifi
    EMBED_FILES logo.png favicon.png
)
