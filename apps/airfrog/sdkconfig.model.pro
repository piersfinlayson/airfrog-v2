# The ESP32-S3-MINI-1-N4R2's 2 MB quad PSRAM.
CONFIG_SPIRAM=y
CONFIG_SPIRAM_MODE_QUAD=y
# Everything runs on core 0, as on the Mini. Core 1 doesn't start. The probe's
# SWD pins must be used from the core that set them up (components/probe/probe.c),
# and the target task isn't pinned to a core.
CONFIG_FREERTOS_UNICORE=y
