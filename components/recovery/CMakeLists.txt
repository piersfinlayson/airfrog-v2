# reason.c reads RTC memory through ESP-IDF. The rest builds without it, on
# the host and in the bootloader.
idf_component_register(
    SRCS pattern.c reason.c request.c
    INCLUDE_DIRS .
    REQUIRES protocol
    PRIV_REQUIRES bootloader_support
)
