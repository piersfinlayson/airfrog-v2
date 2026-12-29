# Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
#
# MIT License

"""Tests Airfrog's firmware under each bootloader, and the factory app, in
QEMU. ci/qemu.sh writes the flash for each case and starts QEMU.

Usage: qemu_recovery.py <port> <serial-port> <case>

  v1        the main app under the bootloader version 1, without the hook
  v2        the main app under the released bootloader, version 2. Installs
            qemu-module, which the button case reads.
  button    the bootloader records a recovery boot: no WASM module starts
  fallback  ota_0 is damaged and ota_1 holds the main app: the factory app
            selects ota_1 and restarts. QEMU keeps code it has run at an
            address across a restart, so the main app at the factory app's
            address doesn't run after it, and QEMU exits at the restart.
  selected  QEMU started again on fallback's flash: ota_1 runs
  idle      both slots are damaged: the factory app stays idle
  pattern   the bootloader records the pattern acknowledged: the factory app
            looks for the target's I2C device, which QEMU doesn't have, and
            restarts
  damaged   as pattern with the factory app damaged: the bootloader boots the
            slot otadata selects
  erased    the factory partition erased
  nocommit  the released bootloader with zeros for its commit
"""

import os
import struct
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from qemu_ws import (GET_EXTENSIONS, Client, check, extensions_of,  # noqa: E402
                     ext_install, factory_built, images_of, module_image, opened, wait_for_server)
import qemu_ws  # noqa: E402
from qemu_serial import SerialClient  # noqa: E402

CASE = sys.argv[3]
s = qemu_ws.s
SLOT_0 = "Loaded app from partition at offset 0x50000"
SLOT_1 = "Loaded app from partition at offset 0x1d0000"
FACTORY = "Loaded app from partition at offset 0x10000"


def bootloader_version(serial):
    t, p = serial.command(s.CMD_GET_FW_INFO)
    return struct.unpack("<H", p[4:6])[0] if t == qemu_ws.AIRFROG_CMD else None


def images(serial):
    t, p = serial.command(s.CMD_GET_FW_INFO)
    return (images_of(p) if t == qemu_ws.AIRFROG_CMD else None) or (None, None, None)


def factory_info(serial):
    return images(serial)[:2]


def bootloader_commit(serial):
    return images(serial)[2]


NO_FACTORY = ((0, 0, 0), "")


def started(serial, slot):
    check(serial.seen(slot, timeout=60), f"the bootloader loads the app: {slot}")
    check(serial.hello(60) is not None, "the main app answers HELLO over serial")


def model():
    t, p = serial.command(s.CMD_GET_HW_INFO)
    return struct.unpack("<H", p[18:20])[0]


def module_state(c):
    t, p = c.command(GET_EXTENSIONS)
    found = [(e[1], e[2]) for e in extensions_of(p) or [] if e[3][30:] == b"qemu-module"]
    return found[0] if found else None


serial = SerialClient(int(sys.argv[2]))
if CASE == "v1":
    started(serial, SLOT_0)
    check(bootloader_version(serial) == 1, "GET_FW_INFO's bootloader version is 1")
    check(bootloader_commit(serial) == "", "GET_FW_INFO's bootloader commit is empty under version 1")
elif CASE == "v2":
    started(serial, SLOT_0)
    check(bootloader_version(serial) == 2, "GET_FW_INFO's bootloader version is 2")
    check(factory_info(serial) == factory_built(), "GET_FW_INFO's factory app version and commit")
    check(bootloader_commit(serial) == factory_built()[1], "GET_FW_INFO's bootloader commit")
    check(not serial.seen("Recovery boot"), "a normal boot isn't a recovery boot")
    check(wait_for_server(), "the HTTP server answers")
    c = opened(Client())
    t, p = ext_install(c, module_image("qemu-module", model()))
    check(t == qemu_ws.AIRFROG_CMD, "qemu-module installed")
    deadline = time.time() + 10
    while module_state(c) != (s.WASM_RUNNING, 0) and time.time() < deadline:
        time.sleep(0.2)
    check(module_state(c) == (s.WASM_RUNNING, 0), "qemu-module runs on a normal boot")
elif CASE == "button":
    started(serial, SLOT_0)
    check(serial.seen("Recovery boot. Extension WASM modules not started", timeout=5),
          "the main app logs a recovery boot")
    check(wait_for_server(), "the HTTP server answers")
    c = opened(Client())
    time.sleep(2)
    check(module_state(c) == (s.WASM_NOT_STARTED, s.WASM_REASON_RECOVERY_BOOT),
          "GET_EXTENSIONS reports qemu-module not started for a recovery boot")
elif CASE == "fallback":
    check(serial.seen(FACTORY, timeout=60), "the bootloader falls back to the factory app")
    check(serial.seen("Selecting firmware partition ota_1", timeout=30), "the factory app selects ota_1")
    check(serial.wait_closed(30), "the factory app restarts")
elif CASE == "selected":
    started(serial, SLOT_1)
    check(bootloader_version(serial) == 2, "GET_FW_INFO's bootloader version is 2")
elif CASE == "idle":
    check(serial.seen(FACTORY, timeout=60), "the bootloader falls back to the factory app")
    check(serial.seen("Valid firmware not found. Commission Airfrog again over serial", timeout=30),
          "the factory app finds no valid slot")
    mark = serial.mark()
    check(not serial.seen("ESP-ROM:", start=mark, timeout=10), "the factory app stays idle")
elif CASE == "pattern":
    check(serial.seen(FACTORY, timeout=60), "the bootloader loads the factory app")
    check(serial.seen("Target I2C device not found", timeout=60),
          "the factory app looks for the target's I2C device")
    mark = serial.mark()
    check(serial.seen(FACTORY, start=mark, timeout=60), "the factory app restarts")
elif CASE == "damaged":
    started(serial, SLOT_0)
    check(not serial.seen(FACTORY), "the bootloader doesn't load the damaged factory app")
    check(factory_info(serial) == NO_FACTORY, "GET_FW_INFO's factory app is 0.0.0 without a commit when damaged")
elif CASE == "erased":
    started(serial, SLOT_0)
    check(factory_info(serial) == NO_FACTORY, "GET_FW_INFO's factory app is 0.0.0 without a commit when erased")
elif CASE == "nocommit":
    started(serial, SLOT_0)
    check(bootloader_version(serial) == 2, "GET_FW_INFO's bootloader version is 2")
    check(bootloader_commit(serial) == "", "GET_FW_INFO's bootloader commit is empty when the image lacks one")
else:
    sys.exit(f"Unknown case {CASE}")

sys.exit(1 if qemu_ws.failures else 0)
