// Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
//
// MIT License

// pico-sdk's board for the recovery and serial firmware: an RP2350B, with 48
// GPIOs, so one build runs on every One ROM Fire board. On an RP2350A the
// settings block contains only GPIOs 0 to 29.

#ifndef _BOARDS_ONEROM_FIRE_H
#define _BOARDS_ONEROM_FIRE_H

pico_board_cmake_set(PICO_PLATFORM, rp2350)

#define PICO_RP2350A 0

#define PICO_BOOT_STAGE2_CHOOSE_W25Q080 1
#ifndef PICO_FLASH_SPI_CLKDIV
#define PICO_FLASH_SPI_CLKDIV 2
#endif

// Every Fire board has a first flash chip of at least 2 MB.
pico_board_cmake_set_default(PICO_FLASH_SIZE_BYTES, (2 * 1024 * 1024))
#ifndef PICO_FLASH_SIZE_BYTES
#define PICO_FLASH_SIZE_BYTES (2 * 1024 * 1024)
#endif

pico_board_cmake_set_default(PICO_RP2350_A2_SUPPORTED, 1)
#ifndef PICO_RP2350_A2_SUPPORTED
#define PICO_RP2350_A2_SUPPORTED 1
#endif

#endif
