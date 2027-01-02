# Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
#
# MIT License

"""Tests messages over serial, firmware update and rollback against firmware in
QEMU, commissioned with the release files.

Usage: qemu_ota.py <port> <serial-port> <airfrog.bin>

port is the host port QEMU forwards to Airfrog's port 80, and serial-port the TCP
port of QEMU's serial port. airfrog.bin is the firmware the update writes, and
AIRFROG_FACTORY_APP is the factory app's file. The firmware is built with
CONFIG_AIRFROG_OTA_CONFIRM_S set to CONFIRM_S.
"""

import hashlib
import os
import struct
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from qemu_ws import (GET_RGB, GET_STATUS_LED, LOCATE, RGB_BOOT, RGB_CURRENT, RGB_MAX, SET_RGB,  # noqa: E402
                     SET_STATUS_LED, STATUS_AUTO, STATUS_OFF, rgb_of, set_rgb_fields)
from qemu_ws import (AIRFROG_CMD, CLAIM, ERROR, EXT_BEGIN, EXT_CMD, EXT_FINISH, EXT_WRITE,  # noqa: E402
                     GET_BOARDS, GET_EXTENSION_METADATA, GET_EXTENSIONS, GET_HOSTNAME, GET_SETTINGS, GET_WIFI_STA,
                     HELLO, IDENTIFY, NOT_PERMITTED, OUT_OF_RANGE, RELEASE, RESPONSE, RESTART, RESTARTING,
                     SERIAL_INTERFACE, SET_HOSTNAME, SET_PASSWORD, SET_SETTINGS, SET_WIFI_AP, SET_WIFI_STA,
                     SETTINGS_DEFAULT, SETTINGS_RECOVERY, SIGNATURE_INVALID, TAB, TARGET, TARGET_CMD, UNSIGNED,
                     Client, Target, ap_client, boards_of, button, check, error_of, ext_begin_fields,
                     extensions_of, factory_built, header_of, hello, hello_of, identified, opened, ota_begin_fields,
                     package, text, wait_for_server)
import qemu_ws  # noqa: E402
from qemu_serial import SerialClient  # noqa: E402

SERIAL_PORT = int(sys.argv[2])
APP = open(sys.argv[3], "rb").read()
FACTORY = open(os.environ["AIRFROG_FACTORY_APP"], "rb").read()
CONFIRM_S = 20
MODEL_OFFSET = qemu_ws.s.IMAGE_MODEL_OFFSET
OTA_BEGIN, OTA_WRITE, OTA_FINISH, OTA_CONFIRM = 0x0E, 0x0F, 0x10, 0x11
UPDATE_IN_PROGRESS, IMAGE_INVALID = 9, 16
# esp_app_desc_t's version and build time in an image.
VERSION_OFFSET, VERSION_LEN = 48, 32
TIME_OFFSET = 112
SLOT_0 = "Loaded app from partition at offset 0x50000"
SLOT_1 = "Loaded app from partition at offset 0x1d0000"
WAITING = "New firmware awaiting confirmation"


def sha(data):
    return hashlib.sha256(data).digest()


def variant(app):
    """app with one character of esp_app_desc_t's build time changed, and its
    checksum and appended SHA-256 made again: another valid image of the same
    layout. QEMU keeps flash content it has read across a restart, so an image
    of another layout can't follow app in QEMU."""
    assert app[23] == 1, "the image has an appended SHA-256"
    image = bytearray(app[:-32])
    at = TIME_OFFSET
    old = image[at]
    image[at] ^= 0x01
    image[-1] ^= old ^ image[at]
    return bytes(image) + hashlib.sha256(image).digest()


def fw_sha256(c):
    """GET_FW_INFO's sha256."""
    t, p = c.command(qemu_ws.s.CMD_GET_FW_INFO)
    return p[12:44] if t == AIRFROG_CMD else None


def ota_begin(c, data, key="release"):
    return c.command(OTA_BEGIN, ota_begin_fields(data, key))


def ota_write_all(c, data):
    for o in range(0, len(data), 4096):
        t, p = c.command(OTA_WRITE, struct.pack("<I", o) + data[o:o + 4096])
        if t != AIRFROG_CMD:
            return t, p
    return AIRFROG_CMD, b""


def update(c, data, key="release"):
    """Runs an update of data signed by key. Returns OTA_FINISH's response."""
    t, p = ota_begin(c, data, key)
    if t != AIRFROG_CMD:
        return t, p
    t, p = ota_write_all(c, data)
    if t != AIRFROG_CMD:
        return t, p
    return c.command(OTA_FINISH)


def connect():
    """A WebSocket session once Airfrog serves its home page again."""
    check(wait_for_server(), "Airfrog serves its home page")
    return opened(Client())


def serial_tests(serial):
    h = serial.hello(30)
    check(h is not None and serial.flags == RESPONSE, "HELLO over serial, with RESPONSE set")
    if h is None:
        return
    fields = hello_of(h)
    check(fields["interface"] == SERIAL_INTERFACE and fields["keys"] == os.environ["AIRFROG_KEYS"].split(",")
          and fields["manifest"] == os.environ["AIRFROG_MANIFEST"],
          "HELLO over serial: over serial, with the release keys and the Airfrog manifest's address")
    rev, flags, max_transfer = struct.unpack("<HHI", h[:8])
    iterations, = struct.unpack("<I", h[40:44])
    check(rev == 1 and flags == 0 and max_transfer == 4096 and h[8:24] == bytes(16)
          and iterations == 100000, "HELLO over serial: no password, ns 0")
    t, p = serial.command(GET_HOSTNAME)
    check(t == AIRFROG_CMD and p == text(qemu_ws.HOST.encode()) * 2, "GET_HOSTNAME over serial")
    t, p = serial.command(GET_BOARDS)
    check(t == AIRFROG_CMD and len(boards_of(p) or []) == 20, "GET_BOARDS over serial")

    start = serial.mark()
    serial.send_line("@af !!!!")
    check(serial.seen("Request ignored (not base64)", start, 5), "a line that isn't base64 is discarded and logged")
    start = serial.mark()
    t, _ = serial.command(0x7F, timeout=5)
    check(t is None and serial.seen("unknown command, wrong length or no install", start, 5),
          "an unknown command over serial isn't answered and is logged")
    c = connect()
    check(identified(c), "TARGET IDENTIFIED")
    t, p = c.request(TARGET)
    c.sock.close()
    t2, p2 = serial.request(TARGET)
    check(t == t2 == TARGET and p2 == p and Target(p).length_ok, "TARGET over serial is the WebSocket's payload")
    start = serial.mark()
    t, _ = serial.request(TARGET, b"\1", timeout=1)
    check(t is None and serial.seen("Request ignored (TARGET with a payload)", start, 5),
          "TARGET with a payload over serial isn't answered and is logged")
    for msg_type, payload, name in [(CLAIM, b"", "CLAIM"), (RELEASE, b"", "RELEASE"),
                                    (IDENTIFY, bytes(4), "IDENTIFY"), (TARGET_CMD, bytes(4), "TARGET_CMD")]:
        start = serial.mark()
        t, _ = serial.request(msg_type, payload, timeout=1)
        check(t is None and serial.seen(f"unsupported message type 0x{msg_type:02x}", start, 5),
              f"{name} over serial isn't answered and is logged")

    # The password is set and removed over serial without login.
    c = connect()
    k = hashlib.pbkdf2_hmac("sha256", b"secret", b"S" * 16, iterations, 32)
    t, p = serial.command(SET_PASSWORD, k + b"S" * 16)
    check(t == AIRFROG_CMD and p == b"", "SET_PASSWORD over serial")
    check(c.closed_with() == 4003, "SET_PASSWORD over serial closes WebSocket sessions with 4003")
    h = serial.hello(5)
    check(h is not None and struct.unpack("<H", h[2:4])[0] == 1 and h[8:24] == bytes(16)
          and h[24:40] == b"S" * 16, "HELLO over serial with a password: its salt, ns 0")
    w = hello(Client())
    check(w["flags"] == 1 and w["salt"] == b"S" * 16, "the WebSocket has the password")
    t, p = serial.command(GET_HOSTNAME)
    check(t == AIRFROG_CMD, "AIRFROG_CMD over serial works without login")
    t, p = serial.command(SET_PASSWORD, bytes(48))
    check(t == AIRFROG_CMD, "a password is removed over serial without login")
    time.sleep(1)
    check(hello(Client())["flags"] == 0, "the WebSocket doesn't have a password")

    # ERROR, and the network is saved over serial.
    t, p = serial.command(SET_WIFI_STA, bytes(20) + text(b"TestNet") + text(b"short"))
    check(t == ERROR and error_of(t, p) == OUT_OF_RANGE, "ERROR over serial")
    # QEMU doesn't have WiFi, so the network is only saved.
    t, p = serial.command(SET_WIFI_STA, bytes(20) + text(b"TestNet") + text(b"password1"))
    check(t == AIRFROG_CMD and p == b"", "SET_WIFI_STA over serial")
    t, p = serial.command(GET_WIFI_STA)
    check(p[26:28] == b"\1\0" and p[42:] == text(b"TestNet"), "GET_WIFI_STA: TestNet, with a password saved")
    keep = struct.pack("<HH", 0, 1) + bytes(16)
    t, p = serial.command(SET_WIFI_STA, keep + text(b"TestNet2") + text(b""))
    t, p = serial.command(GET_WIFI_STA)
    check(p[26:28] == b"\1\0" and p[42:] == text(b"TestNet2"), "SET_WIFI_STA KEEP_PASSWORD keeps the password")
    # Static settings are reported without a connection.
    saved = bytes([192, 168, 1, 50, 255, 255, 255, 0, 192, 168, 1, 1, 0, 0, 0, 0])
    t, p = serial.command(SET_WIFI_STA, struct.pack("<HH", 1, 0) + saved + text(b"TestNet") + text(b""))
    t, p = serial.command(GET_WIFI_STA)
    check(p[:2] == b"\0\0" and p[24:26] == b"\1\0" and p[4:8] + p[28:40] == saved and p[40:42] == b"\0\0",
          "GET_WIFI_STA, not connected: the saved static settings")
    t, p = serial.command(SET_WIFI_STA, bytes(20) + text(b"TestNet") + text(b""))
    t, p = serial.command(GET_WIFI_STA)
    check(p[26:28] == b"\0\0", "SET_WIFI_STA with an empty password: an open network")
    check(p[24:26] == b"\0\0" and p[4:8] + p[28:40] == bytes(16), "GET_WIFI_STA, DHCP, not connected: addresses 0")

    # What serial allows (Interfaces in websocket-protocol.md).
    t, p = serial.command(SET_SETTINGS, SETTINGS_RECOVERY)
    check(t == AIRFROG_CMD, "RECOVERY on over serial")
    t, p = serial.command(SET_SETTINGS, SETTINGS_DEFAULT)
    check(t == AIRFROG_CMD, "RECOVERY off over serial")
    t, p = serial.command(SET_WIFI_AP, text(b"airfrog-test") + text(b"testpass1"))
    check(error_of(t, p) == NOT_PERMITTED, "SET_WIFI_AP over serial is NOT_PERMITTED")

    t, p = serial.command(SET_HOSTNAME, text(b"frog-q"))
    check(t == AIRFROG_CMD, "SET_HOSTNAME over serial")
    t, p = serial.command(GET_HOSTNAME)
    check(p == text(b"frog-q") * 2, "GET_HOSTNAME over serial has the new name")
    check(Client(host="frog-q").status == 101, "the new hostname is accepted as Host")
    serial.command(SET_HOSTNAME, text(qemu_ws.HOST.encode()))

    # An unsigned extension installed over serial stays installed through the
    # restarts in ota_tests() and restart_tests().
    image, meta = package("qemu-test-1.0.0")
    t, p = serial.command(EXT_BEGIN, ext_begin_fields(len(image), sha(image), TAB, key=None))
    check(t == AIRFROG_CMD and p == b"", "EXT_BEGIN over serial, unsigned")
    t, p = serial.command(EXT_WRITE, struct.pack("<I", 0) + image)
    check(t == AIRFROG_CMD and p == b"", "EXT_WRITE over serial")
    t, p = serial.command(EXT_FINISH)
    check(t == AIRFROG_CMD and p == b"", "EXT_FINISH over serial")
    t, p = serial.command(GET_EXTENSIONS)
    check(t == AIRFROG_CMD and extensions_of(p) == [(TAB | UNSIGNED, 0, 0, header_of(image))],
          "GET_EXTENSIONS over serial")
    t, p = serial.command(GET_EXTENSION_METADATA, text(b"qemu-test"))
    check(t == AIRFROG_CMD and p == meta, "GET_EXTENSION_METADATA over serial")
    start = serial.mark()
    t, _ = serial.request(EXT_CMD, text(b"qemu-test"), timeout=1)
    check(t is None and serial.seen("unsupported message type 0x30", start, 5),
          "EXT_CMD over serial isn't answered and is logged")
    start = serial.mark()
    t, _ = serial.command(EXT_WRITE, struct.pack("<I", 0) + image, timeout=5)
    check(t is None and serial.seen("AIRFROG_CMD 0x19: unknown command, wrong length or no install", start, 5),
          "EXT_WRITE over serial without an install isn't answered and is logged")

    # The firmware update commands are unknown commands over serial.
    for cmd, fields in ((OTA_BEGIN, ota_begin_fields(APP)), (OTA_CONFIRM, b"")):
        start = serial.mark()
        t, _ = serial.request(AIRFROG_CMD, struct.pack("<H", cmd) + fields, timeout=1)
        check(t is None and serial.seen(f"AIRFROG_CMD 0x{cmd:02x}: unknown command", start, 5),
              f"AIRFROG_CMD 0x{cmd:02x} over serial isn't answered and is logged")


def led_serial_tests(serial):
    """The LED commands over serial."""
    check(qemu_ws.wait_for_server(), "Airfrog serves its home page")
    t, p = serial.command(GET_STATUS_LED)
    check(t == AIRFROG_CMD and p == struct.pack("<H", STATUS_AUTO), "GET_STATUS_LED over serial")
    t, p = serial.command(SET_STATUS_LED, struct.pack("<H", STATUS_OFF))
    check(t == AIRFROG_CMD and p == b"" and qemu_ws.wait_pattern("off"), "SET_STATUS_LED over serial")
    t, p = serial.command(SET_STATUS_LED, struct.pack("<H", 3))
    check(error_of(t, p) == OUT_OF_RANGE, "SET_STATUS_LED mode 3 over serial is OUT_OF_RANGE")
    t, p = serial.command(LOCATE)
    check(t == AIRFROG_CMD and p == b"" and qemu_ws.wait_pattern("locate"), "LOCATE over serial")
    t, p = serial.command(SET_STATUS_LED, struct.pack("<H", STATUS_AUTO))
    check(t == AIRFROG_CMD and serial.command(GET_STATUS_LED)[1] == struct.pack("<H", STATUS_AUTO),
          "SET_STATUS_LED automatic over serial")
    colours = [b"\x01\x02\x03", b"\x04\x05\x06"]
    t, p = serial.command(SET_RGB, set_rgb_fields(RGB_CURRENT | RGB_BOOT, colours))
    check(t == AIRFROG_CMD and p == b"" and qemu_ws.sent() == colours, "SET_RGB over serial")
    t, p = serial.command(GET_RGB)
    check(t == AIRFROG_CMD and rgb_of(p) == (RGB_MAX, colours, colours), "GET_RGB over serial")
    for flags, what in ((RGB_CURRENT, "CURRENT"), (RGB_BOOT, "BOOT")):
        t, p = serial.command(SET_RGB, set_rgb_fields(flags, []))
        check(error_of(t, p) == OUT_OF_RANGE, f"SET_RGB {what} without colours over serial is OUT_OF_RANGE")
    check(rgb_of(serial.command(GET_RGB)[1]) == (RGB_MAX, colours, colours),
          "SET_RGB without colours over serial changes nothing")
    for cmd, fields in ((GET_STATUS_LED, b"\0"), (SET_STATUS_LED, b"\0"), (LOCATE, b"\0"), (GET_RGB, b"\0"),
                        (SET_RGB, set_rgb_fields(RGB_CURRENT, colours, count=1))):
        start = serial.mark()
        t, _ = serial.command(cmd, fields, timeout=5)
        check(t is None and serial.seen(f"AIRFROG_CMD 0x{cmd:02x}: unknown command, wrong length", start, 5),
              f"AIRFROG_CMD 0x{cmd:02x} of the wrong length over serial isn't answered and is logged")


def ota_tests(serial):
    model = int(os.environ["AIRFROG_MODEL"])
    # A first write that isn't an image, with this firmware's model number and
    # version.
    not_image = bytearray(400)
    struct.pack_into("<H", not_image, MODEL_OFFSET, model)
    not_image[VERSION_OFFSET:VERSION_OFFSET + VERSION_LEN] = APP[VERSION_OFFSET:VERSION_OFFSET + VERSION_LEN]
    c = connect()
    t, p = ota_begin(c, bytes(not_image))
    check(t == AIRFROG_CMD, "OTA_BEGIN")
    t, p = c.command(OTA_WRITE, struct.pack("<I", 0) + bytes(not_image))
    check(error_of(t, p) == IMAGE_INVALID, "a write that isn't an image is IMAGE_INVALID")
    c.send(AIRFROG_CMD, struct.pack("<HI", OTA_WRITE, 400) + b"x")
    check(c.closed_with() == 4000, "OTA_WRITE after the update ended closes with 4000")

    # Another model's image, which is otherwise this firmware's, fails at the
    # write that completes its first MODEL_OFFSET + 2 bytes, whatever the
    # write sizes, and the update ends.
    other = bytearray(APP)
    struct.pack_into("<H", other, MODEL_OFFSET, qemu_ws.other_model(model))
    other = bytes(other)
    c = connect()
    t, p = ota_begin(c, other)
    check(t == AIRFROG_CMD, "OTA_BEGIN with another model's image")
    t, p = ota_write_all(c, other)
    check(error_of(t, p) == IMAGE_INVALID, "another model's image is IMAGE_INVALID at its first write")
    c.send(AIRFROG_CMD, struct.pack("<HI", OTA_WRITE, 100) + b"x")
    check(c.closed_with() == 4000, "OTA_WRITE after another model's image ended the update closes with 4000")
    c = connect()
    ota_begin(c, other)
    results = [c.command(OTA_WRITE, struct.pack("<I", o) + other[o:o + 100]) for o in (0, 100)]
    check(all(t == AIRFROG_CMD for t, _ in results), "the writes before the head is complete succeed")
    t, p = c.command(OTA_WRITE, struct.pack("<I", 200) + other[200:300])
    check(error_of(t, p) == IMAGE_INVALID, "another model's image in 100-byte writes fails at the third")
    # The factory app.
    version, commit = factory_built()
    at = qemu_ws.s.IMAGE_COMMIT_OFFSET
    field = FACTORY[at:at + qemu_ws.s.IMAGE_COMMIT_LEN]
    found = FACTORY[VERSION_OFFSET:VERSION_OFFSET + VERSION_LEN].rstrip(b"\0").decode()
    check(found == ".".join(map(str, version)), f"the factory app's image has the version in its version file, {found}")
    check(field == commit.encode().ljust(len(field), b"\0"), f"and HEAD's commit at IMAGE_COMMIT_OFFSET, {commit}")
    c = connect()
    t, p = update(c, FACTORY)
    check(error_of(t, p) == IMAGE_INVALID, "an update with the factory app is IMAGE_INVALID")
    # An image too short to contain a model number.
    c = connect()
    short = APP[:MODEL_OFFSET + 1]
    ota_begin(c, short)
    t, p = c.command(OTA_WRITE, struct.pack("<I", 0) + short)
    check(t == AIRFROG_CMD, "a write shorter than the head is held")
    t, p = c.command(OTA_FINISH)
    check(error_of(t, p) == IMAGE_INVALID, "an image too short to contain a model is IMAGE_INVALID at OTA_FINISH")

    # One connection at a time.
    a, b = opened(Client()), opened(Client())
    check(ota_begin(a, APP)[0] == AIRFROG_CMD, "OTA_BEGIN on one connection")
    t, p = ota_begin(b, APP)
    check(error_of(t, p) == UPDATE_IN_PROGRESS, "UPDATE_IN_PROGRESS on another")
    a.sock.close()
    time.sleep(2.5)
    check(ota_begin(b, APP)[0] == AIRFROG_CMD, "closing the connection ends its update")
    b.sock.close()
    time.sleep(2.5)

    # Signatures (Signatures in websocket-protocol.md).
    c = connect()
    t, p = ota_begin(c, APP, "other")
    check(error_of(t, p) == SIGNATURE_INVALID, "firmware signed with another key is SIGNATURE_INVALID")
    t, p = c.command(OTA_BEGIN, struct.pack("<I", len(APP)) + sha(APP) + b"Ed" + bytes(72))
    check(error_of(t, p) == SIGNATURE_INVALID, "a key ID that isn't Airfrog's is SIGNATURE_INVALID")
    t, p = ota_begin(c, APP, None)
    check(error_of(t, p) == NOT_PERMITTED, "unsigned firmware over the station is NOT_PERMITTED")
    start = serial.mark()
    t, p = c.command(OTA_BEGIN, struct.pack("<I", len(APP)) + sha(APP) + qemu_ws.signature(APP[:-1]))
    t, p = ota_write_all(c, APP) if t == AIRFROG_CMD else (t, p)
    t, p = c.command(OTA_FINISH) if t == AIRFROG_CMD else (t, p)
    check(error_of(t, p) == SIGNATURE_INVALID, "a signature of other bytes is SIGNATURE_INVALID at OTA_FINISH")
    check(not serial.seen("Loaded app", start, 3) and c.request(TARGET)[0] == TARGET,
          "and Airfrog doesn't restart")
    c.sock.close()

    # Older firmware fails at the write of its head, except over the access
    # point started with the recovery button.
    older = bytearray(APP)
    older[VERSION_OFFSET:VERSION_OFFSET + VERSION_LEN] = b"0.1.0".ljust(VERSION_LEN, b"\0")
    older = bytes(older)
    c = connect()
    check(ota_begin(c, older)[0] == AIRFROG_CMD, "OTA_BEGIN of older firmware")
    t, p = c.command(OTA_WRITE, struct.pack("<I", 0) + older[:4096])
    check(error_of(t, p) == NOT_PERMITTED, "older firmware is NOT_PERMITTED at the write of its head")
    c.send(AIRFROG_CMD, struct.pack("<HI", OTA_WRITE, 4096) + older[4096:4200])
    check(c.closed_with() == 4000, "the older firmware's update ended")
    button(60000)
    c = opened(ap_client())
    check(ota_begin(c, older, None)[0] == AIRFROG_CMD, "unsigned older firmware begins over the button's access point")
    t, p = c.command(OTA_WRITE, struct.pack("<I", 0) + older[:4096])
    check(t == AIRFROG_CMD, "older firmware's head is written over the button's access point")
    c.sock.close()
    button(0)
    time.sleep(2.5)

    # ESP-IDF's image check fails an image whose SHA-256 the client sent.
    bad = bytearray(APP)
    bad[len(bad) // 2] ^= 0xFF
    c = connect()
    t, p = update(c, bytes(bad))
    check(error_of(t, p) == IMAGE_INVALID, "a damaged image is IMAGE_INVALID at OTA_FINISH")

    # An update that isn't confirmed returns to the previous slot. The update
    # is another image than the one commissioned, so GET_FW_INFO's sha256
    # tells which runs.
    app2 = variant(APP)
    start = serial.mark()
    t0 = time.time()
    t, p = update(c, app2)
    check(t == AIRFROG_CMD and p == b"", f"an update ({len(app2)} bytes, {time.time() - t0:.0f} s)")
    check(c.closed_with() == 1001, "OTA_FINISH closes the connection with 1001")
    check(serial.seen(SLOT_1, start, 30), "Airfrog restarts into ota_1")
    check(serial.seen(WAITING, start, 10), "the new firmware waits for OTA_CONFIRM")
    c = connect()
    check(fw_sha256(c) == sha(app2), "GET_FW_INFO's sha256 is the update's")
    t, p = ota_begin(c, APP)
    check(error_of(t, p) == UPDATE_IN_PROGRESS, "OTA_BEGIN while waiting for OTA_CONFIRM")
    c.sock.close()
    check(serial.seen(SLOT_0, serial.mark(), CONFIRM_S + 30),
          "without OTA_CONFIRM the bootloader returns to ota_0")
    check(not serial.seen(WAITING, serial.mark(), 5), "the previous firmware isn't waiting")
    c = connect()
    check(fw_sha256(c) == sha(APP), "back on the previous firmware, GET_FW_INFO's sha256 is its")

    # A confirmed update stays.
    c = connect()
    start = serial.mark()
    t, p = update(c, app2, "backup")
    check(t == AIRFROG_CMD, "a second update, signed with the backup key")
    c.closed_with()
    check(serial.seen(SLOT_1, start, 30) and serial.seen(WAITING, start, 10), "Airfrog restarts into ota_1")
    c = connect()
    t, p = c.command(OTA_CONFIRM)
    check(t == AIRFROG_CMD and p == b"", "OTA_CONFIRM")
    check(fw_sha256(c) == sha(app2), "after the confirmed update GET_FW_INFO's sha256 is OTA_BEGIN's")
    mark = serial.mark()
    check(not serial.seen("Loaded app", mark, CONFIRM_S + 10), "a confirmed update doesn't restart")
    # The wait outlasted Airfrog's ping timeout, as this client doesn't
    # answer pings while it waits.
    c = connect()
    t, p = ota_begin(c, APP)
    check(t == AIRFROG_CMD, "OTA_BEGIN once confirmed")
    t, p = c.command(OTA_CONFIRM)
    check(t == AIRFROG_CMD, "OTA_CONFIRM when not waiting")
    c.sock.close()


def restart_fields(mode, timeout_ms=0):
    return struct.pack("<HHI", mode, 0, timeout_ms)


def restart_tests(serial):
    c = connect()
    t, p = c.command(RESTART, restart_fields(2))
    check(error_of(t, p) == OUT_OF_RANGE, "RESTART with an unknown mode is OUT_OF_RANGE")
    t, p = c.command(RESTART, restart_fields(0, 600001))
    check(error_of(t, p) == OUT_OF_RANGE, "RESTART with a timeout over 600 s is OUT_OF_RANGE")

    # Graceful fails during an update.
    a = opened(Client())
    ota_begin(a, APP)
    t, p = c.command(RESTART, restart_fields(0))
    check(error_of(t, p) == UPDATE_IN_PROGRESS, "a graceful RESTART during an update is UPDATE_IN_PROGRESS")
    a.sock.close()
    time.sleep(2.5)

    # Graceful waits for the claim to be released.
    t, p = c.request(CLAIM)
    b = opened(Client())
    start = serial.mark()
    t, p = b.command(RESTART, restart_fields(0))
    check(t == AIRFROG_CMD and p == b"", "a graceful RESTART responds first")
    t, p = b.request(CLAIM)
    check(error_of(t, p) == RESTARTING, "CLAIM while a graceful RESTART waits is RESTARTING")
    t, p = b.command(OTA_BEGIN, ota_begin_fields(APP))
    check(error_of(t, p) == RESTARTING, "OTA_BEGIN while a graceful RESTART waits is RESTARTING")
    t, p = b.command(EXT_BEGIN, ext_begin_fields(100, data=bytes(100)))
    check(error_of(t, p) == RESTARTING, "EXT_BEGIN while a graceful RESTART waits is RESTARTING")
    check(not serial.seen("Loaded app", start, 2), "a graceful RESTART waits while the claim is held")
    t0 = time.time()
    t, p = c.request(RELEASE)
    check(c.closed_with() == 1001 and b.closed_with() == 1001 and time.time() - t0 < 3,
          f"releasing the claim closes every connection with 1001 ({time.time() - t0:.1f} s)")
    check(serial.seen("Loaded app", start, 30), "then Airfrog restarts")

    # Graceful's timeout ends the wait.
    c = connect()
    t, p = c.request(CLAIM)
    b = opened(Client())
    start = serial.mark()
    t0 = time.time()
    b.command(RESTART, restart_fields(0, 3000))
    check(c.closed_with() == 1001 and 3 <= time.time() - t0 < 6,
          f"a graceful RESTART's timeout ends the wait ({time.time() - t0:.1f} s)")
    check(serial.seen("Loaded app", start, 30), "Airfrog restarts at the timeout")

    # Immediate, with settings saved before it.
    c = connect()
    saved = struct.pack("<IHHHHIHH", 0, 500, 200, 0, 0, 0, 50, 0)
    t, p = c.command(SET_SETTINGS, saved)
    check(t == AIRFROG_CMD and p == b"", "SET_SETTINGS with rescans off and a threshold of 50 dB")
    t, p = c.request(CLAIM)
    start = serial.mark()
    t, p = c.command(RESTART, restart_fields(1))
    check(t == AIRFROG_CMD and p == b"" and c.closed_with() == 1001,
          "an immediate RESTART with the claim held closes with 1001")
    check(serial.seen("Loaded app", start, 30), "Airfrog restarts at once")

    # A client that doesn't answer its close frame holds the restart back
    # until CLOSE_DELIVERY_MS, 5 s, has passed.
    c = connect()
    quiet = connect()
    quiet.answers_close = False
    start = serial.mark()
    t0 = time.time()
    t, p = c.command(RESTART, restart_fields(1))
    check(t == AIRFROG_CMD and c.closed_with() == 1001 and quiet.closed_with() == 1001,
          "an immediate RESTART closes every session with 1001")
    restarted = serial.seen("Loaded app", start, 30)
    waited = time.time() - t0
    check(restarted and 4.5 <= waited < 15,
          f"Airfrog restarts once the limit passes for a client that doesn't answer ({waited:.1f} s)")
    c = connect()
    t, p = c.command(GET_SETTINGS)
    check(p[:10] == saved[:10] and p[12:] == saved[12:], "the settings are kept across the restart")
    image, meta = package("qemu-test-1.0.0")
    t, p = c.command(GET_EXTENSIONS)
    check(t == AIRFROG_CMD and extensions_of(p) == [(TAB | UNSIGNED, 0, 0, header_of(image))],
          "the extension installed over serial is kept across restarts and updates")
    t, p = c.command(GET_EXTENSION_METADATA, text(b"qemu-test"))
    check(p == meta, "its metadata is kept")
    c.command(SET_SETTINGS, SETTINGS_DEFAULT)


def main():
    serial = SerialClient(SERIAL_PORT)
    check(serial.seen(SLOT_0, 0, 60), "the commissioned firmware boots from ota_0")
    # The UART driver empties the UART's receive buffer as Airfrog starts, so
    # a request sent before then is lost.
    serial.hello(30)
    t, p = serial.command(GET_HOSTNAME)
    qemu_ws.HOST = qemu_ws.texts_of(p)[0]
    t, p = serial.command(qemu_ws.s.CMD_GET_FW_INFO)
    check(p is not None and p[12:44] == sha(APP), "GET_FW_INFO's sha256 over serial is the commissioned app's")
    serial_tests(serial)
    led_serial_tests(serial)
    ota_tests(serial)
    restart_tests(serial)
    print(f"{qemu_ws.failures} failed")
    return 1 if qemu_ws.failures else 0


if __name__ == "__main__":
    sys.exit(main())
