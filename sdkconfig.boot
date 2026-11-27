# Settings the released bootloader and the apps it starts must agree on. The
# factory app's project builds the bootloader, and the Airfrog firmware runs
# under it.
# Firmware restarted into after an update is checked, and the bootloader
# returns to the previous slot unless the firmware is confirmed.
CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y
# The recovery reason word, in RTC memory (components/recovery/recovery.h).
CONFIG_BOOTLOADER_CUSTOM_RESERVE_RTC=y
CONFIG_BOOTLOADER_CUSTOM_RESERVE_RTC_SIZE=0x4
