# Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
#
# MIT License

"""Tests Airfrog's HTTP server and AWP against firmware in QEMU.

Usage: qemu_ws.py <port> <serial-port> [--restarted]

port is the host port QEMU forwards to Airfrog's port 80. serial-port is the TCP
port of QEMU's serial port. The firmware is
built with swdhost's simulated RP2350 as its target, which starts in its
bootloader with erased flash. Airfrog's J1-4 and J1-6 reset it, into its
bootloader when J1-6 is low. It doesn't have an I2C device, so a firmware's
own protocol never responds.

The extension packages in test/extensions/ are from `airfrog-ext package`.
qemu-test and qemu-other have a UI and no WASM module. qemu-module,
qemu-idle and qemu-import have the WASM module from test/modules/, which
test/modules/build.sh builds.

The first run leaves qemu-module installed. --restarted is the run after
QEMU has been stopped and started again on the same flash.

AIRFROG_SDKCONFIG is the firmware build's sdkconfig. GET_HW_INFO's PSRAM is
checked against its CONFIG_SPIRAM and its chip against its CONFIG_IDF_TARGET.
AIRFROG_MODEL is the model's number, which GET_HW_INFO's model is checked
against. AIRFROG_APP is the app Airfrog runs, whose SHA-256 GET_FW_INFO
returns. AIRFROG_KEYS and AIRFROG_MANIFEST are the release keys and the
Airfrog manifest's address the firmware is built with, which HELLO is
checked against. Images are signed with test/make_keys.py's test keys.

QEMU doesn't have WiFi or the recovery button, so the firmware's test routes
/qemu-ap and /qemu-button stand in for them (apps/airfrog/main/server.c).
"""

import base64
import contextlib
import errno
import hashlib
import hmac
import io
import os
import random
import re
import socket
import struct
import subprocess
import sys
import threading
import time
import zipfile

V2 = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
sys.path.insert(0, os.path.join(V2, "ci"))
import awp as s  # noqa: E402
from awp import EXTENSIONS_MAX  # noqa: E402
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import make_keys  # noqa: E402
import net_servers  # noqa: E402

PORT = int(sys.argv[1])


def spiram():
    """Whether AIRFROG_SDKCONFIG turns PSRAM on."""
    with open(os.environ["AIRFROG_SDKCONFIG"]) as f:
        return "CONFIG_SPIRAM=y\n" in f.read()


def build_chip():
    """GET_HW_INFO's chip of the build AIRFROG_SDKCONFIG is for, from its ESP-IDF target."""
    with open(os.environ["AIRFROG_SDKCONFIG"]) as f:
        target, = re.findall(r'^CONFIG_IDF_TARGET="(.*)"$', f.read(), re.M)
    return s.CHIPS[target]


def other_model(model):
    """The number of a released model other than model."""
    return next(n for n in sorted(s.MODEL_CHIPS) if n != model)

SERIAL_PORT = int(sys.argv[2]) if __name__ == "__main__" else None
RESTARTED = sys.argv[3:] == ["--restarted"]
IP = "10.0.2.15"
# Airfrog's hostname, airfrog-xxxx from its MAC address. find_host() reads it.
# Until then a Client uses IP as Host.
HOST = None

HELLO, LOGIN, TARGET, ERROR, IDENTIFY = s.HELLO, s.LOGIN, s.TARGET, s.ERROR, s.IDENTIFY
RESPONSE = s.HEADER_RESPONSE
AIRFROG_CMD, CLAIM, RELEASE, TARGET_CMD = s.AIRFROG_CMD, s.CLAIM, s.RELEASE, s.TARGET_CMD
EXT_CMD, EXT_NOTIFY = s.EXT_CMD, s.EXT_NOTIFY
# AIRFROG_CMD commands and ERROR codes without their schema prefix.
globals().update({n[len("CMD_"):]: v for n, v in vars(s).items() if n.startswith("CMD_")})
globals().update({n[len("ERROR_"):]: v for n, v in vars(s).items()
                  if n.startswith("ERROR_") and isinstance(v, int)})
TAB, UNSIGNED = s.EXT_TAB, s.EXT_UNSIGNED
STATION, SERIAL_INTERFACE, AP, AP_FIRST_SETUP, AP_BUTTON = (
    s.INTERFACE_STATION, s.INTERFACE_SERIAL, s.INTERFACE_AP, s.INTERFACE_AP_FIRST_SETUP, s.INTERFACE_AP_BUTTON)
NO_MODULE, RUNNING, STOPPED, NOT_STARTED = s.WASM_NO_MODULE, s.WASM_RUNNING, s.WASM_STOPPED, s.WASM_NOT_STARTED
TIMED_OUT, CRASHED, NOT_ENOUGH_MEMORY = \
    s.WASM_REASON_TIMED_OUT, s.WASM_REASON_CRASHED, s.WASM_REASON_NOT_ENOUGH_MEMORY
OTHER_WAMR_VERSION, STOPPED_BY_EXTENSION, INCOMPATIBLE_FIRMWARE = \
    s.WASM_REASON_OTHER_WAMR_VERSION, s.WASM_REASON_STOPPED_BY_EXTENSION, s.WASM_REASON_INCOMPATIBLE_FIRMWARE
WAMR = tuple(int(v) for v in open(os.path.join(V2, "wamr", "version")).read().split("."))
EXTENSIONS_SIZE = next(int(f[4], 0) for f in (line.replace(" ", "").split(",") for line in
                                              open(os.path.join(V2, "partitions.csv")))
                       if f[0] == "extensions")
RESET, SWD_MEMORY, PICOBOOT_RP2350_SWD, GPIO = s.SVC_RESET, s.SVC_SWD_MEMORY, s.SVC_PICOBOOT_RP2350_SWD, s.SVC_GPIO
ONEROM, ONEROM_LAB = s.FW_ONE_ROM, s.FW_ONE_ROM_LAB


def c_values(path, pattern, known=None):
    """The integer values of the names matching pattern in a C file, as
    NAME = value or #define NAME value. A value may be -AF_ERR_X, a schema
    constant AF_X or a name in known."""
    out = {}
    text = open(path).read()
    found = re.findall(r"^\s*(" + pattern + r")\s*=\s*(-?\s*\w+)", text, re.M)
    found += re.findall(r"^#define\s+(" + pattern + r")\s+(\S+)", text, re.M)
    for name, value in found:
        value = value.replace(" ", "")
        neg = value.startswith("-")
        value = value.lstrip("-").rstrip("u")
        if value.startswith("AF_ERR_"):
            v = vars(s)["ERROR_" + value[len("AF_ERR_"):]]
        elif value in (known or {}):
            v = known[value]
        elif value.startswith("AF_"):
            v = vars(s)[value[len("AF_"):]]
        else:
            v = int(value, 0)
        out.setdefault(name, -v if neg else v)
    return out


# The WASM API's result codes, socket events and sizes from airfrog_ext.h, the
# socket limits from net.h, and the connect and handshake time limits from
# api_net.c. Its lookup limit is an expression of lwIP's settings.
API = c_values(os.path.join(V2, "components", "extensions", "include", "airfrog_ext.h"),
               r"AFX_ERR_[A-Z_]+|AFX_SOCKET_[A-Z]+|AFX_UDP_DATAGRAM_MAX|AFX_TRANSFER_MAX")
globals().update({n[len("AFX_"):]: v for n, v in API.items() if n.startswith("AFX_ERR_")})
globals().update({n[len("AFX_"):]: v for n, v in API.items() if n.startswith("AFX_SOCKET_")})
TRANSFER_MAX, UDP_DATAGRAM_MAX = API["AFX_TRANSFER_MAX"], API["AFX_UDP_DATAGRAM_MAX"]
NET = c_values(os.path.join(V2, "components", "extensions", "net.h"),
               r"AF_NET_SOCKETS|AF_NET_TLS|AF_NET_TX_MAX", API)
NET_SOCKETS, NET_TLS, NET_TX_MAX = NET["AF_NET_SOCKETS"], NET["AF_NET_TLS"], NET["AF_NET_TX_MAX"]
NET_MS = c_values(os.path.join(V2, "components", "extensions", "api_net.c"), r"CONNECT_MS|HANDSHAKE_MS")
# The callback time limit, the log lines that can wait, how long Airfrog
# leaves an HTTP connection for the client to close, and the period of the
# server's ping(), which closes it.
CALL_LIMIT_MS = c_values(os.path.join(V2, "components", "extensions", "runtime.c"),
                         r"CALL_LIMIT_MS")["CALL_LIMIT_MS"]
LOG_QUEUE_MAX = c_values(os.path.join(V2, "components", "extensions", "api_module.c"),
                         r"LOG_QUEUE_MAX")["LOG_QUEUE_MAX"]
CLOSE_AFTER_MS = c_values(os.path.join(V2, "components", "web", "web.c"), r"CLOSE_AFTER_MS")["CLOSE_AFTER_MS"]
CLOSE_WAIT_MS = c_values(os.path.join(V2, "apps", "airfrog", "main", "server.c"),
                         r"CLOSE_WAIT_MS")["CLOSE_WAIT_MS"]
FLASH = 0x10000000
# The simulated RP2350 in its bootloader: SWD responds, with debug, memory,
# Secure state and Secure access.
BOOTSEL_SWD = 0x3F
RP2350_TARGETID = 0x00040927

failures = 0


def check(cond, what):
    global failures
    print(("ok   " if cond else "FAIL ") + what)
    if not cond:
        failures += 1


# Airfrog doesn't answer a new connection from the port of one it closed in the
# last 2 minutes, so each connection to PORT has its own source port. These are
# below Linux's and macOS's ephemeral ports.
SOURCE_PORTS = iter(range(20000, 32768))


def connect(timeout):
    for port in SOURCE_PORTS:
        try:
            return socket.create_connection(("127.0.0.1", PORT), timeout=timeout,
                                            source_address=("127.0.0.1", port))
        except OSError as e:
            if e.errno != errno.EADDRINUSE:
                raise
    raise RuntimeError("every source port in SOURCE_PORTS is used")


def http(request, timeout=10):
    s = connect(timeout)
    s.sendall(request.encode())
    data = b""
    while b"\r\n\r\n" not in data:
        chunk = s.recv(4096)
        if not chunk:
            break
        data += chunk
    return s, data


def headers_of(request):
    s, data = http(request)
    s.close()
    return data.split(b"\r\n\r\n")[0].decode().lower()


def status_of(request):
    s, data = http(request)
    s.close()
    return int(data.split(b" ")[1])


class Closed(Exception):
    def __init__(self, code, reason=b""):
        super().__init__(code)
        self.code = code
        self.reason = reason


class Target:
    """TARGET's payload."""

    def __init__(self, p):
        self.state, self.swd, self.targetid, self.firmware, self.fw_flags = \
            struct.unpack("<HHIIH", p[:14])
        n = struct.unpack("<H", p[14:16])[0]
        self.services = [struct.unpack("<HH", p[16 + i:20 + i]) for i in range(0, n, 4)]
        self.length_ok = len(p) == 16 + n


class Client:
    def __init__(self, host=None, origin=None, protocol="airfrog-v1", timeout=10):
        key = base64.b64encode(os.urandom(16)).decode()
        req = (f"GET /api/ws HTTP/1.1\r\nHost: {host or HOST or IP}\r\nUpgrade: websocket\r\n"
               f"Connection: Upgrade\r\nSec-WebSocket-Key: {key}\r\n"
               f"Sec-WebSocket-Version: 13\r\n")
        if protocol:
            req += f"Sec-WebSocket-Protocol: {protocol}\r\n"
        if origin:
            req += f"Origin: {origin}\r\n"
        self.answers_close = True
        self.sock, data = http(req + "\r\n", timeout)
        head, _, self.buf = data.partition(b"\r\n\r\n")
        self.status = int(head.split(b" ")[1])
        self.headers = head.decode()
        self.tx = 0
        self.rx = 0
        self.session = None
        self.rx_signed = False
        self.target = None
        # EXT_NOTIFY payloads received in request().
        self.notes = []

    def _read(self, n):
        while len(self.buf) < n:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise Closed(None)
            self.buf += chunk
        out, self.buf = self.buf[:n], self.buf[n:]
        return out

    def frame(self):
        b0, b1 = self._read(2)
        n = b1 & 0x7F
        if n == 126:
            n = struct.unpack(">H", self._read(2))[0]
        elif n == 127:
            n = struct.unpack(">Q", self._read(8))[0]
        return b0 & 0x0F, self._read(n)

    def send_frame(self, opcode, payload):
        mask = os.urandom(4)
        n = len(payload)
        if n < 126:
            head = struct.pack("!BB", 0x80 | opcode, 0x80 | n)
        elif n < 65536:
            head = struct.pack("!BBH", 0x80 | opcode, 0x80 | 126, n)
        else:
            head = struct.pack("!BBQ", 0x80 | opcode, 0x80 | 127, n)
        masked = bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
        self.sock.sendall(head + mask + masked)

    def recv(self, deadline=None):
        """The next message, answering pings on the way. socket.timeout when
        none arrives by deadline."""
        while True:
            if deadline is not None:
                if deadline <= time.time():
                    raise socket.timeout
                self.sock.settimeout(deadline - time.time())
            op, data = self.frame()
            if op == 0x9:
                self.send_frame(0xA, data)
                continue
            if op == 0x8:
                # Answered as a browser does, RFC 6455 section 5.5.1.
                if self.answers_close:
                    try:
                        self.send_frame(0x8, data[:2])
                    except OSError:
                        pass
                raise Closed(struct.unpack(">H", data[:2])[0] if len(data) >= 2 else None, data[2:])
            self.rx += 1
            msg_type, self.flags, counter = struct.unpack("<HH4xQ", data[:16])
            want = bytes(32)
            if self.rx_signed:
                want = hmac.new(self.session, b"\x01" + data[:16] + data[48:], hashlib.sha256).digest()
            if counter != self.rx or data[16:48] != want:
                raise AssertionError("bad counter or hmac from Airfrog")
            if msg_type == TARGET:
                self.target = Target(data[48:])
            return msg_type, data[48:]

    def send(self, msg_type, payload=b"", signed=None, counter=None):
        self.tx += 1
        head = struct.pack("<H6xQ", msg_type, self.tx if counter is None else counter)
        mac = bytes(32)
        if self.session and (signed is None or signed):
            mac = hmac.new(self.session, b"\x00" + head + payload, hashlib.sha256).digest()
        self.send_frame(0x2, head + mac + payload)

    def request(self, msg_type, payload=b""):
        """Sends a request and returns its response. TARGET messages before
        the response update self.target, and EXT_NOTIFY messages go to
        self.notes."""
        self.send(msg_type, payload)
        while True:
            t, p = self.recv()
            if not self.flags & RESPONSE:
                if t == EXT_NOTIFY:
                    self.notes.append(p)
                elif t != TARGET:
                    raise AssertionError(f"unsolicited message type {t:#x} from Airfrog")
                continue
            return t, p

    def command(self, cmd, fields=b""):
        return self.request(AIRFROG_CMD, struct.pack("<H", cmd) + fields)

    def target_cmd(self, service, op, fields=b""):
        return self.request(TARGET_CMD, struct.pack("<HH", service, op) + fields)

    def closed_with(self, timeout=15):
        """The close code, or None when Airfrog doesn't close the connection
        within timeout seconds."""
        deadline = time.time() + timeout
        try:
            while True:
                self.recv(deadline)
        except Closed as e:
            self.close_reason = e.reason
            return e.code
        except (ConnectionError, socket.timeout, ValueError):
            pass
        finally:
            self.sock.settimeout(10)
        return None


def error_of(t, p):
    return struct.unpack("<H", p[:2])[0] if t == ERROR else None


def images_of(p):
    """GET_FW_INFO's factory_version, factory_commit and bootloader_commit, or
    None when the response doesn't end with them."""
    try:
        n, = struct.unpack_from("<H", p, s.FW_INFO_HEAD)
        at = s.FW_INFO_HEAD + 2 + n
        version = tuple(p[at:at + 3])
        at += 3
        commits = []
        for _ in range(2):
            n, = struct.unpack_from("<H", p, at)
            commits.append(p[at + 2:at + 2 + n].decode())
            at += 2 + n
    except struct.error:
        return None
    return (version, *commits) if at == len(p) else None


def factory_built():
    """The factory app's version, from apps/factory/version, and HEAD's
    abbreviated commit, which the build writes into it and the bootloader."""
    with open(os.path.join(V2, "apps", "factory", "version")) as f:
        version = tuple(int(n) for n in f.read().strip().split("."))
    commit = subprocess.run(["git", "-C", V2, "rev-parse", "--short", "HEAD"], capture_output=True,
                            text=True, check=True).stdout.strip()
    return version, commit


def text(b):
    return struct.pack("<H", len(b)) + b


def texts_of(p):
    """The Text fields filling p."""
    out, pos = [], 0
    while pos < len(p):
        n, = struct.unpack("<H", p[pos:pos + 2])
        out.append(p[pos + 2:pos + 2 + n].decode())
        pos += 2 + n
    return out


def entries_of(p):
    """The list entries filling p, each without its 2-byte length."""
    out, pos = [], 0
    while pos < len(p):
        n, = struct.unpack("<H", p[pos:pos + 2])
        out.append(p[pos + 2:pos + 2 + n])
        pos += 2 + n
    return out


def boards_of(p):
    """GET_BOARDS's entries as (board, target, name), or None when the count
    doesn't match the entries."""
    count, = struct.unpack("<H", p[:2])
    entries = []
    for e in entries_of(p[2:]):
        board, = struct.unpack("<I", e[:4])
        entries.append((board, *texts_of(e[4:])))
    return entries if len(entries) == count else None


def package(name):
    """The extension image and metadata in test/extensions/NAME.afx."""
    path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "extensions", name + ".afx")
    with zipfile.ZipFile(path) as z:
        return z.read("images/model-0-wamr-0.0.0.bin"), z.read("extension-meta.json")


def header_of(image):
    """An extension image's header, with its name."""
    return image[:30 + struct.unpack("<H", image[28:30])[0]]


def ui_image(name, version=b"1.0.0"):
    """An extension image without a WASM module. Airfrog reads only its
    header."""
    meta = b'{"name": "%s", "version": "%s"}' % (name, version)
    head = 30 + len(name)
    return (b"AFXI" + bytes(8) + struct.pack("<IIII", head, len(meta), head + len(meta), 0) +
            text(name) + meta)


def signature(data, key="release"):
    """OTA_BEGIN's and EXT_BEGIN's signature of data by a test key, or 74 zero
    bytes without one."""
    return make_keys.signature(key, data) if key else bytes(s.SIGNATURE_LEN)


def ext_begin_fields(size, digest=bytes(32), flags=0, data=b"", key="release"):
    """EXT_BEGIN's fields, with key's signature of data."""
    return struct.pack("<I", size) + digest + struct.pack("<HH", flags, 0) + signature(data, key)


def ext_install(c, image, flags=0, digest=None, key="release"):
    """EXT_BEGIN, EXT_WRITE and EXT_FINISH, with image signed by key, or
    unsigned when key is None. Returns the first failure, or EXT_FINISH's
    response."""
    digest = digest or hashlib.sha256(image).digest()
    t, p = c.command(EXT_BEGIN, ext_begin_fields(len(image), digest, flags, image, key))
    for o in range(0, len(image), 4096):
        if t != AIRFROG_CMD:
            return t, p
        t, p = c.command(EXT_WRITE, struct.pack("<I", o) + image[o:o + 4096])
    return c.command(EXT_FINISH) if t == AIRFROG_CMD else (t, p)


def extensions_of(p):
    """GET_EXTENSIONS's entries as (flags, wasm_state, wasm_reason, header),
    or None when the count or a length doesn't match."""
    count, = struct.unpack("<H", p[:2])
    entries = []
    for e in entries_of(p[2:]):
        flags, state, reason, n = struct.unpack("<HHHH", e[:8])
        header = e[8:]
        if not n == len(header) == len(header_of(header)):
            return None
        entries.append((flags, state, reason, header))
    return entries if len(entries) == count else None


def set_extensions_fields(entries):
    """SET_EXTENSIONS's fields for (flags, name) entries."""
    out = struct.pack("<H", len(entries))
    for flags, name in entries:
        entry = struct.pack("<HH", flags, 0) + text(name)
        out += struct.pack("<H", len(entry)) + entry
    return out


def set_extensions(c, entries):
    """SET_EXTENSIONS with (flags, name) entries."""
    return c.command(SET_EXTENSIONS, set_extensions_fields(entries))


SETTINGS_RECOVERY = struct.pack("<IHHHHIHH", 0, 0xFFFF, 1000, 1, 0, 3600, 10, 0)
SETTINGS_DEFAULT = struct.pack("<IHHHHIHH", 0, 0xFFFF, 1000, 0, 0, 3600, 10, 0)


def ota_begin_fields(data, key="release"):
    """OTA_BEGIN's fields for data, with key's signature."""
    return struct.pack("<I", len(data)) + hashlib.sha256(data).digest() + signature(data, key)


def logged_in(c, k):
    """Logs a new connection in with K and reads its TARGET."""
    h = hello(c)
    assert login(c, h, k)
    t, _ = c.recv()
    assert t == TARGET
    return c


def rights(c, where, recovery, unsigned, ap):
    """Checks the Interfaces table's rows over connection c, which ends closed. recovery: RECOVERY
    turns on. unsigned: unsigned extensions and firmware install. ap:
    SET_WIFI_AP works."""
    v1, _ = package("qemu-test-1.0.0")
    t, p = c.command(SET_SETTINGS, SETTINGS_RECOVERY)
    check(t == AIRFROG_CMD if recovery else error_of(t, p) == NOT_PERMITTED,
          f"RECOVERY on {where}: {'yes' if recovery else 'NOT_PERMITTED'}")
    t, p = c.command(SET_SETTINGS, SETTINGS_DEFAULT)
    check(t == AIRFROG_CMD, f"RECOVERY off {where}")
    t, p = ext_install(c, v1, key=None)
    check(t == AIRFROG_CMD if unsigned else error_of(t, p) == NOT_PERMITTED,
          f"an unsigned extension {where}: {'installs' if unsigned else 'NOT_PERMITTED'}")
    if unsigned:
        t, p = c.command(GET_EXTENSIONS)
        check(extensions_of(p) == [(UNSIGNED, 0, 0, header_of(v1))], f"GET_EXTENSIONS's UNSIGNED {where}")
    t, p = ext_install(c, v1)
    check(t == AIRFROG_CMD, f"a signed extension installs {where}")
    t, p = c.command(GET_EXTENSIONS)
    check(extensions_of(p) == [(0, 0, 0, header_of(v1))], f"a signed update clears UNSIGNED {where}")
    c.command(EXT_REMOVE, text(b"qemu-test"))
    for key, code, what in (("other", SIGNATURE_INVALID, "another key"), ("backup", 0, "the backup key")):
        t, p = ext_install(c, v1, key=key)
        check(error_of(t, p) == code if code else t == AIRFROG_CMD, f"an extension signed with {what} {where}")
    c.command(EXT_REMOVE, text(b"qemu-test"))
    image = os.urandom(1000)
    t, p = c.command(OTA_BEGIN, ota_begin_fields(image, None))
    check(t == AIRFROG_CMD if unsigned else error_of(t, p) == NOT_PERMITTED,
          f"unsigned firmware {where}: {'begins' if unsigned else 'NOT_PERMITTED'}")
    t, p = c.command(OTA_BEGIN, ota_begin_fields(image, "other"))
    check(error_of(t, p) == SIGNATURE_INVALID, f"firmware signed with another key {where} is SIGNATURE_INVALID")
    t, p = c.command(OTA_BEGIN, ota_begin_fields(image))
    check(t == AIRFROG_CMD, f"signed firmware begins {where}")
    t, p = c.command(SET_WIFI_AP, text(b"airfrog-test") + text(b"testpass1"))
    if ap:
        check(t == AIRFROG_CMD and c.closed_with() == 4006,
              f"SET_WIFI_AP {where}, then the connection closes with 4006")
    else:
        check(error_of(t, p) == NOT_PERMITTED, f"SET_WIFI_AP {where} is NOT_PERMITTED")
    # Closing the connection ends its firmware update.
    c.sock.close()
    time.sleep(0.5)


def interface_tests():
    """What each interface allows (Interfaces in websocket-protocol.md), with the access
    point and the recovery button from the firmware's test routes. Airfrog
    starts without a password or a saved network, and ends with a saved
    network and without a password."""
    k1 = hashlib.pbkdf2_hmac("sha256", b"First1pass", b"1" * 16, 100000)
    k2 = hashlib.pbkdf2_hmac("sha256", b"Second2pass", b"2" * 16, 100000)
    k3 = hashlib.pbkdf2_hmac("sha256", b"Third3pass", b"3" * 16, 100000)
    sta = bytes(20) + text(b"home") + text(b"homepass")
    rights(opened(Client()), "over the station", recovery=False, unsigned=False, ap=False)

    # AP mode without a password or a saved network: first setup.
    check(qemu_route("/qemu-ap?mode=1"), "AP mode starts")
    station = opened(Client())
    a = ap_client()
    check(hello(a)["interface"] == AP_FIRST_SETUP, "HELLO over the access point during first setup")
    a.recv()
    t, p = a.command(SET_WIFI_STA, sta)
    check(error_of(t, p) == NOT_PERMITTED, "SET_WIFI_STA without a password during first setup is NOT_PERMITTED")
    rights(a, "during first setup", recovery=True, unsigned=False, ap=True)
    t, p = station.request(TARGET)
    check(t == TARGET, "SET_WIFI_AP doesn't close a connection over the station")
    t, p = station.command(GET_WIFI_AP)
    check(p[24:] == text(b"airfrog-test"), "GET_WIFI_AP's SSID is SET_WIFI_AP's")
    a = opened(ap_client())
    t, p = a.command(SET_PASSWORD, k1 + b"1" * 16)
    check(t == AIRFROG_CMD and a.closed_with() == 4003 and station.closed_with() == 4003,
          "SET_PASSWORD during first setup")
    a = ap_client()
    h = hello(a)
    check(h["interface"] == AP_FIRST_SETUP and h["flags"] == 1, "first setup continues once a password is set")
    a.send(AIRFROG_CMD, struct.pack("<H", SET_PASSWORD) + k2 + b"2" * 16)
    check(a.closed_with() == 4000, "SET_PASSWORD before LOGIN during first setup closes with 4000")
    a = logged_in(ap_client(), k1)
    t, p = a.command(SET_SETTINGS, SETTINGS_RECOVERY)
    check(t == AIRFROG_CMD, "RECOVERY on during first setup, logged in")
    a.command(SET_SETTINGS, SETTINGS_DEFAULT)
    t, p = a.command(SET_WIFI_STA, sta)
    check(t == AIRFROG_CMD and a.closed_with() == 4006, "SET_WIFI_STA during first setup once a password is set")
    # Airfrog waits up to 5 s for every closed session to answer, and closes a
    # session opened meanwhile.
    time.sleep(5.5)

    # First setup has ended.
    a = ap_client()
    check(hello(a)["interface"] == AP, "HELLO over the access point after SET_WIFI_STA")
    a.sock.close()
    a = logged_in(ap_client(), k1)
    rights(a, "over the access point", recovery=False, unsigned=False, ap=True)

    # The recovery button.
    button(30000)
    b = ap_client()
    check(hello(b)["interface"] == AP_BUTTON, "HELLO over the access point started with the recovery button")
    t, p = b.command(SET_PASSWORD, k2 + b"2" * 16)
    check(t == AIRFROG_CMD and b.closed_with() == 4003,
          "SET_PASSWORD before LOGIN over the access point started with the recovery button")
    b = ap_client()
    hb = hello(b)
    check(login(b, hb, k2), "LOGIN with the password set without logging in")
    b.recv()
    rights(b, "over the access point started with the recovery button", recovery=True, unsigned=True, ap=True)
    b = Client()
    hello(b)
    b.send(AIRFROG_CMD, struct.pack("<H", SET_PASSWORD) + k3 + b"3" * 16)
    check(b.closed_with() == 4000, "SET_PASSWORD before LOGIN over the station closes with 4000")

    # The interface is checked at every request.
    button(0)
    time.sleep(1.5)
    x = logged_in(ap_client(), k2)
    t, p = x.command(SET_SETTINGS, SETTINGS_RECOVERY)
    check(error_of(t, p) == NOT_PERMITTED, "RECOVERY on over the access point once the button's time ends")
    button(30000)
    t, p = x.command(SET_SETTINGS, SETTINGS_RECOVERY)
    check(t == AIRFROG_CMD, "RECOVERY on over the same connection once the button is pressed")
    x.command(SET_SETTINGS, SETTINGS_DEFAULT)
    x.sock.close()

    # An install that started during the button's time keeps its rights for
    # its writes and finish. A firmware update then ends 10 s after its last
    # OTA_BEGIN or OTA_WRITE.
    button(4000)
    y = logged_in(ap_client(), k2)
    v1, _ = package("qemu-test-1.0.0")
    image = os.urandom(1000)
    t, p = y.command(EXT_BEGIN, ext_begin_fields(len(v1), hashlib.sha256(v1).digest(), key=None))
    check(t == AIRFROG_CMD, "an unsigned extension install begins during the button's time")
    t, p = y.command(OTA_BEGIN, ota_begin_fields(image, None))
    check(t == AIRFROG_CMD, "unsigned firmware begins during the button's time")
    time.sleep(5)
    t, p = y.command(SET_SETTINGS, SETTINGS_RECOVERY)
    check(error_of(t, p) == NOT_PERMITTED, "the connection's other rights end with the button's time")
    t, p = y.command(EXT_WRITE, struct.pack("<I", 0) + v1)
    t2, p2 = y.command(EXT_FINISH) if t == AIRFROG_CMD else (t, p)
    check(t2 == AIRFROG_CMD, "the extension install finishes after the button's time")
    t, p = y.command(OTA_WRITE, struct.pack("<I", 0) + image[:100])
    check(t == AIRFROG_CMD, "the firmware update continues after the button's time")
    t, p = y.command(EXT_REMOVE, text(b"qemu-test"))
    time.sleep(10.5)
    y.send(AIRFROG_CMD, struct.pack("<HI", OTA_WRITE, 100) + image[100:200])
    check(y.closed_with() == 4000, "an OTA_WRITE 10.5 s after the last one closes with 4000: the update ended")
    a = ap_client()
    check(hello(a)["interface"] == AP, "HELLO over the access point after the button's time")
    a.sock.close()

    # A logged-in client encrypts SET_PASSWORD's key.
    c = logged_in(Client(), k2)
    t, p = c.command(SET_PASSWORD, password_fields(k3, b"3" * 16, c.session))
    check(t == AIRFROG_CMD and c.closed_with() == 4003, "SET_PASSWORD, encrypted, from a logged-in client")
    c = Client()
    hc = hello(c)
    check(hc["salt"] == b"3" * 16 and login(c, hc, k3), "LOGIN with the password set encrypted")
    c.recv()
    t, p = c.command(SET_PASSWORD, password_fields(bytes(32), bytes(16), c.session))
    check(t == AIRFROG_CMD and c.closed_with() == 4003, "SET_PASSWORD removes the password, encrypted")
    c = Client()
    check(hello(c)["flags"] == 0, "no password")
    c.recv()
    t, p = c.command(SET_WIFI_STA, sta)
    check(t == AIRFROG_CMD and c.closed_with() == 4006, "SET_WIFI_STA without a password over the station")
    time.sleep(5.5)

    # AP mode with a saved network isn't first setup.
    check(qemu_route("/qemu-ap?mode=0") and qemu_route("/qemu-ap?mode=1"), "AP mode ends and starts again")
    a = ap_client()
    check(hello(a)["interface"] == AP, "HELLO over the access point with a saved network")
    a.sock.close()
    qemu_route("/qemu-ap?mode=0")


def heap(below):
    """Fills the heap until no free block has below bytes, or with 0 frees it."""
    sock, data = http(f"GET /qemu-heap?below={below} HTTP/1.1\r\nHost: {HOST or IP}\r\n\r\n")
    head, _, body = data.partition(b"\r\n\r\n")
    length = int(re.search(rb"(?i)\r\ncontent-length: *(\d+)", head).group(1))
    while len(body) < length:
        body += sock.recv(64)
    sock.close()
    print(f"     heap below {below}: largest {int(body)}")
    # Under 1700 bytes, QEMU's network card can't receive.
    assert not below or 1700 <= int(body) < below, "the heap fill missed"


def memory_tests():
    log = SerialLog()
    other, c = opened(Client()), Client()
    size = hello(c)["max"]
    c.recv()
    start = log.mark()
    heap(size)
    # A masked binary frame of the longest request. The mask and the payload are
    # zeroes, so any of it read as a frame's header isn't masked.
    c.sock.sendall(struct.pack("!BBH", 0x82, 0xFE, size) + bytes(4 + size))
    c.answers_close = False
    code = c.closed_with()
    check(code == s.CLOSE_INTERNAL_ERROR, f"a request there isn't memory for closes with 1011 ({code})")
    c.send_frame(0x8, struct.pack(">H", 1011))
    # Sooner than ping() ends the socket of a closing session.
    c.sock.settimeout(0.8 * CLOSE_WAIT_MS / 1000)
    try:
        rest = c.sock.recv(4096)
    except OSError as e:
        rest = e
    check(rest == b"" and not log.has(b"not properly masked", 1, start),
          "the request is read and discarded, and the close handshake completes")
    c.sock.close()
    t, _ = other.request(TARGET)
    check(t == TARGET, "the other session stays open")
    heap(0)

    # An unmasked frame's header, which ESP-IDF fails to receive.
    c = opened(Client())
    begun = time.time()
    c.sock.sendall(b"\x82\x05")
    c.sock.settimeout(5)
    try:
        while c.sock.recv(4096):
            pass
        ended = time.time() - begun
    except ConnectionError:
        ended = time.time() - begun
    except socket.timeout:
        ended = None
    # Sooner than ping() ends the socket of a closing session.
    check(ended is not None and ended < 0.8 * CLOSE_WAIT_MS / 1000,
          "a receive error closes the socket at once "
          f"({'not closed' if ended is None else f'{ended:.2f} s'})")
    c.sock.close()
    other.sock.close()
    log.close()

    # A target command requires little more memory than its request and its
    # response. The request is 4,156 bytes and the response 4,144.
    c = opened(Client())
    assert identified(c)
    t, _ = c.request(CLAIM)
    assert t == CLAIM
    ram = 0x20000000
    data = bytes((i * 7) & 0xFF for i in range(4096))
    read = struct.pack("<IIHH", ram, 4096, 4, 0)
    heap(6000)
    t, p = c.target_cmd(SWD_MEMORY, 2, struct.pack("<IHH", ram, 4, 0) + data)
    check(t == TARGET_CMD, f"a 4 KB WRITE runs when no free block has 6,000 bytes ({error_of(t, p)})")
    t, p = c.target_cmd(SWD_MEMORY, 1, read)
    check(t == TARGET_CMD and p == data, f"a 4 KB READ runs when no free block has 6,000 bytes ({error_of(t, p)})")
    heap(4096)
    t, p = c.target_cmd(SWD_MEMORY, 1, read)
    check(error_of(t, p) == INTERNAL_ERROR,
          f"a READ there isn't memory for fails with INTERNAL_ERROR ({error_of(t, p)})")
    heap(0)
    t, p = c.target_cmd(SWD_MEMORY, 1, read)
    check(t == TARGET_CMD and p == data, "the same READ then succeeds on the same connection")
    c.sock.close()


LOW_MEMORY = c_values(os.path.join(V2, "apps", "airfrog", "main", "low_memory.c"),
                      r"LOW_BYTES|VERY_LOW_BYTES|STALL_MS")
# qemu_drop_t.
DROP_NONE, DROP_ALL, DROP_ACKS, DROP_SLOW = 0, 1, 2, 3
LOW = (LOW_MEMORY["LOW_BYTES"] + LOW_MEMORY["VERY_LOW_BYTES"]) // 2
VERY_LOW = LOW_MEMORY["VERY_LOW_BYTES"] // 2
# The firmware's log when it ends stalled connections, and when it frees what
# lwIP keeps of closed ones.
ENDED = b"stalled connections"
FREED = b"closed connections"


def free_ram(size):
    """Has the firmware act on size bytes of free RAM, or with 0 on the real
    figure."""
    assert qemu_route(f"/qemu-free?bytes={size}")


def drop(sock, mode):
    """Drops what the firmware receives from sock, which can be a list of
    sockets, or with sock None ends every drop."""
    socks = sock if isinstance(sock, list) else [sock]
    ports = ",".join(str(s.getsockname()[1] if s else 0) for s in socks)
    assert qemu_route(f"/qemu-drop?port={ports}&mode={mode}")


def answers(c):
    """Whether c's session is open."""
    try:
        return c.request(TARGET)[0] == TARGET
    except (Closed, OSError):
        return False


def download(sock, length):
    """Requests length bytes, and returns whether the whole response arrives."""
    sock.sendall(f"GET /qemu-download?bytes={length} HTTP/1.1\r\nHost: {HOST or IP}\r\n\r\n".encode())
    data = b""
    try:
        while not data.endswith(b"\r\n0\r\n\r\n"):
            chunk = sock.recv(65536)
            if not chunk:
                return False
            data += chunk
    except OSError:
        return False
    return len(data) > length


def response(path):
    """The status and Content-Length of the response for path, or None."""
    try:
        sock, data = http(f"GET {path} HTTP/1.1\r\nHost: {HOST or IP}\r\n\r\n", 5)
    except OSError:
        return None
    head, _, body = data.partition(b"\r\n\r\n")
    match = re.match(rb"(?is)HTTP/1\.1 (\d+).*?\r\ncontent-length: *(\d+)", head)
    if not match:
        sock.close()
        return None
    status, length = int(match.group(1)), int(match.group(2))
    # Read whole, so the server has finished sending before the next request.
    got = len(body)
    try:
        while got < length and (chunk := sock.recv(65536)):
            got += len(chunk)
    except OSError:
        pass
    sock.close()
    return (status, length) if got >= length else None


def refusal_tests():
    log = SerialLog()
    paths = ["/", "/setup.js", "/logo.png", "/favicon.png", "/nothing", "/api/nothing"]
    usual = [response(p) for p in paths]
    kept = opened(Client())
    # 30 KB of free memory in small blocks isn't low memory.
    heap(4096)
    n = Client()
    check(hello(n)["rev"] == 1, "with free memory in small blocks a new WebSocket opens")
    n.sock.close()
    heap(0)

    free_ram(LOW)
    start = log.mark()
    got = [response(p) for p in paths]
    check(None not in usual and got == usual, f"with memory low HTTP requests are answered as usual ({got})")
    r = Client()
    # An answer could arrive after Airfrog has closed the socket, which then
    # ends with a TCP reset.
    r.answers_close = False
    code = r.closed_with(timeout=5)
    check(r.status == 101 and code == 4004, f"with memory low a new WebSocket is closed with 4004 ({code})")
    check(answers(kept), "the open session stays open")
    # Airfrog closed this connection first, so it is the one that keeps it.
    r.sock.close()
    check(log.has(FREED, 3, start), "with memory low a closed connection is freed")

    free_ram(VERY_LOW)
    for p in paths:
        got = response(p)
        check(got == (503, 0), f"with memory very low {p} gets 503 without a body ({got})")
    r = Client()
    code = r.closed_with(timeout=5)
    check(r.status == 101 and code == 4004, f"with memory very low a new WebSocket is closed with 4004 ({code})")
    free_ram(0)
    check(response("/") == usual[0], "with memory free again the home page is served")
    n = Client()
    check(hello(n)["rev"] == 1, "with memory free again a new WebSocket opens")
    n.sock.close()
    kept.sock.close()
    log.close()


def stall_tests():
    log = SerialLog()
    stall = LOW_MEMORY["STALL_MS"] / 1000

    # A response that has data outstanding for longer than STALL_MS, with more
    # of it acknowledged all the time. One acknowledgement a second is at most
    # 5760 bytes a second.
    length = int(2 * stall * 5760)
    free_ram(VERY_LOW)
    start = log.mark()
    sock = connect(20)
    drop(sock, DROP_SLOW)
    begun = time.time()
    whole = download(sock, length)
    took = time.time() - begun
    check(whole and took > 1.5 * stall and not log.has(ENDED, 1, start),
          f"with memory very low a slow response isn't ended ({'whole' if whole else 'cut off'} "
          f"after {took:.0f} s)")
    drop(None, DROP_NONE)
    sock.close()

    # A response that stalls.
    sock = connect(20)
    start = log.mark()
    drop(sock, DROP_ACKS)
    sock.sendall(f"GET /qemu-download?bytes={length} HTTP/1.1\r\nHost: {HOST or IP}\r\n\r\n".encode())
    check(log.has(ENDED, stall + 6, start),
          "with memory very low a stalled HTTP response is ended")
    drop(None, DROP_NONE)
    sock.close()

    # A client that stops reading, whose network still answers.
    sock = connect(20)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
    start = log.mark()
    # More than the host's buffers hold, 2.6 MB on Linux. They can make room and
    # fill again before it stalls. QEMU's network then answers without
    # acknowledging more.
    sock.sendall(f"GET /qemu-download?bytes=20000000 HTTP/1.1\r\nHost: {HOST or IP}\r\n\r\n".encode())
    check(log.has(ENDED, 45, start),
          "with memory very low the connection of a client that stops reading is ended")
    sock.close()
    free_ram(0)

    # A client on a bad link: for longer than STALL_MS, its acknowledgements
    # are lost more often than not.
    slow = opened(Client())
    free_ram(VERY_LOW)
    start = log.mark()
    begun = time.time()
    while time.time() - begun < 2 * stall and not log.has(ENDED, 0.3, start):
        drop(slow.sock, DROP_ACKS)
        slow.send(TARGET)
        time.sleep(3.5)
        drop(slow.sock, DROP_NONE)
        time.sleep(2)
        if not log.has(ENDED, 0.3, start):
            slow.recv()
    check(not log.has(ENDED, 1, start) and answers(slow),
          "with memory very low a session on a slow link isn't ended")

    # A client that stops acknowledging, with memory low and then very low.
    slow.sock.close()
    free_ram(0)
    stalled, other = opened(Client()), opened(Client())
    free_ram(LOW)
    start = log.mark()
    drop(stalled.sock, DROP_ACKS)
    stalled.send(TARGET)
    check(not log.has(ENDED, stall + 2, start), "with memory low a stalled session isn't ended")
    free_ram(VERY_LOW)
    check(log.has(ENDED, 2, start), "with memory very low a stalled session is ended at once")
    check(answers(other), "the other session stays open")
    drop(None, DROP_NONE)
    stalled.sock.close()
    other.sock.close()

    # A closed session's connection, with the close frame unacknowledged.
    free_ram(0)
    closed = opened(Client())
    free_ram(VERY_LOW)
    start = log.mark()
    drop(closed.sock, DROP_ACKS)
    closed.send_frame(0x8, struct.pack(">H", 1000))
    check(log.has(ENDED, stall + 4, start), "a closed session's stalled connection is ended")
    drop(None, DROP_NONE)
    closed.sock.close()

    # Every session's client goes at once, as when a load ends.
    free_ram(0)
    # An earlier session fills its place until ping() closes it.
    time.sleep(2.5)
    clients = [opened(Client()) for _ in range(16)]
    start = log.mark()
    # Each client goes with a response it hasn't acknowledged.
    # One request each, as 16 requests take long enough for the first to stall.
    socks = [c.sock for c in clients]
    drop(socks, DROP_ACKS)
    for c in clients:
        c.send(TARGET)
    time.sleep(0.5)
    begun = time.time()
    drop(socks, DROP_ALL)
    free_ram(VERY_LOW)
    log.has(ENDED, stall + 4, start)
    free_ram(0)
    # The server's task closes the ended sessions after the log line.
    accepted = False
    while not accepted and time.time() - begun < stall + 3:
        time.sleep(0.5)
        n = Client()
        try:
            accepted = n.status == 101 and n.frame()[0] == 0x2
        except (Closed, OSError):
            pass
        n.sock.close()
    took = time.time() - begun
    # A client accepted sooner than this found a free session.
    check(accepted and took > stall / 2,
          "a new client connects within seconds of 16 others going "
          f"({f'{took:.1f} s' if accepted else 'refused'})")
    drop(None, DROP_NONE)
    for c in clients:
        c.sock.close()
    log.close()


def extension_tests():
    v1, meta1 = package("qemu-test-1.0.0")
    v2, meta2 = package("qemu-test-1.0.1")
    other, _ = package("qemu-other-1.0.0")
    c = opened(Client())
    t, p = c.command(GET_EXTENSIONS)
    check(t == AIRFROG_CMD and p == b"\0\0", "GET_EXTENSIONS without extensions")
    t, p = ext_install(c, v1, TAB)
    check(t == AIRFROG_CMD and p == b"", f"install qemu-test 1.0.0, {len(v1)} bytes")
    button(60000)
    b = opened(ap_client())
    t, p = ext_install(b, other, key=None)
    check(t == AIRFROG_CMD and p == b"", "install qemu-other unsigned over the access point started with the button")
    t, p = c.command(GET_EXTENSIONS)
    check(t == AIRFROG_CMD and extensions_of(p) == [(TAB, 0, 0, header_of(v1)), (UNSIGNED, 0, 0, header_of(other))],
          "GET_EXTENSIONS: both in install order, without modules, with their headers")
    t, p = c.command(GET_EXTENSION_METADATA, text(b"qemu-test"))
    check(t == AIRFROG_CMD and p == meta1, "GET_EXTENSION_METADATA is the package's extension-meta.json")
    t, p = c.command(GET_EXTENSION_METADATA, text(b"qemu"))
    check(error_of(t, p) == OUT_OF_RANGE, "GET_EXTENSION_METADATA of an unknown name is OUT_OF_RANGE")

    # The list order and Tab checkboxes.
    t, p = set_extensions(c, [(TAB, b"qemu-other"), (0, b"qemu-test")])
    check(t == AIRFROG_CMD and p == b"", "SET_EXTENSIONS")
    t, p = c.command(GET_EXTENSIONS)
    check(extensions_of(p) == [(TAB | UNSIGNED, 0, 0, header_of(other)), (0, 0, 0, header_of(v1))],
          "GET_EXTENSIONS in the new order, with the Tab checkboxes")
    t, p = set_extensions(c, [(TAB, b"qemu-other"), (UNSIGNED, b"qemu-test")])
    check(error_of(t, p) == OUT_OF_RANGE, "SET_EXTENSIONS with a reserved flag is OUT_OF_RANGE")
    t, p = set_extensions(c, [(TAB, b"qemu-other")])
    check(error_of(t, p) == OUT_OF_RANGE, "SET_EXTENSIONS without every extension is OUT_OF_RANGE")

    # A wrong entry length closes the connection and changes nothing.
    fields = set_extensions_fields([(0, b"qemu-test"), (0, b"qemu-other")])
    n, = struct.unpack("<H", fields[2:4])
    first, rest = fields[4:4 + n], fields[4 + n:]
    for length, entry, what in ((n - 1, first[:-1], "shorter than its fields"),
                                (n + 1, first + b"\0", "longer than its fields"),
                                (len(fields), first, "past the message")):
        f = opened(Client())
        f.send(AIRFROG_CMD, struct.pack("<H", SET_EXTENSIONS) + fields[:2] +
               struct.pack("<H", length) + entry + rest)
        check(f.closed_with() == 4000, f"SET_EXTENSIONS with an entry length {what} closes with 4000")
    t, p = c.command(GET_EXTENSIONS)
    check(extensions_of(p) == [(TAB | UNSIGNED, 0, 0, header_of(other)), (0, 0, 0, header_of(v1))],
          "the list is unchanged after them")

    # An update keeps the list position and the Tab checkbox, and replaces
    # UNSIGNED.
    t, p = ext_install(b, v2, TAB, key=None)
    check(t == AIRFROG_CMD and p == b"", "update qemu-test to 1.0.1, unsigned")
    b.sock.close()
    button(0)
    t, p = c.command(GET_EXTENSIONS)
    check(extensions_of(p) == [(TAB | UNSIGNED, 0, 0, header_of(other)), (UNSIGNED, 0, 0, header_of(v2))],
          "the update keeps its place and Tab checkbox and is unsigned")
    t, p = c.command(GET_EXTENSION_METADATA, text(b"qemu-test"))
    check(p == meta2, "GET_EXTENSION_METADATA of the update")

    # Failed installs.
    t, p = ext_install(c, v1, digest=bytes(32))
    check(error_of(t, p) == EXTENSION_INVALID, "a wrong SHA-256 is EXTENSION_INVALID")
    module = bytearray(v1 + bytes(64))
    module[4:6] = struct.pack("<H", 1)
    module[8:11] = bytes([WAMR[0], WAMR[1], WAMR[2] + 1])
    module[20:28] = struct.pack("<II", len(v1), 64)
    t, p = ext_install(c, bytes(module))
    check(error_of(t, p) == EXTENSION_UNSUPPORTED, "an image with a module for another WAMR version is "
          "EXTENSION_UNSUPPORTED")
    for size, code, what in ((0, OUT_OF_RANGE, "size 0 is OUT_OF_RANGE"),
                             (EXTENSIONS_SIZE + 1, NO_SPACE, "a size over 640 KB is NO_SPACE"),
                             (EXTENSIONS_SIZE, NO_SPACE, "640 KB with two installed is NO_SPACE")):
        t, p = c.command(EXT_BEGIN, ext_begin_fields(size))
        check(error_of(t, p) == code, "EXT_BEGIN " + what)
    for flags in (4, UNSIGNED):
        t, p = c.command(EXT_BEGIN, ext_begin_fields(len(v1), flags=flags))
        check(error_of(t, p) == OUT_OF_RANGE, f"EXT_BEGIN with flag {flags:#x} is OUT_OF_RANGE")

    # One install at a time. It ends when its connection closes, and 10 s
    # after its last EXT_BEGIN or EXT_WRITE.
    d = opened(Client())
    t, p = c.command(EXT_BEGIN, ext_begin_fields(len(v1), hashlib.sha256(v1).digest(), data=v1))
    t, p = d.command(EXT_BEGIN, ext_begin_fields(len(v1), hashlib.sha256(v1).digest(), data=v1))
    check(error_of(t, p) == INSTALL_IN_PROGRESS, "EXT_BEGIN during another connection's install")
    c.sock.close()
    time.sleep(1.5)
    # QEMU writes the log only while a client is connected to the serial port.
    serial = socket.create_connection(("127.0.0.1", SERIAL_PORT))
    serial.settimeout(0.5)
    t, p = d.command(EXT_BEGIN, ext_begin_fields(len(v1), hashlib.sha256(v1).digest(), data=v1))
    check(t == AIRFROG_CMD, "closing the connection ends its install")
    log = b""
    end = time.time() + 12
    while time.time() < end:
        try:
            log += serial.recv(4096)
        except socket.timeout:
            pass
    serial.close()
    check(b"Extension install timed out" in log,
          "an install ends 10 s after its last request, without another message")
    d.send(AIRFROG_CMD, struct.pack("<HI", EXT_WRITE, 0) + v1)
    check(d.closed_with() == 4000, "EXT_WRITE after the install timed out closes with 4000")
    e = opened(Client())
    t, p = e.command(EXT_BEGIN, ext_begin_fields(len(v1), hashlib.sha256(v1).digest(), data=v1))
    check(t == AIRFROG_CMD, "EXT_BEGIN after the install timed out")
    e.send(AIRFROG_CMD, struct.pack("<H", EXT_FINISH) + b"x")
    check(e.closed_with() == 4000, "EXT_FINISH with fields closes with 4000")

    # EXT_CMD. No extension has a running module in this firmware.
    c = opened(Client())
    t, p = c.request(EXT_CMD, text(b"qemu-test") + b"hello")
    check(error_of(t, p) == NOT_RUNNING and len(p) == 2, "EXT_CMD to an extension without a module is NOT_RUNNING")
    t, p = c.request(EXT_CMD, text(b"nothing"))
    check(error_of(t, p) == OUT_OF_RANGE, "EXT_CMD to an extension that isn't installed is OUT_OF_RANGE")
    t, p = c.request(EXT_CMD, text(b"a" * 32) + bytes(4096))
    check(error_of(t, p) == OUT_OF_RANGE, "EXT_CMD with a 32-byte name and 4,096 bytes of data is OUT_OF_RANGE")
    c.send(EXT_CMD, text(b"qemu-test") + bytes(4097))
    check(c.closed_with() == 4000, "EXT_CMD with more than 4,096 bytes of data closes with 4000")
    c = opened(Client())
    c.send(EXT_CMD, text(b"a" * 33))
    check(c.closed_with() == 4000, "EXT_CMD with a 33-byte name closes with 4000")
    c = opened(Client())
    c.send(EXT_CMD, text(b"a" * 1000) + bytes(4096))
    check(c.closed_with() == 4000, "EXT_CMD longer than the longest TARGET_CMD closes with 4000")

    c = opened(Client())
    t, p = c.command(EXT_REMOVE, text(b"qemu-other"))
    check(t == AIRFROG_CMD and p == b"", "EXT_REMOVE")
    t, p = c.command(EXT_REMOVE, text(b"qemu-other"))
    check(error_of(t, p) == OUT_OF_RANGE, "EXT_REMOVE of an extension that isn't installed is OUT_OF_RANGE")
    t, p = c.command(GET_EXTENSIONS)
    check(extensions_of(p) == [(UNSIGNED, 0, 0, header_of(v2))], "GET_EXTENSIONS after EXT_REMOVE")
    t, p = c.command(EXT_REMOVE, text(b"qemu-test"))
    t, p = c.command(GET_EXTENSIONS)
    check(t == AIRFROG_CMD and p == b"\0\0", "every extension removed")
    c.sock.close()


def reconnect_tests():
    """Connections opened as soon as the last one's socket closes, without a
    close frame."""
    attempts, dropped = 20, 0
    for _ in range(attempts):
        try:
            c = opened(Client())
            t, _ = c.command(GET_FW_INFO)
            failed = t != AIRFROG_CMD
        except (AssertionError, IndexError, OSError, Closed):
            failed = True
        if failed:
            dropped += 1
            time.sleep(1)
            continue
        c.sock.close()
    check(dropped == 0, f"a connection opened as soon as the last one's socket closes, "
          f"without a close frame: {dropped} of {attempts} failed")


def close_race_tests(rounds=20):
    """Sessions that end, in each way a session ends, as connections open.
    A session closed twice would end a connection that has taken its place.
    One session stays open throughout, as ESP-IDF skips a second close of a
    connection opened after every other one had closed. Without
    esp-idf/patches/esp_http_server-close.patch, ESP-IDF closes a session
    twice when several end at once. Airfrog closes the session that stays
    open only when it stops receiving, and the rounds then stop: their
    timeouts aren't failures, so they would otherwise run for hours."""
    keeper = opened(Client())
    keeper.sock.settimeout(1)
    stop = threading.Event()
    keeper_closed = []

    def keep():
        while not stop.is_set():
            try:
                keeper.recv()
            except socket.timeout:
                pass
            except Closed as e:
                keeper_closed.append(e.code)
                return

    def attempt(f):
        """None, or how f failed. A timeout isn't a failure: QEMU's network
        card drops frames when connections open at once, and a connection
        then waits for them to be sent again."""
        try:
            f()
        except TimeoutError:
            pass
        except (AssertionError, IndexError, OSError, Closed) as e:
            return repr(e)
        return None

    # QEMU's network card has 4 receive buffers and loses a frame that
    # arrives while they are full. TCP sends it again a second or more later.
    # So the sessions of a round of 6 end, and its connections open, spacing
    # apart, not all at once. They still overlap: without the patch the
    # 6-session case fails.
    spacing = 0.005

    def newcomer(go, out, delay):
        go.wait()
        time.sleep(delay)

        def run():
            c = Client(timeout=30)
            try:
                opened(c)
                t, _ = c.command(GET_FW_INFO)
                assert t == AIRFROG_CMD, f"type {t:#x} for GET_FW_INFO"
            finally:
                c.sock.close()
        out.append(attempt(run))

    def close_frame(payload):
        def end(v):
            v.send_frame(0x8, payload)
            v.sock.close()
        return end

    def reset(v):
        v.sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
        v.sock.close()

    def request_reset(v):
        # Airfrog's response is sent to a reset socket.
        v.send(AIRFROG_CMD, struct.pack("<H", GET_FW_INFO))
        reset(v)

    def header_only(v):
        v.sock.sendall(struct.pack("!BB", 0x88, 0x80 | 10) + bytes(4))
        v.sock.close()

    def end_socket(v):
        v.sock.close()

    def closed_by_airfrog(end):
        # Airfrog closes it with 4000 and it doesn't answer. Airfrog ends its
        # socket 1 to 2 s later, and it ends the session itself around then.
        def run(v):
            v.send_frame(0x1, b"text")
            assert v.frame()[0] == 0x8
            time.sleep(random.uniform(0.9, 2.1))
            try:
                end(v)
            except OSError:
                v.sock.close()
        return run

    cases = [
        ("ends its socket", end_socket),
        ("sends a close frame", close_frame(struct.pack(">H", 1000))),
        ("sends a close frame over 125 bytes", close_frame(struct.pack(">H", 1000) + bytes(200))),
        ("sends a close frame's header and ends its socket", header_only),
        ("resets its socket", reset),
        ("resets its socket after a request", request_reset),
        ("ends its socket as Airfrog closes it", closed_by_airfrog(end_socket)),
        ("sends a close frame as Airfrog closes it", closed_by_airfrog(close_frame(struct.pack(">H", 1000)))),
    ]

    def race(end, n):
        """Rounds in which n sessions end as n connections open, and the
        errors."""
        failed, errors = 0, []
        for _ in range(rounds):
            if keeper_closed:
                break
            go = threading.Event()
            out = []
            threads = [threading.Thread(target=newcomer, args=(go, out, i * spacing)) for i in range(n)]
            for t in threads:
                t.start()

            def victims():
                try:
                    for i, v in enumerate([opened(Client(timeout=30)) for _ in range(n)]):
                        if i:
                            time.sleep(spacing)
                        end(v)
                finally:
                    go.set()
            out.append(attempt(victims))
            for t in threads:
                t.join()
            found = [e for e in out if e]
            errors += found
            failed += bool(found)
            if n > 1:
                # A closing session can keep its place until ping(), each
                # second, finishes closing it. Without the wait the places of
                # earlier rounds' sessions can add up to 16, and a connection
                # is closed with 4004.
                time.sleep(2.5)
        return failed, errors

    threading.Thread(target=keep, daemon=True).start()
    for what, end in cases:
        failed, errors = race(end, 1)
        check(failed == 0, f"a session that {what} as a connection opens: "
              f"{failed} of {rounds} rounds failed" + (f", first {errors[0]}" if errors else ""))
        if keeper_closed:
            break
    else:
        failed, errors = race(header_only, 6)
        check(failed == 0, "6 sessions that send a close frame's header and end their sockets as 6 "
              f"connections open: {failed} of {rounds} rounds failed" + (f", first {errors[0]}" if errors else ""))
    check(not keeper_closed, "the session open throughout the races stays open"
          + (f", closed with {keeper_closed[0]}" if keeper_closed else ""))
    stop.set()
    keeper.sock.close()


def most_extensions_tests():
    c = opened(Client())
    names = [b"qemu-%d" % i for i in range(EXTENSIONS_MAX)]
    for name in names:
        t, p = ext_install(c, ui_image(name))
        check(t == AIRFROG_CMD and p == b"", "install " + name.decode())
    t, p = ext_install(c, ui_image(b"qemu-new"))
    check(error_of(t, p) == NO_SPACE, f"installing a new extension with {EXTENSIONS_MAX} installed is NO_SPACE")
    update = ui_image(names[0], b"1.0.1")
    t, p = ext_install(c, update)
    check(t == AIRFROG_CMD and p == b"", f"an update with {EXTENSIONS_MAX} installed")
    t, p = c.command(GET_EXTENSIONS)
    entries = extensions_of(p)
    check(entries is not None and [e[3] for e in entries] == [header_of(update)] +
          [header_of(ui_image(n)) for n in names[1:]], "GET_EXTENSIONS lists the installed extensions")
    t, p = c.command(GET_EXTENSION_METADATA, text(names[0]))
    check(p == update[30 + len(names[0]):], "GET_EXTENSION_METADATA of the update")
    for name in names:
        c.command(EXT_REMOVE, text(name))
    t, p = c.command(GET_EXTENSIONS)
    check(t == AIRFROG_CMD and p == b"\0\0", "every extension removed")
    c.sock.close()


MMU_PAGE = 0x10000
MODULE_OFFSET = 1024
IDLE_FLAG = b"QEMU-IDLE-FLAG:"


def module_image(name, model):
    """The extension image for model in test/extensions/NAME-1.0.0.afx, with
    its module at MODULE_OFFSET and padded to whole MMU pages. qemu-idle's
    module is qemu-module's with its idle flag set.

    QEMU doesn't discard what it has read or translated from flash when the
    firmware writes the flash or maps other flash at the same address.
    ESP-IDF invalidates the cache for both on the ESP32-C3 and S3. So no two
    images share a page, and every module that runs has the same code at the
    same place in its page."""
    def image_of(name):
        # The image of a released model on the build's chip, with model in
        # its header, as a test model has the pins of a released model.
        path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "extensions", name + "-1.0.0.afx")
        with zipfile.ZipFile(path) as z:
            for n in z.namelist():
                image = z.read(n) if n.startswith("images/") else b""
                if image and s.MODEL_CHIPS.get(struct.unpack("<H", image[4:6])[0]) == build_chip():
                    return image[:4] + struct.pack("<H", model) + image[6:]
        raise AssertionError(f"{name} has no image for model {model}")

    def module_of(image):
        offset, length = struct.unpack("<II", image[20:28])
        return image[offset:offset + length]

    image = image_of(name)
    module = module_of(image)
    if name == "qemu-idle":
        module = module_of(image_of("qemu-module"))
        assert module.count(IDLE_FLAG + b"0") == 1
        module = module.replace(IDLE_FLAG + b"0", IDLE_FLAG + b"1")
    meta_offset, meta_len = struct.unpack("<II", image[12:20])
    assert meta_offset + meta_len <= MODULE_OFFSET
    out = (image[:20] + struct.pack("<II", MODULE_OFFSET, len(module)) + image[28:meta_offset + meta_len])
    out += bytes(MODULE_OFFSET - len(out)) + module
    return out + bytes(-len(out) % MMU_PAGE)


def module_state(c, name):
    """GET_EXTENSIONS's wasm_state and wasm_reason of extension name, waiting
    up to 2 s for the module to start."""
    deadline = time.time() + 2
    while True:
        t, p = c.command(GET_EXTENSIONS)
        found = [(e[1], e[2]) for e in extensions_of(p) or [] if e[3][30:] == name]
        if not found or found[0] != (NOT_STARTED, 0) or time.time() > deadline:
            return found[0] if found else None
        time.sleep(0.1)


def ext_cmd(c, data, name=b"qemu-module"):
    return c.request(EXT_CMD, text(name) + data)


def result_of(t, p):
    """The module's result code at the start of its reply."""
    return struct.unpack("<i", p[:4])[0] if t == EXT_CMD and len(p) >= 4 else None


def note(c, timeout=2):
    """The data of the next EXT_NOTIFY from qemu-module."""
    deadline = time.time() + timeout
    try:
        while not c.notes:
            t, p = c.recv(deadline)
            if t == EXT_NOTIFY:
                c.notes.append(p)
    except (socket.timeout, Closed, ValueError):
        return None
    finally:
        c.sock.settimeout(10)
    p = c.notes.pop(0)
    return p[2 + len(b"qemu-module"):] if p[:2 + len(b"qemu-module")] == text(b"qemu-module") else None


class SerialLog:
    """Airfrog's log over serial. QEMU writes the log only while a client is
    connected to the serial port."""

    def __init__(self):
        self.sock = socket.create_connection(("127.0.0.1", SERIAL_PORT))
        self.sock.settimeout(0.2)
        self.log = b""

    def has(self, text, timeout=3, start=0):
        """Whether the log from offset start contains text."""
        deadline = time.time() + timeout
        while text not in self.log[start:] and time.time() < deadline:
            try:
                self.log += self.sock.recv(4096)
            except socket.timeout:
                pass
        return text in self.log[start:]

    def mark(self):
        """The log's length after reading what has arrived."""
        self.has(b"\0", 0.3)
        return len(self.log)

    def close(self):
        self.sock.close()


BUSY_MS = 3 * CALL_LIMIT_MS


def preempted(c, forever):
    """Sends qemu-module `w` and, once it is running, holds off the extension
    task for BUSY_MS with the server's task, which runs above it on its core.
    Returns whether the module notified `spinning`, and the response."""
    c.send(EXT_CMD, text(b"qemu-module") + b"w" + struct.pack("<IB", BUSY_MS - CALL_LIMIT_MS, forever))
    spinning = False
    deadline = time.time() + 10
    try:
        while True:
            t, p = c.recv(deadline)
            if c.flags & RESPONSE:
                return spinning, t, p
            if t == EXT_NOTIFY and p == text(b"qemu-module") + b"spinning" and not spinning:
                spinning = True
                status_of(f"GET /qemu-busy?ms={BUSY_MS} HTTP/1.1\r\nHost: {HOST}\r\n\r\n")
    except socket.timeout:
        return spinning, None, b""
    finally:
        c.sock.settimeout(10)


def module_tests():
    c = opened(Client())
    t, p = c.command(GET_HW_INFO)
    model, = struct.unpack("<H", p[18:20])
    image = module_image("qemu-module", model)
    serial = SerialLog()

    def other_module(name, state, what):
        t, p = ext_install(c, module_image(name.decode(), model))
        # GET_EXTENSIONS can arrive while afx_start() runs.
        deadline = time.time() + 2
        while (got := module_state(c, name)) == (RUNNING, 0) and time.time() < deadline:
            time.sleep(0.1)
        check(t == AIRFROG_CMD and got == state, f"a module that {what}: {got}")
        t, p = ext_cmd(c, b"e", name)
        check(error_of(t, p) == NOT_RUNNING, f"EXT_CMD to a module that {what} is NOT_RUNNING")

    t, p = ext_install(c, image, TAB)
    check(t == AIRFROG_CMD and p == b"", f"install qemu-module, {len(image)} bytes")
    check(module_state(c, b"qemu-module") == (RUNNING, 0), "GET_EXTENSIONS: qemu-module is running")
    check(serial.has(b"qemu-module: started"), "afx_log() writes the extension name and the line to the log")
    other_module(b"qemu-idle", (STOPPED, STOPPED_BY_EXTENSION), "registers nothing")
    other_module(b"qemu-import", (NOT_STARTED, INCOMPATIBLE_FIRMWARE),
                 "imports a function this firmware doesn't have")
    check(serial.has(b"imports afx.afx_nothing"), "the log contains the import")

    # EXT_CMD
    t, p = ext_cmd(c, b"ehello")
    check(t == EXT_CMD and p == b"hello", "EXT_CMD's response is the module's reply")
    data = os.urandom(4095)
    t, p = ext_cmd(c, b"e" + data)
    check(t == EXT_CMD and p == data, "EXT_CMD with 4,096 bytes of data")
    t, p = ext_cmd(c, b"R" + struct.pack("<I", 4096))
    check(t == EXT_CMD and len(p) == 4096, "a 4,096-byte reply")
    t, p = ext_cmd(c, b"R" + struct.pack("<I", 4097))
    check(result_of(t, p) == ERR_OUT_OF_RANGE, "afx_reply() over 4,096 bytes is OUT_OF_RANGE")
    t, p = ext_cmd(c, b"?")
    check(t == EXT_CMD and p == b"?", "a reply set before the handler returns")

    # EXT_NOTIFY
    d = opened(Client())
    t, p = ext_cmd(d, b"h")
    d_handle, = struct.unpack("<i", p)
    t, p = ext_cmd(c, b"h")
    c_handle, = struct.unpack("<i", p)
    check(d_handle > 0 and c_handle > 0 and d_handle != c_handle, "each client has its own handle")
    t, p = ext_cmd(c, b"nto all")
    check(result_of(t, p) == 0 and note(c) == b"to all" and note(d) == b"to all",
          "EXT_NOTIFY to every client")
    t, p = ext_cmd(c, b"N" + struct.pack("<i", d_handle) + b"to d")
    check(result_of(t, p) == 0 and note(d) == b"to d" and note(c, 0.5) is None, "EXT_NOTIFY to one client")
    d.sock.close()
    check(note(c) == b"gone" + struct.pack("<i", d_handle),
          "the disconnect handler for a client that sent a command")
    t, p = ext_cmd(c, b"N" + struct.pack("<i", d_handle) + b"to d")
    check(result_of(t, p) == ERR_CLOSED, "afx_notify() to a client that has disconnected is CLOSED")
    t, p = ext_cmd(c, b"N" + struct.pack("<i", 1 << 30))
    check(result_of(t, p) == ERR_INVALID_HANDLE, "afx_notify() to a handle Airfrog never provided is INVALID_HANDLE")

    # Saved values: boots (4 bytes) and k1 use 128 bytes each of the
    # 4,096-byte quota.
    t, p = ext_cmd(c, b"v\x02k1abc")
    check(result_of(t, p) == 0 and note(c) == b"saved\0\0\0\0", "afx_value_save() and its completion")
    t, p = ext_cmd(c, b"lk1")
    check(result_of(t, p) == 0 and p[4:] == struct.pack("<I", 3) + b"abc", "afx_value_load()")
    t, p = ext_cmd(c, b"v\x03big" + bytes(3744))
    check(result_of(t, p) == 0 and note(c) == b"saved\0\0\0\0", "a value that fills the quota")
    t, p = ext_cmd(c, b"v\x03one" + b"x")
    check(result_of(t, p) == ERR_LIMIT, "a value over the quota is LIMIT")
    t, p = ext_cmd(c, b"v\x03big" + bytes(3745))
    check(result_of(t, p) == ERR_LIMIT, "replacing a value with one over the quota is LIMIT")
    t, p = ext_cmd(c, b"lbig")
    check(result_of(t, p) == 0 and p[4:8] == struct.pack("<I", 3744), "afx_value_load() of a long value")
    t, p = ext_cmd(c, b"dbig")
    check(result_of(t, p) == 0 and note(c) == b"deleted\0\0\0\0", "afx_value_delete() and its completion")
    t, p = ext_cmd(c, b"lbig")
    check(result_of(t, p) == ERR_NOT_FOUND, "afx_value_load() of a deleted value is NOT_FOUND")
    t, p = ext_cmd(c, b"dbig")
    check(result_of(t, p) == ERR_NOT_FOUND, "afx_value_delete() of a missing value is NOT_FOUND")
    for key in (b"bad key", b"k" * 16):
        t, p = ext_cmd(c, b"v" + bytes([len(key)]) + key + b"x")
        check(result_of(t, p) == ERR_OUT_OF_RANGE, f"key {key!r} is OUT_OF_RANGE")

    # Airfrog get commands
    t, p = ext_cmd(c, b"g" + struct.pack("<H", GET_FW_INFO))
    check(result_of(t, p) == 0 and tuple(p[16:19]) == WAMR, "afx_airfrog_get() GET_FW_INFO")
    t, p = ext_cmd(c, b"g" + struct.pack("<H", GET_EXTENSIONS))
    check(result_of(t, p) == 0 and p[8:10] == struct.pack("<H", 3), "afx_airfrog_get() GET_EXTENSIONS")
    t, p = ext_cmd(c, b"g" + struct.pack("<H", GET_EXTENSION_METADATA) + text(b"nothing"))
    check(result_of(t, p) == ERR_OUT_OF_RANGE, "GET_EXTENSION_METADATA of an unknown name is OUT_OF_RANGE")
    t, p = ext_cmd(c, b"g" + struct.pack("<H", SET_HOSTNAME) + text(b"frog"))
    check(result_of(t, p) == ERR_OUT_OF_RANGE, "afx_airfrog_get() SET_HOSTNAME is OUT_OF_RANGE")
    t, p = ext_cmd(c, b"g" + struct.pack("<H", LOOKUP_HOSTNAME) + text(b"frog"))
    check(result_of(t, p) == ERR_OUT_OF_RANGE, "afx_airfrog_get() LOOKUP_HOSTNAME is OUT_OF_RANGE")

    # Timers, uptime, random numbers and the log
    t, p = ext_cmd(c, b"T" + struct.pack("<I", 10))
    handle, = struct.unpack("<i", p[4:8])
    n = note(c)
    check(result_of(t, p) == 0 and n is not None and n[:4] == b"tick", "a one-shot timer")
    waited, = struct.unpack("<I", n[4:8]) if n is not None else (0,)
    check(50 <= waited < 1000, f"a 10 ms timer fires at the 50 ms minimum ({waited} ms)")
    t, p = ext_cmd(c, b"S" + struct.pack("<i", handle))
    check(result_of(t, p) == ERR_STOPPED, "afx_timer_stop() of a timer that has fired is STOPPED")
    t, p = ext_cmd(c, b"S" + struct.pack("<i", 9999))
    check(result_of(t, p) == ERR_INVALID_HANDLE, "afx_timer_stop() of another handle is INVALID_HANDLE")
    t, p = ext_cmd(c, b"T" + struct.pack("<I", 300))
    handle, = struct.unpack("<i", p[4:8])
    t, p = ext_cmd(c, b"S" + struct.pack("<i", handle))
    check(result_of(t, p) == 0 and note(c, 0.6) is None, "a stopped timer doesn't fire")
    t, p = ext_cmd(c, b"u")
    check(t == EXT_CMD and len(p) == 8 and struct.unpack("<Q", p)[0] > 0, "afx_uptime_ms()")
    t, p = ext_cmd(c, b"r")
    t2, p2 = ext_cmd(c, b"r")
    check(len(p) == 16 and p != p2, "afx_random_fill()")
    t, p = ext_cmd(c, b"L" + b"a" * 200)
    check(result_of(t, p) == 0 and serial.has(b"qemu-module: " + b"a" * 128) and b"a" * 129 not in serial.log,
          "afx_log() truncates a line to 128 characters")
    t, p = ext_cmd(c, b"l0")
    check(result_of(t, p) == ERR_OUT_OF_RANGE, "afx_log() at level 0 is OUT_OF_RANGE")
    # Log lines wait for a task below the extension task, which writes them.
    line = b"qemu-module: " + b"m" * 128
    mark = serial.mark()
    t, p = ext_cmd(c, b"M" + struct.pack("<I", LOG_QUEUE_MAX) + b"m" * 128)
    written, = struct.unpack("<I", p[:4]) if t == EXT_CMD and len(p) == 8 else (0,)
    deadline = time.time() + 5
    while serial.log[mark:].count(line) < written and time.time() < deadline:
        serial.has(b"\0", 0.2)
    check(written == LOG_QUEUE_MAX and serial.log[mark:].count(line) == written and
          module_state(c, b"qemu-module") == (RUNNING, 0),
          f"a module that logs {written} lines of 128 characters in one callback isn't stopped, "
          f"and the lines are written")
    n = 4 * LOG_QUEUE_MAX
    t, p = ext_cmd(c, b"M" + struct.pack("<I", n) + b"x")
    written, first = struct.unpack("<Ii", p) if t == EXT_CMD and len(p) == 8 else (0, 0)
    check(written == n or (first == ERR_NO_MEMORY and serial.has(b"extension log lines dropped", 5)),
          f"afx_log() of {n} lines in one callback: {written} queued, the rest NO_MEMORY and counted in the log")

    # The callback limit counts the module's own running time.
    spinning, t, p = preempted(c, 0)
    gap, ran = struct.unpack("<II", p) if t == EXT_CMD and len(p) == 8 else (0, 0)
    check(spinning and gap >= BUSY_MS - CALL_LIMIT_MS and ran > CALL_LIMIT_MS and
          module_state(c, b"qemu-module") == (RUNNING, 0),
          f"a module whose callback another task holds off for {gap} of its {ran} ms isn't stopped")

    module_led_tests(c)
    module_target_tests(c, serial)

    # A failed update leaves the old version running.
    t, p = ext_install(c, image, digest=bytes(32))
    t, p = ext_cmd(c, b"eold")
    check(t == EXT_CMD and p == b"old" and module_state(c, b"qemu-module") == (RUNNING, 0),
          "a failed update leaves the module running")

    # Stops. Each install of the same image is an update and starts the
    # module again. The first stops holding the claim, with J2-7 set and a
    # target command in progress.
    mark = serial.mark()
    t, p = ext_cmd(c, b"X" + j2_7_high())
    check(result_of(t, p) == 0 and done_note(c)[0] == 0 and serial.has(CONSOLE_OFF, start=mark),
          "GPIO SET of J2-7 before the module stops")
    mark = serial.mark()
    t, p = ext_cmd(c, b"X" + long_reset())
    check(result_of(t, p) == 0, "a target command in progress when the module stops")
    t, p = ext_cmd(c, b"s")
    check(error_of(t, p) == NOT_RUNNING, "EXT_CMD to a module that runs too long is NOT_RUNNING")
    check(module_state(c, b"qemu-module") == (STOPPED, TIMED_OUT), "a module that runs too long stops")
    t, p = c.request(CLAIM)
    check(t == CLAIM, "the claim the module held is released when it stops")
    check(serial.has(CONSOLE_ON, LONG_RESET_MS / 1000 + 3, mark), "a stopped module's J2-7 is released")
    c.request(RELEASE)
    check(serial.has(b"ran over %d ms" % CALL_LIMIT_MS), f"the log says the module ran over {CALL_LIMIT_MS} ms")
    t, p = ext_cmd(c, b"eagain")
    check(error_of(t, p) == NOT_RUNNING, "EXT_CMD to a stopped module is NOT_RUNNING")
    for cmd, reason, reply, what in ((b"t", CRASHED, None, "a module that traps"),
                                     (b"o", CRASHED, None, "a module whose stack overflows"),
                                     (b"P", CRASHED, None,
                                      "a module that passes afx_tcp_connect() an address outside its memory"),
                                     (b"M" + struct.pack("<I", 0) + b"x", TIMED_OUT, None,
                                      "a module that calls afx_log() without end"),
                                     (b"x", STOPPED_BY_EXTENSION, b"bye", "a module that calls afx_stop()"),
                                     (b"q", STOPPED_BY_EXTENSION, b"quiet",
                                      "a module that nothing can call")):
        t, p = ext_install(c, image)
        check(module_state(c, b"qemu-module") == (RUNNING, 0), f"an update starts the module again for {what}")
        t, p = ext_cmd(c, cmd)
        check((error_of(t, p) == NOT_RUNNING) if reply is None else (t == EXT_CMD and p == reply),
              f"EXT_CMD's response from {what}")
        state = module_state(c, b"qemu-module")
        check(state == (STOPPED, reason), f"{what} stops with reason {reason}: {state}")
    check(serial.has(b"crashed in afx_call_command"),
          "the log says where the module crashed")
    t, p = ext_install(c, image)
    spinning, t, p = preempted(c, 1)
    check(spinning and error_of(t, p) == NOT_RUNNING and
          module_state(c, b"qemu-module") == (STOPPED, TIMED_OUT),
          "a module that runs on after another task held it off stops")

    # Without a command event handler, while a timer keeps the module running.
    t, p = ext_install(c, image)
    t, p = ext_cmd(c, b"T" + struct.pack("<I", 2000))
    t, p = ext_cmd(c, b"q")
    check(module_state(c, b"qemu-module") == (RUNNING, 0), "a timer keeps the module running")
    t, p = ext_cmd(c, b"e")
    check(error_of(t, p) == NOT_OFFERED, "EXT_CMD to a module without a command event handler is NOT_OFFERED")
    n = note(c, 4)
    check(n is not None and n[:4] == b"tick", "the timer fires")
    time.sleep(0.2)
    check(module_state(c, b"qemu-module") == (STOPPED, STOPPED_BY_EXTENSION),
          "a module stops when its last timer has fired")
    net_tests_unpaused(c, image, serial)

    other = bytearray(image)
    other[4:6] = struct.pack("<H", other_model(model))
    t, p = ext_install(c, bytes(other))
    check(error_of(t, p) == EXTENSION_UNSUPPORTED, "an image for the other model is EXTENSION_UNSUPPORTED")

    # Left installed for the run after the restart, with the start count in
    # the value "before", and qemu-idle and qemu-import too.
    t, p = ext_install(c, image)
    t, p = ext_cmd(c, b"b")
    boots = p
    t, p = ext_cmd(c, b"v\x06before" + boots)
    check(result_of(t, p) == 0 and note(c) == b"saved\0\0\0\0", f"qemu-module has started {boots[0]} times")
    serial.close()
    c.sock.close()


def j2_7_high():
    """The fields of a GPIO SET that sets J2-7 high."""
    return struct.pack("<HH", GPIO, 1) + pin("J2-7") + struct.pack("<HH", 2, 0)
CONSOLE_OFF = b"Console off. J2-7 or J2-8 in use by a client"
CONSOLE_ON = b"Console on J2-7 and J2-8"
LONG_RESET_MS = 3000


def long_reset():
    """RESET_PINS fields that hold J1-4 low for LONG_RESET_MS."""
    return (struct.pack("<HH", RESET, 3) + pin("J1-4") + struct.pack("<HH", 1, LONG_RESET_MS) + bytes(8) +
            struct.pack("<HHHH", 1, 0, 50, 0))


def target_note(c, cond=lambda t: True, timeout=3):
    """The next target state event notification for which cond holds, as
    afx_target_t's fields."""
    deadline = time.time() + timeout
    while time.time() < deadline:
        n = note(c, deadline - time.time())
        if n and n[:6] == b"target" and cond(struct.unpack("<6I", n[6:30])):
            return struct.unpack("<6I", n[6:30])
    return None


def done_note(c, timeout=3):
    """The next completion of a target command, as its result, its data and
    the target state events before it."""
    targets = []
    deadline = time.time() + timeout
    while time.time() < deadline:
        n = note(c, deadline - time.time())
        if n and n[:6] == b"target":
            targets.append(struct.unpack("<6I", n[6:30]))
        elif n and n[:4] == b"done":
            return struct.unpack("<i", n[4:8])[0], n[8:], targets
    return None, None, targets


def module_target_tests(c, serial):
    """The target functions, with qemu-module running and the simulated
    RP2350 identified in its bootloader. J2-7 is Airfrog's console, which the
    target's task turns off while a holder uses the pin."""
    t, p = c.request(TARGET)
    now = Target(p)
    t, p = ext_cmd(c, b"G")
    check(result_of(t, p) == 0 and target_note(c) ==
          (24, now.state, now.swd, now.targetid, now.firmware, now.fw_flags),
          "afx_on_target() calls the handler with the current state")

    for svc, op, want, what in ((SWD_MEMORY, 1, 1, "SWD_MEMORY READ"), (RESET, 3, 1, "RESET_PINS"),
                                (4, 1, 0, "PICOBOOT_ORICP COMMAND"), (99, 1, 0, "an unknown service")):
        t, p = ext_cmd(c, b"O" + struct.pack("<HH", svc, op))
        check(t == EXT_CMD and p == bytes([want]), f"afx_target_offers() {what}: {want}")

    read = struct.pack("<HHIIHH", SWD_MEMORY, 1, 0x10, 4, 4, 0)
    t, p = ext_cmd(c, b"X" + read)
    code, data, _ = done_note(c)
    check(result_of(t, p) == 0 and code == 0 and data[:3] == b"Mu\x02",
          "SWD_MEMORY READ without the claim")
    t, p = ext_cmd(c, b"Y" + read)
    code, data, _ = done_note(c)
    check(p == struct.pack("<ii", 0, ERR_IN_PROGRESS) and code == 0 and done_note(c, 0.5)[0] is None,
          "a second target command while one is in progress is IN_PROGRESS")
    for fields, what in ((struct.pack("<HH", SWD_MEMORY, 1) + bytes(11), "a wrong field length"),
                         (struct.pack("<HH", GPIO, 9), "an unknown operation")):
        t, p = ext_cmd(c, b"X" + fields)
        check(result_of(t, p) == ERR_OUT_OF_RANGE, f"afx_target_cmd() with {what} is OUT_OF_RANGE")
    t, p = ext_cmd(c, b"X" + struct.pack("<HHIIHH", SWD_MEMORY, 1, 0x11, 2, 2, 0))
    check(result_of(t, p) == 0 and done_note(c)[0] == ERR_OUT_OF_RANGE,
          "a misaligned SWD_MEMORY READ completes with OUT_OF_RANGE")
    t, p = ext_cmd(c, b"X" + struct.pack("<HH", 99, 1))
    check(result_of(t, p) == 0 and done_note(c)[0] == ERR_NOT_OFFERED,
          "an unknown service completes with NOT_OFFERED")

    gpio_get = struct.pack("<HH", GPIO, 2) + pin("J1-10")
    t, p = ext_cmd(c, b"X" + gpio_get)
    check(result_of(t, p) == 0 and done_note(c)[0] == ERR_NOT_CLAIMED,
          "GPIO GET without the claim completes with NOT_CLAIMED")
    t, p = ext_cmd(c, b"I" + struct.pack("<H", 0))
    check(result_of(t, p) == 0 and done_note(c)[0] == ERR_NOT_CLAIMED,
          "afx_identify() without the claim completes with NOT_CLAIMED")
    t, p = ext_cmd(c, b"F")
    check(result_of(t, p) == ERR_NOT_CLAIMED, "afx_release() without the claim is NOT_CLAIMED")

    # The claim
    t, p = ext_cmd(c, b"C")
    t2, p2 = ext_cmd(c, b"C")
    check(result_of(t, p) == 0 and result_of(t2, p2) == 0, "afx_claim(), again by the holder")
    d = opened(Client())
    t, p = d.request(CLAIM)
    check(error_of(t, p) == BUSY and p[2:] == text(b"qemu-module"),
          "a client's CLAIM is BUSY with the extension's name")
    t, p = ext_cmd(c, b"X" + gpio_get)
    code, data, _ = done_note(c)
    check(result_of(t, p) == 0 and code == 0 and len(data) == 4, "GPIO GET with the claim")
    t, p = ext_cmd(c, b"X" + struct.pack("<HH", 4, 2))
    check(result_of(t, p) == 0 and done_note(c)[0] == ERR_NOT_OFFERED,
          "PICOBOOT_ORICP without One ROM's protocol completes with NOT_OFFERED")
    t, p = ext_cmd(c, b"I" + struct.pack("<HI", 0, ONEROM))
    code, data, targets = done_note(c)
    check(result_of(t, p) == 0 and code == 0 and data == struct.pack("<HH", 1, 2),
          "afx_identify(): One ROM's protocol doesn't respond")
    check(targets and targets[-1][1:] == (1, now.swd, now.targetid, 0, 0),
          "the target state event before afx_identify()'s completion")
    t, p = ext_cmd(c, b"I" + struct.pack("<HI", 0, ONEROM_LAB))
    check(result_of(t, p) == 0 and done_note(c)[0] == ERR_OUT_OF_RANGE,
          "afx_identify() of One ROM Lab completes with OUT_OF_RANGE")

    # QEMU reads J1-10 low while it is set high, so the release of the pin
    # can't be seen here.
    t, p = ext_cmd(c, b"X" + struct.pack("<HH", GPIO, 1) + pin("J1-10") + struct.pack("<HH", 2, 0))
    check(result_of(t, p) == 0 and done_note(c)[0] == 0, "GPIO SET with the claim")
    t, p = ext_cmd(c, b"F")
    check(result_of(t, p) == 0, "afx_release()")
    t, p = d.request(CLAIM)
    check(t == CLAIM, "a client's CLAIM after afx_release()")
    t, p = d.request(IDENTIFY, struct.pack("<HH", 0, 0))
    check(t == IDENTIFY and target_note(c, lambda e: e[1] == 1) == (24, 1, now.swd, now.targetid, 0, 0),
          "the target state event after a client's IDENTIFY")
    d.request(RELEASE)

    # A module's claim doesn't time out, and a graceful restart waits for it.
    t, p = ext_cmd(c, b"C")
    time.sleep(10.5)
    t, p = d.request(CLAIM)
    check(error_of(t, p) == BUSY, "a module's claim is held after 10 s")
    t, p = d.command(RESTART, struct.pack("<HHI", 0, 0, 600000))
    time.sleep(1.5)
    t2, p2 = ext_cmd(c, b"C")
    check(t == AIRFROG_CMD and d.request(TARGET)[0] == TARGET and result_of(t2, p2) == ERR_RESTARTING,
          "a graceful RESTART waits for a module's claim, and afx_claim() is RESTARTING")
    d.command(RESTART_CANCEL)

    t, p = ext_cmd(c, b"W")
    t2, p2 = ext_cmd(c, b"W")
    check(result_of(t, p) == 0 and result_of(t2, p2) == ERR_NOT_FOUND, "afx_on_target_remove()")

    # Pins set with afx_gpio_set() are released with the claim.
    t, p = ext_cmd(c, b"C")
    mark = serial.mark()
    t, p = ext_cmd(c, b"X" + j2_7_high())
    check(result_of(t, p) == 0 and done_note(c)[0] == 0 and serial.has(CONSOLE_OFF, start=mark),
          "GPIO SET of J2-7 turns the console off")
    mark = serial.mark()
    t, p = ext_cmd(c, b"F")
    check(result_of(t, p) == 0 and serial.has(CONSOLE_ON, start=mark), "afx_release() releases J2-7")

    # afx_release() while a target command under the claim runs: the claim
    # ends when the command completes, as a client's claim is held while its
    # request runs.
    t, p = ext_cmd(c, b"C")
    t, p = ext_cmd(c, b"X" + long_reset())
    t2, p2 = ext_cmd(c, b"F")
    t3, p3 = d.request(CLAIM)
    check(result_of(t, p) == 0 and result_of(t2, p2) == 0 and error_of(t3, p3) == BUSY,
          "afx_release() during a target command: the claim is held until the command completes")
    t, p = d.command(RESTART, struct.pack("<HHI", 0, 0, 600000))
    time.sleep(0.5)
    check(t == AIRFROG_CMD and d.request(TARGET)[0] == TARGET,
          "a graceful RESTART waits for the command of a module that has released")
    d.command(RESTART_CANCEL)
    code, data, _ = done_note(c, LONG_RESET_MS / 1000 + 3)
    t, p = d.request(CLAIM)
    check(code == 0 and t == CLAIM, "the claim ends when the command completes")
    d.request(RELEASE)

    # Left claimed. module_tests() stops the module and checks the claim has
    # ended.
    t, p = ext_cmd(c, b"C")
    check(result_of(t, p) == 0, "afx_claim() after RESTART_CANCEL")
    d.sock.close()


def net_open(c, kind, port, host=None, pem=None):
    """Opens a socket with qemu-module's `kc`. Returns the result and the
    handle."""
    host = host or net_servers.HOST
    data = b"kc" + kind + struct.pack("<H", port) + host.encode() + b"\0"
    if pem is not None:
        data += pem + b"\0"
    t, p = ext_cmd(c, data)
    return struct.unpack("<ii", p) if t == EXT_CMD and len(p) == 8 else (None, None)


def net_send(c, handle, data):
    """Sends with qemu-module's `kw`. Returns the result and the bytes sent."""
    t, p = ext_cmd(c, b"kw" + struct.pack("<i", handle) + data)
    return struct.unpack("<iI", p) if t == EXT_CMD and len(p) == 8 else (None, None)


def net_close(c, handle):
    t, p = ext_cmd(c, b"kx" + struct.pack("<i", handle))
    return result_of(t, p)


def net_event(c, handle, timeout=10):
    """The next socket event notified for handle: the event, the status, the
    length and the data notified, or None."""
    deadline = time.time() + timeout
    held = c.__dict__.setdefault("socket_notes", [])
    while True:
        for i, n in enumerate(held):
            h, event, status, length = struct.unpack("<iiiI", n[1:17])
            if h == handle:
                del held[i]
                return event, status, length, n[17:]
        n = note(c, max(0, deadline - time.time()))
        if n is None:
            return None
        if n[:1] == b"k" and len(n) >= 17:
            held.append(n)


def net_opened(c, kind, port, host=None, pem=None):
    """Opens a socket and waits for AFX_SOCKET_OPEN. Returns the handle and
    the OPEN status. The network task frees a closed socket's RAM after
    afx_socket_close() returns, so NO_MEMORY, or an empty reply for lack of
    memory, is tried again for 10 s. On a busy host it takes longer."""
    deadline = time.time() + 10
    while (r := net_open(c, kind, port, host, pem))[0] in (ERR_NO_MEMORY, None) and time.time() < deadline:
        time.sleep(0.1)
    r, h = r
    if r != 0:
        return None, r
    e = net_event(c, h, 30)
    return h, e[1] if e and e[0] == SOCKET_OPEN else None


def net_count(c, handle):
    """qemu-module's count of the socket's data: bytes, FNV-1a hash, largest
    DATA event, DATA events, and the AFX_SOCKET_OPEN status or 1 before it."""
    t, p = ext_cmd(c, b"ki" + struct.pack("<i", handle))
    return struct.unpack("<IIIIi", p)


def net_open_status(c, handle, timeout=30):
    """The socket's AFX_SOCKET_OPEN status as qemu-module saw it, from its
    reply rather than its notification, which can fail with NO_MEMORY."""
    deadline = time.time() + timeout
    while (status := net_count(c, handle)[4]) == 1 and time.time() < deadline:
        time.sleep(0.2)
    return status


# Longer than api_net.c's RESOLVE_MS with lwIP's settings.
LOOKUP_WAIT = 60


def net_tests(c, image, serial):
    net_start = serial.mark()
    servers = net_servers.Servers()
    port = servers.port
    ca = net_servers.pem("ca.pem")
    t, p = ext_install(c, image)
    check(module_state(c, b"qemu-module") == (RUNNING, 0), "qemu-module installed for the network tests")

    # TCP
    h, status = net_opened(c, b"t", port["echo"])
    check(status == 0, f"afx_tcp_connect() to the echo server, OPEN: {status}")
    if h is None:
        servers.close()
        return
    check(net_send(c, h, b"hello") == (0, 5), "afx_socket_send() on TCP")
    check(net_event(c, h) == (SOCKET_DATA, 0, 5, b"hello"), "DATA from the echo server")
    data = os.urandom(4000)
    check(net_send(c, h, data) == (0, NET_TX_MAX), f"afx_socket_send() sends the {NET_TX_MAX} bytes that fit")
    events = [net_event(c, h) for _ in range(2)]
    check(any(e and e[0] == SOCKET_WRITABLE for e in events), "WRITABLE after a partial send")
    deadline = time.time() + 5
    while net_count(c, h)[0] < NET_TX_MAX + 5 and time.time() < deadline:
        net_event(c, h, 0.2)
    check(net_count(c, h)[:2] == (NET_TX_MAX + 5, net_servers.fnv1a(b"hello" + data[:NET_TX_MAX])),
          "the echo server returns what was sent")
    mark = serial.mark()
    check(net_close(c, h) == 0, "afx_socket_close()")
    closed = time.time()
    check(net_close(c, h) == ERR_CLOSED, "afx_socket_close() of a closed socket is CLOSED")
    check(net_send(c, h, b"x") == (ERR_CLOSED, 0), "afx_socket_send() on a closed socket is CLOSED")
    check(net_event(c, h, 0.5) is None, "no event after afx_socket_close()")
    check(net_send(c, 9999, b"x")[0] == ERR_INVALID_HANDLE and net_close(c, 9999) == ERR_INVALID_HANDLE,
          "a handle Airfrog didn't provide is INVALID_HANDLE")
    check(serial.has(b"ext_net: Network task stopped", max(0.3, closed + 2 - time.time()), mark),
          "the network task stops within 2 s of the module closing its last socket")

    # A timer whose callback runs 60 ms of every 50 doesn't stop the network.
    # The callback spins to a time, and the limit also counts the work around
    # the spin, in which QEMU paused by a busy host counts as run time. So
    # the spin is 40 ms under the limit.
    t, p = ext_cmd(c, b"B" + struct.pack("<I", 60))
    busy, = struct.unpack("<i", p[4:8])
    start = time.time()
    h, status = net_opened(c, b"t", port["echo"])
    echoed = status == 0 and net_send(c, h, b"busy") == (0, 4) and net_event(c, h) == (SOCKET_DATA, 0, 4, b"busy")
    check(echoed and module_state(c, b"qemu-module") == (RUNNING, 0),
          f"a socket opens and echoes while a module's callbacks run back to back ({time.time() - start:.1f} s)")
    ext_cmd(c, b"S" + struct.pack("<i", busy))
    net_close(c, h)

    # Received data held for a slow module, and closed by the peer.
    ext_cmd(c, b"kz" + struct.pack("<I", 50))
    h, status = net_opened(c, b"t", port["source"])
    size = 65536
    net_send(c, h, struct.pack("<I", size))
    events = []
    while (e := net_event(c, h, 15)) and e[0] == SOCKET_DATA:
        events.append(e)
    ext_cmd(c, b"kz" + struct.pack("<I", 0))
    total, hash_, largest, pieces, _ = net_count(c, h)
    check(e == (SOCKET_CLOSED, ERR_CLOSED, 0, b""), "CLOSED when the peer closes, after its data")
    check(total == size and hash_ == net_servers.fnv1a(net_servers.pattern(size)),
          f"{size} bytes to a module that takes 50 ms for each DATA event, in order")
    check(0 < largest <= TRANSFER_MAX,
          f"DATA events of at most {TRANSFER_MAX:,} bytes ({pieces} events, largest {largest})")
    check(net_close(c, h) == ERR_CLOSED, "afx_socket_close() after CLOSED is CLOSED")

    # Failures
    h, status = net_opened(c, b"t", port["refused"])
    check(status == ERR_CONNECT_FAILED, "OPEN of a refused connection is CONNECT_FAILED")
    check(net_close(c, h) == ERR_CLOSED, "afx_socket_close() of a socket that failed to open is CLOSED")
    h, status = net_opened(c, b"t", 1, host="localhost")
    check(status == ERR_CONNECT_FAILED, "localhost resolves, and the refused connection is CONNECT_FAILED")
    h, status = net_opened(c, b"t", port["echo"], host="nothing.invalid")
    check(status == ERR_NOT_FOUND, "OPEN of a host name that doesn't resolve is NOT_FOUND")
    # QEMU doesn't answer ARP for an address it doesn't have.
    start = time.time()
    h, status = net_opened(c, b"t", 80, host="10.0.2.99")
    waited = time.time() - start
    limit = NET_MS["CONNECT_MS"] / 1000
    check(status == ERR_CONNECT_FAILED and limit - 1 <= waited < limit + 5,
          f"OPEN of a connection that gets no answer is CONNECT_FAILED after {limit:g} s ({waited:.1f} s)")

    # UDP
    h, status = net_opened(c, b"u", port["udp"])
    check(status == 0, "afx_udp_open(), OPEN")
    check(net_send(c, h, b"ping") == (0, 4), "afx_socket_send() of a datagram")
    check(net_event(c, h) == (SOCKET_DATA, 0, 4, b"ping"), "a datagram from the UDP echo server")
    check(net_send(c, h, bytes(UDP_DATAGRAM_MAX + 1))[0] == ERR_OUT_OF_RANGE,
          f"a datagram over {UDP_DATAGRAM_MAX:,} bytes is OUT_OF_RANGE")
    check(net_close(c, h) == 0, "afx_socket_close() of a UDP socket")

    # TLS. An open sets aside its handshake's peak (api_net.c COST_TLS),
    # which an Airfrog without PSRAM doesn't have with qemu-module running.
    # The open is then NO_MEMORY at once, without a socket.
    start = time.time()
    r, h = net_open(c, b"s", port["tls"], pem=ca)
    took = time.time() - start
    room = r == 0
    if not room:
        print("     Airfrog hasn't room for a TLS handshake. The TLS checks that need one are skipped")
        check(not spiram() and r == ERR_NO_MEMORY and took < 1 and note(c, 1) is None,
              f"afx_tls_connect() without room for its handshake is NO_MEMORY at once ({took:.2f} s), "
              f"without a socket event")
    if room:
        check(net_send(c, h, b"early")[0] == ERR_NOT_NOW,
              "afx_socket_send() before the handshake completes is NOT_NOW")
        e = net_event(c, h, 30)
        check(e and e[:2] == (SOCKET_OPEN, 0), "afx_tls_connect() with the test CA, OPEN")
        check(net_send(c, h, b"secret") == (0, 6), "afx_socket_send() on TLS")
        check(net_event(c, h) == (SOCKET_DATA, 0, 6, b"secret"), "DATA from the TLS echo server")
        check(net_close(c, h) == 0, "afx_socket_close() of a TLS socket")
        for p, name, what in ((net_servers.pem("other-ca.pem"), "tls", "from another CA"),
                              (ca, "wrong", "for another address"),
                              (b"", "tls", "not in the CA certificate bundle"),
                              (b"junk", "tls", "checked against a CA that isn't PEM")):
            h, status = net_opened(c, b"s", port[name], pem=p)
            check(status == ERR_TLS_FAILED, f"OPEN with a server certificate {what} is TLS_FAILED")
        # A download in 16 KB records to a slow module that sends meanwhile:
        # mbedTLS holds a record buffer and a send buffer at once.
        mark = serial.mark()
        ext_cmd(c, b"kz" + struct.pack("<I", 20))
        h, status = net_opened(c, b"s", port["tls-source"], pem=ca)
        size = 100000
        net_send(c, h, struct.pack("<I", size))
        while (e := net_event(c, h, 15)) and e[0] == SOCKET_DATA:
            net_send(c, h, bytes(100))
        ext_cmd(c, b"kz" + struct.pack("<I", 0))
        total, hash_, _, pieces, _ = net_count(c, h)
        net_close(c, h)
        over = serial.has(b"over the", 1, mark)
        check(status == 0 and total == size and hash_ == net_servers.fnv1a(net_servers.pattern(size)) and
              not over,
              f"TLS: {size} bytes in 16 KB records to a slow module that sends meanwhile, within the "
              f"memory set aside ({pieces} events, over: {over})")
        start = time.time()
        h, status = net_opened(c, b"s", port["silent"], pem=ca)
        waited = time.time() - start
        limit = NET_MS["HANDSHAKE_MS"] / 1000
        check(status == ERR_TLS_FAILED and limit - 1 <= waited < limit + 5,
              f"OPEN of a TLS connection whose handshake gets no answer is TLS_FAILED after {limit:g} s "
              f"({waited:.1f} s)")

    # A lookup that doesn't complete ends the open at its deadline
    # (api_net.c RESOLVE_MS, from lwIP's settings) and frees its slot. A QEMU
    # build never starts the lookup of this host name. TLS where there is
    # room, so the TLS places are full while the lookups wait.
    kind, pem, name = (b"s", ca, "TLS") if room else (b"t", None, "TCP")
    mark = serial.mark()
    hang = [net_open(c, kind, 443, host="lookup-hangs.invalid", pem=pem) for _ in range(NET_TLS)]
    limited = not room or net_open(c, b"s", port["tls"], pem=ca)[0] == ERR_LIMIT
    start = time.time()
    events = [net_event(c, h, LOOKUP_WAIT) for _, h in hang]
    waited = time.time() - start
    r, h = net_open(c, kind, 80, host="10.0.2.99", pem=pem)
    check(all(r == 0 for r, _ in hang) and limited and
          all(e and e[:2] == (SOCKET_OPEN, ERR_NOT_FOUND) for e in events) and
          serial.has(b"lookup timed out", 1, mark) and r == 0,
          f"{name} opens whose lookup doesn't complete end with NOT_FOUND at the lookup's deadline "
          f"({waited:.1f} s) and free their slots: opens {[r for r, _ in hang]}, {events}, then {r}")
    if r == 0:
        net_close(c, h)

    # Limits. Each socket sets aside what its received data can use, so free
    # RAM can end the opens with NO_MEMORY before the limit. A TLS connection
    # still connecting holds its place.
    if room:
        tls = [net_open(c, b"s", 80, host="10.0.2.99", pem=ca) for _ in range(NET_TLS)]
        check(all(r == 0 for r, _ in tls) and net_open(c, b"s", port["tls"], pem=ca)[0] == ERR_LIMIT,
              f"another TLS connection with {NET_TLS} connecting is LIMIT")
        for _, h in tls:
            net_close(c, h)
    tcp = []
    start = serial.mark()
    while len(tcp) <= NET_SOCKETS and (r := net_open(c, b"t", port["source"]))[0] == 0:
        tcp.append(r[1])
    # At NO_MEMORY the module's reply may not have room either, and is empty.
    check((r[0] == ERR_LIMIT and len(tcp) == NET_SOCKETS) or
          (r[0] in (ERR_NO_MEMORY, None) and 0 < len(tcp) < NET_SOCKETS),
          f"sockets until LIMIT or NO_MEMORY: {len(tcp)}, then {r[0]}")
    # One fewer leaves the module room for its replies and notifications.
    if r[0] != ERR_LIMIT and len(tcp) > 1:
        net_close(c, tcp.pop())
    # Room for one more TCP socket isn't room for a TLS handshake. The
    # network task frees the closed socket's memory after the close.
    if r[0] != ERR_LIMIT:
        time.sleep(0.5)
        t0 = time.time()
        tr, _ = net_open(c, b"s", port["tls"], pem=ca)
        took = time.time() - t0
        check(tr == ERR_NO_MEMORY and took < 1,
              f"afx_tls_connect() without room for its handshake is NO_MEMORY at once ({took:.2f} s)")

    # Every socket receiving for a slow module. Airfrog keeps serving. Near
    # NO_MEMORY the module's notification of an OPEN can fail, so its reply
    # reports the OPEN.
    opens = [net_open_status(c, h) for h in tcp]
    serial.mark()
    lost = serial.log[start:].count(b"k note lost")
    ext_cmd(c, b"kz" + struct.pack("<I", 50))
    mark = serial.mark()
    for h in tcp:
        net_send(c, h, struct.pack("<I", 1000000))
    served = []
    for _ in range(6):
        # Waits 1 s for a handle that isn't in use, which answers c's pings.
        net_event(c, -1, 1)
        d = opened(Client())
        served.append(status_of(f"GET / HTTP/1.1\r\nHost: {HOST}\r\n\r\n") == 200 and
                      d.command(GET_HW_INFO)[0] == AIRFROG_CMD)
        d.sock.close()
    no_mem = serial.has(b"no mem", 0.5, mark)
    check(all(s == 0 for s in opens) and all(served) and not no_mem,
          f"Airfrog serves while sockets receive for a slow module ({len(tcp)}): opens "
          f"{opens}, notifications lost {lost}, served {served}, no mem {no_mem}")
    ext_cmd(c, b"kz" + struct.pack("<I", 0))
    closed = net_close(c, tcp[0])
    h, status = net_opened(c, b"t", port["echo"])
    # The close's reply can be empty for lack of memory.
    check(closed in (0, None) and status == 0, f"a socket closed is free for another: {closed}, {status}")
    for h in tcp[1:]:
        net_close(c, h)

    # A stopped module's sockets are closed.
    t, p = ext_cmd(c, b"x")
    t, p = ext_install(c, image)
    again = [net_opened(c, b"t", port["echo"]) for _ in tcp]
    check(all(s == 0 for _, s in again), f"as many sockets after the module that had them stopped ({len(tcp)})")
    t, p = ext_cmd(c, b"x")

    # A socket keeps the module running, and its end can stop it.
    t, p = ext_install(c, image)
    ext_cmd(c, b"kz" + struct.pack("<I", 50))
    h, status = net_opened(c, b"t", port["source"])
    net_send(c, h, struct.pack("<I", 100000))
    t, p = ext_cmd(c, b"q")
    check(module_state(c, b"qemu-module") == (RUNNING, 0), "an open socket keeps the module running")
    start = time.time()
    while module_state(c, b"qemu-module") == (RUNNING, 0) and time.time() < start + 60:
        time.sleep(0.2)
    check(module_state(c, b"qemu-module") == (STOPPED, STOPPED_BY_EXTENSION),
          f"a module stops when its last socket closes ({time.time() - start:.1f} s)")
    while note(c, 0.5) is not None:
        pass
    c.socket_notes.clear()

    # A socket closed during its lookup, and one whose module stops during
    # it, are freed at the lookup's deadline though the lookup doesn't end.
    # The network task then stops.
    for how in ("closed", "whose module stops"):
        t, p = ext_install(c, image)
        r, h = net_open(c, b"t", 443, host="lookup-hangs.invalid")
        mark = serial.mark()
        start = time.time()
        if how == "closed":
            net_close(c, h)
        else:
            ext_cmd(c, b"x")
        # Reading notes answers the session's pings meanwhile.
        deadline = time.time() + LOOKUP_WAIT
        while not (stopped := serial.has(b"ext_net: Network task stopped", 0.5, mark)) and time.time() < deadline:
            note(c, 0.5)
        check(r == 0 and stopped,
              f"a socket {how} during its lookup is freed at the lookup's deadline ({time.time() - start:.1f} s)")

    check(b"mbedTLS uses" not in serial.log[net_start:],
          "every TLS socket's mbedTLS memory stays within what is set aside for it")

    # Each stop of the network task, with every socket freed, leaves nothing
    # set aside.
    serial.mark()
    left = re.findall(rb"Network task stopped, (\d+) bytes set aside", serial.log[net_start:])
    check(left and all(n == b"0" for n in left),
          f"nothing is left set aside when the network task stops: {[int(n) for n in left]}")
    servers.close()



def net_tests_unpaused(c, image, serial):
    """Runs net_tests(), and again when Airfrog stops qemu-module for a call over
    its limit, at most 3 times in all. A busy host pauses QEMU, and the pause
    counts in the call's time."""
    global failures
    before = failures
    for last in (False, False, True):
        start, out, error = serial.mark(), io.StringIO(), None
        try:
            with contextlib.redirect_stdout(out):
                net_tests(c, image, serial)
        except (struct.error, TypeError) as e:
            # The stopped module's reply is empty.
            error = e
        serial.mark()
        if last or b"ran over %d ms" % CALL_LIMIT_MS not in serial.log[start:]:
            break
        print("Running the network tests again: a call of qemu-module's ran over its limit")
        failures = before
        while note(c, 0.5) is not None:
            pass
        c.socket_notes.clear()
    print(out.getvalue(), end="")
    if error:
        raise error


# The status LED and the RGB LED. /qemu-leds reports what the status LED
# displays and the colours last sent to the RGB LED's driver.
RGB_MAX = c_values(os.path.join(V2, "components", "protocol", "command.h"), r"AF_RGB_MAX")["AF_RGB_MAX"]
LOCATE_S = c_values(os.path.join(V2, "components", "leds", "status_led.h"),
                    r"AF_LOCATE_MS")["AF_LOCATE_MS"] / 1000
RGB_CURRENT, RGB_BOOT = s.RGB_CURRENT, s.RGB_BOOT
STATUS_AUTO, STATUS_OFF, STATUS_ON = s.STATUS_LED_AUTO, s.STATUS_LED_OFF, s.STATUS_LED_ON
STATUS_LED_DISABLED = s.SETTING_STATUS_LED_DISABLED


def leds():
    """/qemu-leds: the status LED's pattern, whether it is lit, and the
    colours last sent to the RGB LED's driver, each 3 bytes."""
    sock, data = http(f"GET /qemu-leds HTTP/1.1\r\nHost: {HOST}\r\n\r\n")
    head, _, body = data.partition(b"\r\n\r\n")
    n = int(re.search(rb"(?i)content-length: *(\d+)", head).group(1))
    while len(body) < n:
        chunk = sock.recv(4096)
        if not chunk:
            break
        body += chunk
    sock.close()
    pattern, lit, count, *colours = body.decode().split(" ")
    colours = bytes.fromhex(colours[0]) if colours else b""
    return pattern, lit == "1", [colours[i:i + 3] for i in range(0, len(colours), 3)][:int(count)]


def status_pattern():
    return leds()[0]


def wait_pattern(want, timeout=2):
    """Whether the status LED displays want within timeout seconds."""
    deadline = time.time() + timeout
    while status_pattern() != want:
        if time.time() > deadline:
            return False
        time.sleep(0.05)
    return True


def sent():
    return leds()[2]


def rgb_of(p):
    """GET_RGB's max_count, colours and boot colours, or None when its
    length is wrong."""
    max_count, count = struct.unpack("<HH", p[:4])
    pos = 4 + 3 * count
    if len(p) < pos + 2:
        return None
    boot_count, = struct.unpack("<H", p[pos:pos + 2])
    if len(p) != pos + 2 + 3 * boot_count:
        return None
    colours = [p[4 + 3 * i:7 + 3 * i] for i in range(count)]
    boot = [p[pos + 2 + 3 * i:pos + 5 + 3 * i] for i in range(boot_count)]
    return max_count, colours, boot


def set_rgb_fields(flags, colours, count=None):
    return struct.pack("<HH", flags, len(colours) if count is None else count) + b"".join(colours)


def get_rgb(c):
    t, p = c.command(GET_RGB)
    return rgb_of(p) if t == AIRFROG_CMD else None


def status_mode(c):
    t, p = c.command(GET_STATUS_LED)
    return struct.unpack("<H", p)[0] if t == AIRFROG_CMD and len(p) == 2 else None


def set_status(c, mode):
    t, p = c.command(SET_STATUS_LED, struct.pack("<H", mode))
    return t == AIRFROG_CMD and p == b""


def set_disabled(c, disabled):
    """Sets STATUS_LED_DISABLED, keeping the other settings."""
    t, p = c.command(GET_SETTINGS)
    flags, = struct.unpack("<H", p[8:10])
    flags = flags | STATUS_LED_DISABLED if disabled else flags & ~STATUS_LED_DISABLED
    t, p = c.command(SET_SETTINGS, p[:8] + struct.pack("<H", flags) + p[10:])
    return t == AIRFROG_CMD and p == b""


def closes(cmd, fields):
    """Whether AIRFROG_CMD cmd with fields closes a new connection with 4000."""
    c = opened(Client())
    c.send(AIRFROG_CMD, struct.pack("<H", cmd) + fields)
    return c.closed_with() == 4000


RED, GREEN, BLUE = b"\xff\0\0", b"\0\xff\0", b"\0\0\xff"
# The boot colours led_tests() leaves for the run after the restart.
RESTART_BOOT = [b"\x11\x22\x33", b"\x44\x55\x66"]


def first_rgb():
    """The colours sent to the RGB LED and GET_RGB's, at the first start."""
    c = opened(Client())
    rgb = sent(), get_rgb(c)
    c.sock.close()
    return rgb


def blinks(timeout=2):
    """Whether the status LED is seen both lit and unlit within timeout
    seconds."""
    seen = set()
    deadline = time.time() + timeout
    while len(seen) < 2 and time.time() < deadline:
        seen.add(leds()[1])
        time.sleep(0.03)
    return len(seen) == 2


def update_led_tests():
    """The status LED during a firmware update which is abandoned and one
    which fails. The status LED is automatic and enabled before and after."""
    app = open(os.environ["AIRFROG_APP"], "rb").read()
    first_write = struct.pack("<I", 0) + app[:4096]
    c = opened(Client())
    set_status(c, STATUS_OFF)
    set_disabled(c, True)
    t, p = c.command(OTA_BEGIN, ota_begin_fields(app))
    time.sleep(0.2)
    check(t == AIRFROG_CMD and status_pattern() == "off", "OTA_BEGIN leaves the status LED as it was")
    t, p = c.command(OTA_WRITE, first_write)
    check(t == AIRFROG_CMD and wait_pattern("update") and blinks(),
          "the first OTA_WRITE starts the fast blink, over the override and the disabled setting")
    c.sock.close()
    check(wait_pattern("off"), "closing the connection ends the fast blink: the override again")
    c = opened(Client())
    set_status(c, STATUS_AUTO)
    set_disabled(c, False)
    check(wait_pattern("on"), "running after the abandoned update")
    # ESP-IDF's image check fails a damaged image whose SHA-256 the client
    # sent.
    bad = bytearray(app)
    bad[len(bad) // 2] ^= 0xFF
    t, p = c.command(OTA_BEGIN, ota_begin_fields(bytes(bad)))
    for o in range(0, len(bad), 4096):
        if t != AIRFROG_CMD:
            break
        t, p = c.command(OTA_WRITE, struct.pack("<I", o) + bad[o:o + 4096])
    check(t == AIRFROG_CMD and wait_pattern("update"), "the fast blink once the whole image is written")
    t, p = c.command(OTA_FINISH)
    check(error_of(t, p) == IMAGE_INVALID and wait_pattern("on"),
          "running after an update which fails ESP-IDF's image check")
    c.sock.close()


def led_tests(first):
    """The LED commands over the WebSocket, the priority and the RGB LED.
    first is first_rgb() at the first start. Leaves RESTART_BOOT as the boot
    colours and the status LED disabled."""
    c = opened(Client())
    check(first == ([bytes(3)], (RGB_MAX, [bytes(3)], [bytes(3)])),
          "at the first start the boot colours are one colour, off, and the on-board RGB LED is set to it")
    check(leds()[:2] == ("on", True), "the status LED is on while running")
    check(status_mode(c) == STATUS_AUTO, "GET_STATUS_LED: automatic")

    # The override.
    check(set_status(c, STATUS_OFF) and status_mode(c) == STATUS_OFF and wait_pattern("off") and
          not leds()[1], "SET_STATUS_LED off")
    check(set_status(c, STATUS_ON) and status_mode(c) == STATUS_ON and wait_pattern("on"), "SET_STATUS_LED on")
    t, p = c.command(SET_STATUS_LED, struct.pack("<H", 3))
    check(error_of(t, p) == OUT_OF_RANGE and status_mode(c) == STATUS_ON, "SET_STATUS_LED mode 3 is OUT_OF_RANGE")
    check(set_status(c, STATUS_AUTO) and status_mode(c) == STATUS_AUTO and wait_pattern("on"),
          "SET_STATUS_LED automatic")
    check(closes(SET_STATUS_LED, b"\0") and closes(SET_STATUS_LED, b"\0\0\0"),
          "SET_STATUS_LED of the wrong length closes with 4000")
    check(closes(GET_STATUS_LED, b"\0"), "GET_STATUS_LED with fields closes with 4000")

    # The disabled setting, and the override over it.
    check(set_disabled(c, True) and wait_pattern("off"), "STATUS_LED_DISABLED turns the status LED off")
    t, p = c.command(GET_SETTINGS)
    check(struct.unpack("<H", p[8:10])[0] & STATUS_LED_DISABLED, "GET_SETTINGS has STATUS_LED_DISABLED")
    check(set_status(c, STATUS_ON) and wait_pattern("on"), "the override is over the disabled setting")
    check(set_status(c, STATUS_AUTO) and wait_pattern("off"), "the disabled setting without the override")
    check(set_disabled(c, False) and wait_pattern("on"), "STATUS_LED_DISABLED cleared")

    # The access point over running, and the override over it.
    check(qemu_route("/qemu-ap?mode=1") and wait_pattern("ap"), "the access point over running")
    check(set_status(c, STATUS_ON) and wait_pattern("on"), "the override is over the access point")
    check(set_status(c, STATUS_AUTO) and set_disabled(c, True) and wait_pattern("off"),
          "the disabled setting is over the access point")
    check(set_disabled(c, False) and wait_pattern("ap"), "the access point once enabled again")
    check(qemu_route("/qemu-ap?mode=0") and wait_pattern("on"), "running once the access point ends")

    # The button's access point and locate over the override.
    set_status(c, STATUS_OFF)
    button(30000)
    check(wait_pattern("button-ap"), "the access point started with the button is over the override")
    t, p = c.command(LOCATE)
    check(t == AIRFROG_CMD and p == b"" and wait_pattern("locate"),
          "LOCATE is over the access point started with the button")
    button(0)
    check(closes(LOCATE, b"\0"), "LOCATE with fields closes with 4000")

    # Locate lasts LOCATE_S and starts again when LOCATE is sent during it.
    start = time.time()
    c.command(LOCATE)
    check(wait_pattern("locate"), "LOCATE is over the override")
    time.sleep(max(0, start + LOCATE_S - 1 - time.time()))
    check(status_pattern() == "locate", f"locate is displayed {LOCATE_S - 1:.0f} s after LOCATE")
    time.sleep(max(0, start + LOCATE_S + 1 - time.time()))
    check(status_pattern() == "off", f"locate ends {LOCATE_S:.0f} s after LOCATE")
    # c doesn't answer pings while the test waits, so each wait has a new
    # connection.
    start = time.time()
    c.command(LOCATE)
    time.sleep(LOCATE_S / 2)
    again = time.time()
    c.sock.close()
    c = opened(Client())
    t, p = c.command(LOCATE)
    time.sleep(max(0, start + LOCATE_S + 1 - time.time()))
    check(t == AIRFROG_CMD and status_pattern() == "locate", "LOCATE during the locate pattern starts it again")
    time.sleep(max(0, again + LOCATE_S + 1 - time.time()))
    check(status_pattern() == "off", f"locate ends {LOCATE_S:.0f} s after the second LOCATE")
    c.sock.close()
    c = opened(Client())
    set_status(c, STATUS_AUTO)
    check(wait_pattern("on"), "running once the override is cleared")
    update_led_tests()

    # The RGB LED. module_led_tests() left two current colours and the boot
    # colours one colour, off.
    t, p = c.command(SET_RGB, set_rgb_fields(RGB_CURRENT, [RED, GREEN]))
    check(t == AIRFROG_CMD and p == b"" and sent() == [RED, GREEN], "SET_RGB CURRENT sends the colours")
    check(get_rgb(c) == (RGB_MAX, [RED, GREEN], [bytes(3)]), "GET_RGB: the current colours")
    t, p = c.command(SET_RGB, set_rgb_fields(RGB_CURRENT, [BLUE]))
    check(t == AIRFROG_CMD and sent() == [BLUE], "SET_RGB sends only its colours")
    check(get_rgb(c) == (RGB_MAX, [BLUE, GREEN], [bytes(3)]), "LEDs after SET_RGB's colours keep theirs")
    t, p = c.command(SET_RGB, set_rgb_fields(RGB_BOOT, [GREEN, GREEN, BLUE]))
    check(t == AIRFROG_CMD and sent() == [BLUE] and get_rgb(c) == (RGB_MAX, [BLUE, GREEN], [GREEN, GREEN, BLUE]),
          "SET_RGB BOOT stores the boot colours without sending them")
    every = [bytes([i, 255 - i, i // 2]) for i in range(RGB_MAX)]
    t, p = c.command(SET_RGB, set_rgb_fields(RGB_CURRENT | RGB_BOOT, every))
    check(t == AIRFROG_CMD and sent() == every and get_rgb(c) == (RGB_MAX, every, every),
          f"SET_RGB CURRENT and BOOT with {RGB_MAX} colours")
    for flags, colours, what in ((0, [RED], "without a flag"), (4 | RGB_CURRENT, [RED], "with a reserved flag"),
                                 (RGB_CURRENT, [], "CURRENT without colours"),
                                 (RGB_BOOT, [], "BOOT without colours"),
                                 (RGB_CURRENT | RGB_BOOT, [], "CURRENT and BOOT without colours"),
                                 (RGB_BOOT, [RED] * (RGB_MAX + 1), f"with {RGB_MAX + 1} colours")):
        t, p = c.command(SET_RGB, set_rgb_fields(flags, colours))
        check(error_of(t, p) == OUT_OF_RANGE, f"SET_RGB {what} is OUT_OF_RANGE")
    check(sent() == every and get_rgb(c) == (RGB_MAX, every, every), "SET_RGB that fails changes nothing")
    check(closes(SET_RGB, set_rgb_fields(RGB_CURRENT, [RED], count=2)) and closes(SET_RGB, b"\1\0\1") and
          closes(SET_RGB, set_rgb_fields(RGB_CURRENT, [RED]) + b"\0"), "SET_RGB of the wrong length closes with 4000")
    check(closes(GET_RGB, b"\0"), "GET_RGB with fields closes with 4000")
    t, p = c.command(SET_RGB, set_rgb_fields(RGB_CURRENT | RGB_BOOT, RESTART_BOOT))
    check(t == AIRFROG_CMD and sent() == RESTART_BOOT and get_rgb(c) == (RGB_MAX, RESTART_BOOT + every[2:], RESTART_BOOT),
          "SET_RGB CURRENT and BOOT")
    check(set_disabled(c, True) and wait_pattern("off"), "the status LED disabled for the restart")
    c.sock.close()


def led_restarted():
    """What led_tests() left, after the restart."""
    c = opened(Client())
    check(sent() == RESTART_BOOT, "the boot colours are sent at Airfrog's start")
    check(get_rgb(c) == (RGB_MAX, RESTART_BOOT, RESTART_BOOT), "GET_RGB after the restart")
    check(wait_pattern("off"), "STATUS_LED_DISABLED is applied at Airfrog's start")
    check(status_mode(c) == STATUS_AUTO, "the override doesn't survive a restart")
    check(set_disabled(c, False) and wait_pattern("on"), "STATUS_LED_DISABLED cleared after the restart")
    c.sock.close()


def module_led_tests(c):
    """afx_status_led_set(), afx_rgb_set() and their afx_airfrog_get()
    commands, from qemu-module."""
    t, p = ext_cmd(c, b"j" + struct.pack("<H", STATUS_OFF))
    check(result_of(t, p) == 0 and status_mode(c) == STATUS_OFF and wait_pattern("off"),
          "afx_status_led_set() off")
    t, p = ext_cmd(c, b"g" + struct.pack("<H", GET_STATUS_LED))
    check(result_of(t, p) == 0 and p[4:] == struct.pack("<IH", 2, STATUS_OFF), "afx_airfrog_get() GET_STATUS_LED")
    t, p = ext_cmd(c, b"j" + struct.pack("<H", 3))
    check(result_of(t, p) == ERR_OUT_OF_RANGE and status_mode(c) == STATUS_OFF,
          "afx_status_led_set() mode 3 is OUT_OF_RANGE")
    t, p = ext_cmd(c, b"j" + struct.pack("<H", STATUS_AUTO))
    check(result_of(t, p) == 0 and status_mode(c) == STATUS_AUTO and wait_pattern("on"),
          "afx_status_led_set() automatic")

    before = get_rgb(c)
    t, p = ext_cmd(c, b"J" + struct.pack("<H", RGB_CURRENT) + GREEN + BLUE)
    check(result_of(t, p) == 0 and note(c) == b"rgb\0\0\0\0" and sent() == [GREEN, BLUE],
          "afx_rgb_set() CURRENT and its completion")
    t, p = ext_cmd(c, b"g" + struct.pack("<H", GET_RGB))
    want = [GREEN, BLUE] + before[1][2:]
    check(result_of(t, p) == 0 and rgb_of(p[8:]) == (RGB_MAX, want, before[2]), "afx_airfrog_get() GET_RGB")
    t, p = ext_cmd(c, b"K" + struct.pack("<H", RGB_BOOT) + RED)
    check(p == struct.pack("<ii", 0, ERR_IN_PROGRESS) and note(c) == b"rgb\0\0\0\0",
          "a second afx_rgb_set() while one is in progress is IN_PROGRESS")
    check(get_rgb(c) == (RGB_MAX, want, [RED]) and sent() == [GREEN, BLUE], "afx_rgb_set() BOOT")
    t, p = ext_cmd(c, b"J" + struct.pack("<H", RGB_BOOT) + bytes(3))
    check(result_of(t, p) == 0 and note(c) == b"rgb\0\0\0\0" and get_rgb(c) == (RGB_MAX, want, [bytes(3)]),
          "afx_rgb_set() BOOT and its completion")
    for flags, colours, what in ((0, [RED], "without a flag"), (RGB_BOOT | 0x100, [RED], "with a reserved flag"),
                                 (RGB_CURRENT, [], "CURRENT without colours"),
                                 (RGB_BOOT, [], "BOOT without colours"),
                                 (RGB_CURRENT, [RED] * (RGB_MAX + 1), f"with {RGB_MAX + 1} colours")):
        t, p = ext_cmd(c, b"J" + struct.pack("<H", flags) + b"".join(colours))
        check(result_of(t, p) == ERR_OUT_OF_RANGE and note(c, 0.3) is None,
              f"afx_rgb_set() {what} is OUT_OF_RANGE")


def restarted():
    check(wait_for_server(), "Airfrog's home page is served after the restart")
    find_host()
    led_restarted()
    c = opened(Client())
    check(module_state(c, b"qemu-module") == (RUNNING, 0), "qemu-module is started at Airfrog's start")
    check(module_state(c, b"qemu-idle") == (STOPPED, STOPPED_BY_EXTENSION) and
          module_state(c, b"qemu-import") == (NOT_STARTED, INCOMPATIBLE_FIRMWARE),
          "modules that stop at once or can't start, at Airfrog's start")
    t, p = ext_cmd(c, b"lbefore")
    before = p[8:12]
    t, p = ext_cmd(c, b"b")
    check(len(before) == 4 and p == struct.pack("<I", struct.unpack("<I", before)[0] + 1),
          "saved values are kept across a restart")
    t, p = ext_cmd(c, b"lk1")
    check(p[8:] == b"abc", "every saved value is kept across a restart")
    t, p = c.command(GET_HW_INFO)
    model, = struct.unpack("<H", p[18:20])
    image = module_image("qemu-module", model)
    t, p = ext_install(c, image)
    t, p = ext_cmd(c, b"lk1")
    check(module_state(c, b"qemu-module") == (RUNNING, 0) and p[8:] == b"abc",
          "an update keeps the saved values")
    t, p = c.command(EXT_REMOVE, text(b"qemu-module"))
    check(t == AIRFROG_CMD and p == b"", "EXT_REMOVE of a running module")
    t, p = ext_cmd(c, b"e")
    check(error_of(t, p) == OUT_OF_RANGE, "EXT_CMD to the removed extension is OUT_OF_RANGE")
    t, p = ext_install(c, image)
    t, p = ext_cmd(c, b"lk1")
    t2, p2 = ext_cmd(c, b"b")
    check(result_of(t, p) == ERR_NOT_FOUND and p2 == struct.pack("<I", 1),
          "a removed extension's saved values are deleted")
    for name in (b"qemu-module", b"qemu-idle", b"qemu-import"):
        c.command(EXT_REMOVE, text(name))
    t, p = c.command(GET_EXTENSIONS)
    check(t == AIRFROG_CMD and p == b"\0\0", "every extension removed")
    print(f"{failures} failed")
    return 1 if failures else 0


def pin(name):
    return name.encode().ljust(8, b"\0")


def hello_of(p):
    """HELLO's fields."""
    rev, flags, max_transfer = struct.unpack("<HHI", p[:8])
    interface, count = struct.unpack("<HH", p[44:48])
    keys = [p[48 + 32 * i:80 + 32 * i].hex() for i in range(count)]
    pos = 48 + 32 * count
    n, = struct.unpack("<H", p[pos:pos + 2])
    assert len(p) == pos + 2 + n
    return {"rev": rev, "flags": flags, "max": max_transfer, "ns": p[8:24],
            "salt": p[24:40], "iterations": struct.unpack("<I", p[40:44])[0],
            "interface": interface, "keys": keys, "manifest": p[pos + 2:].decode()}


def hello(c):
    assert c.status == 101, f"WebSocket status {c.status}"
    t, p = c.recv()
    assert t == HELLO
    return hello_of(p)


def qemu_route(path):
    """Requests a firmware test route, for example /qemu-ap."""
    return status_of(f"GET {path} HTTP/1.1\r\nHost: {HOST or IP}\r\n\r\n") == 200


def ap_client(**kwargs):
    """A connection that Airfrog counts as over the access point."""
    assert qemu_route("/qemu-ap?session=1")
    return Client(**kwargs)


def button(ms):
    """Presses the recovery button, with ms of the access point's rights."""
    assert qemu_route(f"/qemu-button?ms={ms}")


def password_fields(k, salt, session=None):
    """SET_PASSWORD's fields: K, encrypted with session's key S when logged
    in, and the salt."""
    if session:
        pad = hmac.new(session, s.PASSWORD_LABEL.encode() + salt, hashlib.sha256).digest()
        k = bytes(a ^ b for a, b in zip(k, pad))
    return k + salt


def opened(c):
    """HELLO and the first TARGET of a connection without a password."""
    hello(c)
    t, _ = c.recv()
    assert t == TARGET
    return c


def login(c, h, k):
    nc = os.urandom(16)
    proof = hmac.new(k, b"login" + h["ns"] + nc, hashlib.sha256).digest()
    c.send(LOGIN, nc + proof)
    c.session = hmac.new(k, b"session" + h["ns"] + nc, hashlib.sha256).digest()
    t, p = c.recv()
    assert t == LOGIN
    c.rx_signed = True
    return p == hmac.new(k, b"airfrog" + h["ns"] + nc, hashlib.sha256).digest()


def wait_target(c, cond, timeout=30):
    """Reads messages until a TARGET for which cond holds arrives."""
    deadline = time.time() + timeout
    try:
        while True:
            if c.target and cond(c.target):
                return True
            left = deadline - time.time()
            if left <= 0:
                return False
            c.sock.settimeout(left)
            c.target = None
            c.recv()
    except (socket.timeout, Closed):
        return False
    finally:
        c.sock.settimeout(10)


def identified(c, timeout=30):
    return wait_target(c, lambda t: t.state == 1, timeout)


def pb_packet(cmd_id, size, transfer, args=b""):
    return struct.pack("<IIBBHI", 0x431FD10B, 7, cmd_id, size, 0, transfer) + args.ljust(16, b"\0")


def pb(c, cmd_id, size, transfer, args=b"", out=b"", timeout=0):
    """Runs a PICOBOOT command over SWD and returns its status and IN data."""
    t, p = c.target_cmd(PICOBOOT_RP2350_SWD, 1,
                        struct.pack("<I", timeout) + pb_packet(cmd_id, size, transfer, args) + out)
    assert t == TARGET_CMD, (t, p)
    return struct.unpack("<I", p[4:8])[0], p[16:]


def reset_pins(c, boot):
    """Resets the simulated RP2350 with J1-4, and J1-6 when boot is set."""
    fields = pin("J1-4") + struct.pack("<HH", 1, 20)
    fields += (pin("J1-6") if boot else bytes(8)) + struct.pack("<HHHH", 1, 0, 50, 0)
    return c.target_cmd(RESET, 3, fields)


def onerom_image():
    """One ROM's onerom_info_t at 0x200 of flash, its metadata naming
    fire-24-c, and an image block the bootrom boots."""
    image = bytearray(b"\xff" * 0x1000)
    info = b"ORRM" + struct.pack("<HHH", 0, 8, 0)
    image[0x200:0x200 + len(info)] = info
    image[0x200 + 28:0x200 + 32] = struct.pack("<I", FLASH + 0x400)
    image[0x200 + 40:0x200 + 42] = struct.pack("<H", 0xFFFF)
    image[0x1C0:0x1CC] = struct.pack("<III", 0xFFFFDED3, 0x00010142, 0xAB123579)
    image[0x400:0x410] = b"ONEROM_METADATA\0"
    image[0x400 + 20:0x400 + 24] = struct.pack("<I", FLASH + 0x500)
    image[0x500:0x504] = struct.pack("<I", FLASH + 0x600)
    image[0x600:0x60A] = b"fire-24-c\0"
    return bytes(image)


def target_tests(c):
    """The services, with the simulated RP2350. c holds the claim."""
    st, f = pb(c, 0x8B, 16, 32, struct.pack("<II", 1, 1))
    check(st == 0 and struct.unpack("<5I", f[:20]) == (4, 1, 1, 0x7B248F06, 0x5A1D3E9C),
          "GET_INFO INFO_SYS CHIP_INFO, an RP2350A")
    st, f = pb(c, 0x84, 8, 16, struct.pack("<II", FLASH, 16))
    check(st == 0 and f == b"\xff" * 16, "READ of erased flash")
    st, _ = pb(c, 0x03, 8, 0, struct.pack("<II", FLASH, 0x10000))
    check(st == 0, "FLASH_ERASE 64 KB")
    data = bytes((i * 7) & 0xFF for i in range(4096))
    st, _ = pb(c, 0x05, 8, 4096, struct.pack("<II", FLASH + 0x1000, 4096), data)
    check(st == 0, "WRITE 4 KB of flash")
    st, f = pb(c, 0x84, 8, 4096, struct.pack("<II", FLASH + 0x1000, 4096))
    check(st == 0 and f == data, "READ the flash back")
    st, _ = pb(c, 0x05, 8, 4, struct.pack("<II", 0x20080000, 4), b"1234")
    check(st == 4, "WRITE to Airfrog's work area is INVALID_ADDRESS")
    st, f = pb(c, 0x8B, 16, 16, struct.pack("<II", 3, 0xE48BFF59))
    check(st == 0 and struct.unpack("<4I", f) == (3, 0xFFFFFFFF, 0, 0), "GET_INFO UF2_TARGET_PARTITION")
    t, p = c.target_cmd(PICOBOOT_RP2350_SWD, 1, struct.pack("<I", 0) + pb_packet(0x84, 8, 4097, struct.pack("<II", FLASH, 4097)))
    check(error_of(t, p) == OUT_OF_RANGE, "dTransferLength over max_transfer is OUT_OF_RANGE")
    t, p = c.target_cmd(PICOBOOT_RP2350_SWD, 2)
    check(t == TARGET_CMD and p == b"", "INTERFACE_RESET")
    t, p = c.target_cmd(4, 1, struct.pack("<I", 0) + pb_packet(0x84, 8, 16, struct.pack("<II", FLASH, 16)))
    check(error_of(t, p) == NOT_OFFERED, "PICOBOOT_ORICP without One ROM's protocol is NOT_OFFERED")

    # SWD_MEMORY reads the boot ROM's magic.
    t, p = c.target_cmd(SWD_MEMORY, 1, struct.pack("<IIHH", 0x10, 4, 4, 0))
    check(t == TARGET_CMD and p[:3] == b"Mu\x02", "SWD_MEMORY READ of 4 bytes")
    t, p = c.target_cmd(SWD_MEMORY, 1, struct.pack("<IIHH", 0x11, 2, 1, 0))
    check(t == TARGET_CMD and p == b"u\x02", "SWD_MEMORY READ of bytes")
    t, p = c.target_cmd(SWD_MEMORY, 1, struct.pack("<IIHH", 0x11, 2, 2, 0))
    check(error_of(t, p) == OUT_OF_RANGE, "SWD_MEMORY READ misaligned is OUT_OF_RANGE")
    t, p = c.target_cmd(SWD_MEMORY, 1, struct.pack("<IIHH", 0x10, 4097, 1, 0))
    check(error_of(t, p) == OUT_OF_RANGE, "SWD_MEMORY READ over max_transfer is OUT_OF_RANGE")
    ram = 0x20000100
    t, p = c.target_cmd(SWD_MEMORY, 2, struct.pack("<IHH", ram, 4, 0) + b"\xde\xad\xbe\xef")
    check(t == TARGET_CMD and p == b"", "SWD_MEMORY WRITE of a word")
    t, p = c.target_cmd(SWD_MEMORY, 2, struct.pack("<IHH", ram + 5, 1, 0) + b"\x11\x22\x33")
    check(t == TARGET_CMD and p == b"", "SWD_MEMORY WRITE of bytes")
    t, p = c.target_cmd(SWD_MEMORY, 2, struct.pack("<IHH", ram + 8, 2, 0) + b"\x44\x55")
    check(t == TARGET_CMD and p == b"", "SWD_MEMORY WRITE of a halfword")
    t, p = c.target_cmd(SWD_MEMORY, 1, struct.pack("<IIHH", ram, 12, 1, 0))
    check(t == TARGET_CMD and p[:4] == b"\xde\xad\xbe\xef" and p[5:8] == b"\x11\x22\x33" and
          p[8:10] == b"\x44\x55",
          "SWD_MEMORY READ returns what WRITE wrote")
    t, p = c.target_cmd(SWD_MEMORY, 2, struct.pack("<IHH", ram + 2, 4, 0) + bytes(4))
    check(error_of(t, p) == OUT_OF_RANGE, "SWD_MEMORY WRITE misaligned is OUT_OF_RANGE")
    t, p = c.target_cmd(SWD_MEMORY, 2, struct.pack("<IHH", ram, 4, 0) + bytes(6))
    check(error_of(t, p) == OUT_OF_RANGE, "SWD_MEMORY WRITE of a partial word is OUT_OF_RANGE")
    t, p = c.target_cmd(SWD_MEMORY, 2, struct.pack("<IHH", ram, 4, 0) + bytes(4097 // 4 * 4 + 4))
    check(error_of(t, p) == OUT_OF_RANGE, "SWD_MEMORY WRITE over max_transfer is OUT_OF_RANGE")
    t, p = c.target_cmd(SWD_MEMORY, 2, struct.pack("<IHH", ram, 4, 0))
    check(error_of(t, p) == OUT_OF_RANGE, "SWD_MEMORY WRITE without data is OUT_OF_RANGE")

    # REBOOT2 into the bootloader. TARGET follows when Airfrog detects it,
    # then again once identification has run.
    st, _ = pb(c, 0x0A, 16, 0, struct.pack("<IIII", 2, 10, 0, 0))
    check(st == 0, "REBOOT2 into the bootloader")
    check(wait_target(c, lambda t: t.state == 0), "TARGET IDENTIFYING after REBOOT2")
    start = time.time()
    check(wait_target(c, lambda t: t.state == 1 and (3, 0) in t.services),
          "TARGET with the bootloader's PICOBOOT after REBOOT2")
    took = time.time() - start
    check(took < 3, f"identified after the boot window ({took:.1f} s)")
    st, f = pb(c, 0x84, 8, 4096, struct.pack("<II", FLASH + 0x1000, 4096))
    check(st == 0 and f == data, "the flash is kept over the reset")

    # With an image but without One ROM, REBOOT2 boots firmware that Airfrog
    # doesn't recognise.
    block = struct.pack("<III", 0xFFFFDED3, 0x00010142, 0xAB123579)
    image = bytes(0x1C0) + block + bytes(0x200 - 0x1C0 - len(block))
    st, _ = pb(c, 0x05, 8, len(image), struct.pack("<II", FLASH, len(image)), image)
    check(st == 0, "WRITE an image's block")
    st, _ = pb(c, 0x0A, 16, 0, struct.pack("<IIII", 0, 10, 0, 0))
    check(st == 0, "REBOOT2 into firmware")
    check(wait_target(c, lambda t: t.state == 0), "TARGET IDENTIFYING")
    check(identified(c), "TARGET IDENTIFIED")
    tg = c.target
    check(tg.firmware == 0 and (3, 0) not in tg.services and (2, 0) in tg.services,
          "firmware running: SWD_MEMORY, without the bootloader's PICOBOOT")
    t, p = c.request(CLAIM)
    t, p = c.target_cmd(PICOBOOT_RP2350_SWD, 1, struct.pack("<I", 0) + pb_packet(0x84, 8, 16, struct.pack("<II", FLASH, 16)))
    check(error_of(t, p) == NOT_OFFERED, "PICOBOOT_RP2350_SWD with firmware running is NOT_OFFERED")

    # RESET_PINS into the bootloader, then One ROM's image in flash.
    t, p = reset_pins(c, True)
    check(t == TARGET_CMD and p == b"" and c.target.state == 0,
          "RESET_PINS: TARGET IDENTIFYING before the response")
    check(wait_target(c, lambda t: t.state == 1 and (3, 0) in t.services), "the bootloader after RESET_PINS")
    image = onerom_image()
    st, _ = pb(c, 0x03, 8, 0, struct.pack("<II", FLASH, 0x1000))
    st2, _ = pb(c, 0x05, 8, len(image), struct.pack("<II", FLASH, len(image)), image)
    check(st == 0 and st2 == 0, "WRITE One ROM's information block")
    t, p = reset_pins(c, False)
    check(t == TARGET_CMD, "RESET_PINS into firmware")
    check(wait_target(c, lambda t: t.state == 1 and t.firmware == ONEROM),
          "One ROM found over SWD")
    tg = c.target
    check(tg.fw_flags == 1, "One ROM running")
    check((1, 0) in tg.services and (4, 0) not in tg.services,
          "fire-24-c's pin map supports every RESET operation, and ORICP doesn't respond")
    t, p = c.command(GET_PIN_MAP)
    board, reset_ms, delay, hold, count = struct.unpack("<IHHHH", p[:12])
    check(t == AIRFROG_CMD and board == 0x100 and (reset_ms, delay, hold) == (20, 10, 100) and count == 6,
          "GET_PIN_MAP: fire-24-c, identified from One ROM's hw_rev")
    entries = [p[12 + 24 * i:36 + 24 * i] for i in range(count)]
    check(entries[1][:16] == b"RUN\0\0\0\0\0J1-4\0\0\0\0" and struct.unpack("<HH", entries[1][16:20]) == (1, 1),
          "GET_PIN_MAP: RUN is J1-4, reset, active low")

    # IDENTIFY over One ROM's own protocol, which doesn't respond in QEMU.
    t, p = c.request(IDENTIFY, struct.pack("<HHI", 1, 1, ONEROM))
    check(t == IDENTIFY and p == struct.pack("<HH", 1, 2), "IDENTIFY: One ROM's protocol doesn't respond")
    check(c.target.state == 1 and c.target.firmware == 0 and c.target.swd == 0,
          "TARGET before IDENTIFY's response, without SWD")
    t, p = c.request(IDENTIFY, struct.pack("<HHI", 0, 1, ONEROM_LAB))
    check(error_of(t, p) == OUT_OF_RANGE, "IDENTIFY listing One ROM Lab is OUT_OF_RANGE")
    t, p = c.request(IDENTIFY, struct.pack("<HH", 0, 0))
    check(t == IDENTIFY and p == b"\0\0" and c.target.firmware == ONEROM, "IDENTIFY as after a reset")

    # RESET_BOOT with the pin map.
    t, p = c.target_cmd(RESET, 2)
    check(t == TARGET_CMD and p == b"", "RESET_BOOT")
    check(wait_target(c, lambda t: t.state == 1 and (3, 0) in t.services and t.fw_flags == 0),
          "One ROM's bootloader after RESET_BOOT")

    # GPIO
    t, p = c.target_cmd(GPIO, 1, pin("SEL_B") + struct.pack("<HH", 2, 0))
    check(t == TARGET_CMD and p == b"", "GPIO SET of a pin map name")
    t, p = c.target_cmd(GPIO, 2, pin("J1-10"))
    check(t == TARGET_CMD and len(p) == 4 and p[0] in (1, 2), "GPIO GET")
    t, p = c.target_cmd(GPIO, 2, pin("J1-4"))
    check(error_of(t, p) == OUT_OF_RANGE, "GPIO GET of J1-4 is OUT_OF_RANGE")
    t, p = c.target_cmd(GPIO, 1, pin("J1-6") + struct.pack("<HH", 2, 0))
    check(error_of(t, p) == OUT_OF_RANGE, "GPIO SET of J1-6 high is OUT_OF_RANGE")
    t, p = c.target_cmd(GPIO, 1, pin("J3-1") + struct.pack("<HH", 0, 0))
    check(error_of(t, p) == OUT_OF_RANGE, "GPIO SET of an unknown pin is OUT_OF_RANGE")
    t, p = c.request(RELEASE)
    check(t == RELEASE, "RELEASE releases the lines")


def wait_for_server():
    deadline = time.time() + 60
    while time.time() < deadline:
        try:
            if status_of(f"GET / HTTP/1.1\r\nHost: {IP}\r\n\r\n") == 200:
                return True
        except OSError:
            pass
        time.sleep(1)
    return False


def find_host():
    """Reads Airfrog's hostname with its IPv4 address as Host."""
    global HOST
    c = opened(Client(host=IP))
    t, p = c.command(GET_HOSTNAME)
    HOST = texts_of(p)[0]
    c.sock.close()


def main():
    check(wait_for_server(), "Airfrog's home page is served")
    find_host()
    check(re.fullmatch("airfrog-[0-9a-f]{4}", HOST) is not None,
          f"the default hostname is airfrog- and 4 hex digits ({HOST})")
    first = first_rgb()

    # First, while no session is open and no extension is installed, so the
    # memory is free for heap() to fill.
    memory_tests()
    refusal_tests()
    stall_tests()

    # Host and Origin
    check(status_of(f"GET / HTTP/1.1\r\nHost: {HOST}.local:80\r\n\r\n") == 200, f"Host {HOST}.local:80")
    check(status_of("GET / HTTP/1.1\r\nHost: 10.0.2.15\r\n\r\n") == 200, "Host the IPv4 address")
    check(status_of("GET / HTTP/1.1\r\nHost: 10.0.2.16\r\n\r\n") == 421, "421 for another IPv4 address")
    check(status_of("GET /logo.png HTTP/1.1\r\nHost: evil.example\r\n\r\n") == 421, "421 for another Host")
    check(status_of("GET / HTTP/1.1\r\nHost: [fe80::1]:80\r\n\r\n") == 421, "421 for another IPv6 address")
    for path, host in (("/", HOST), ("/logo.png", HOST), ("/favicon.png", HOST),
                       ("/nothing", HOST), ("/api/nothing", HOST), ("/", "evil.example")):
        head = headers_of(f"GET {path} HTTP/1.1\r\nHost: {host}\r\n\r\n")
        check("\r\nconnection: close" in head, f"Connection: close for {path} at {host}")
    # headers_of lowercases the headers.
    head = headers_of(f"GET / HTTP/1.1\r\nHost: {HOST}\r\n\r\n") + "\r\n"
    check("\r\ncontent-security-policy: frame-ancestors https://airfrog.org https://onerom.org http://127.0.0.1:*\r\n"
          in head, "the home page limits the sites that can frame it")
    for path in ("/setup.js", "/logo.png"):
        check("content-security-policy" not in headers_of(f"GET {path} HTTP/1.1\r\nHost: {HOST}\r\n\r\n"),
              f"{path} doesn't send the frame limit")
    for path in ("/", "/nothing"):
        sock, data = http(f"GET {path} HTTP/1.1\r\nHost: {HOST}\r\n\r\n")
        start = time.time()
        head, _, body = data.partition(b"\r\n\r\n")
        length = int(re.search(rb"(?i)\r\ncontent-length: *(\d+)", head).group(1))
        sock.settimeout(5)
        try:
            while chunk := sock.recv(4096):
                body += chunk
            ended = time.time() - start
        except OSError:
            ended = None
        sock.close()
        check(ended is not None and CLOSE_AFTER_MS / 1000 - 0.1 <= ended < (CLOSE_AFTER_MS + CLOSE_WAIT_MS) / 1000 + 1
              and len(body) == length,
              f"Airfrog closes a connection left open after {path} after {CLOSE_AFTER_MS} ms, after its "
              f"{length}-byte body ({'not closed' if ended is None else f'{ended:.1f} s'})")
    check(Client(host="evil.example").status == 421, "WebSocket with another Host")
    check(Client(origin="http://evil.example").status == 403, "WebSocket with another Origin")
    check(Client(protocol=None).status == 400, "WebSocket without the subprotocol")
    c = Client(origin=f"http://{HOST}", protocol="x, airfrog-v1")
    check(c.status == 101 and "Sec-WebSocket-Protocol: airfrog-v1" in c.headers, "WebSocket opens")

    # HELLO and TARGET without a password
    h = hello(c)
    check(h["rev"] == 1 and h["flags"] == 0 and h["max"] == 4096, "HELLO")
    check(h["interface"] == STATION and h["keys"] == os.environ["AIRFROG_KEYS"].split(",")
          and h["manifest"] == os.environ["AIRFROG_MANIFEST"],
          "HELLO: over the station, with the release keys and the Airfrog manifest's address")
    check(h["ns"] == bytes(16) and h["salt"] == bytes(16) and h["iterations"] > 0,
          "HELLO without a password: ns and salt are 0, with Airfrog's iterations")
    t, p = c.recv()
    check(t == TARGET and c.target.length_ok, "TARGET sent after HELLO")
    check(identified(c), "the target is identified")
    t, p = c.request(TARGET)
    tg = Target(p)
    check(t == TARGET and tg.state == 1 and tg.swd == BOOTSEL_SWD and tg.targetid == RP2350_TARGETID,
          "TARGET: an RP2350 over SWD")
    check(tg.firmware == 0 and tg.fw_flags == 0 and tg.services == [(1, 3), (2, 0), (3, 0), (6, 0)],
          "TARGET: RESET_PINS, SWD_MEMORY, PICOBOOT_RP2350_SWD and GPIO")

    # Airfrog's internal JS setup module
    sock, data = http(f"GET /setup.js HTTP/1.1\r\nHost: {HOST}\r\n\r\n")
    head, _, body = data.partition(b"\r\n\r\n")
    sock.settimeout(10)
    while len(body) < 200:
        chunk = sock.recv(4096)
        if not chunk:
            break
        body += chunk
    sock.close()
    vendored = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "apps",
                                 "airfrog", "main", "vendor", "setup.js"), "rb").read()
    check(head.startswith(b"HTTP/1.1 200") and b"content-type: text/javascript" in head.lower()
          and body[:200] == vendored[:200], "GET /setup.js serves the vendored setup.js")

    # AIRFROG_CMD
    t, p = c.command(GET_HW_INFO)
    chip, = struct.unpack("<H", p[:2])
    flash, psram = struct.unpack("<II", p[4:12])
    check(t == AIRFROG_CMD and len(p) == 36 and chip in s.CHIP_NAMES and flash == 8 << 20,
          "GET_HW_INFO")
    check(p[20:24] == b"4146" and all(c in b"0123456789ABCDEF" for c in p[24:36]),
          f"GET_HW_INFO serial number {p[20:36].decode()}")
    check((psram > 0) == spiram(), f"GET_HW_INFO psram {psram} bytes, CONFIG_SPIRAM {spiram()}")
    model, = struct.unpack("<H", p[s.HW_INFO_MODEL_OFFSET:s.HW_INFO_MODEL_OFFSET + 2])
    check(model == int(os.environ["AIRFROG_MODEL"]) and chip == build_chip(),
          f"GET_HW_INFO model {model} on chip {chip}")
    t, p = c.command(GET_FW_INFO)
    commit_len, = struct.unpack("<H", p[44:46])
    check(t == AIRFROG_CMD and p[:3] == bytes([0, 2, 0]) and p[4] >= 1 and tuple(p[8:11]) == WAMR,
          f"GET_FW_INFO, WAMR {WAMR}, commit '{p[46:46 + commit_len].decode()}'")
    version, commit = factory_built()
    check(images_of(p) == (version, commit, commit),
          f"GET_FW_INFO's factory app version and commit and bootloader commit {images_of(p)}")
    app_sha256 = hashlib.sha256(open(os.environ["AIRFROG_APP"], "rb").read()).digest()
    check(p[12:44] == app_sha256, "GET_FW_INFO's sha256 is the running app's")
    t, p = c.command(GET_WIFI_STA)
    check(t == AIRFROG_CMD and len(p) == 44 and p[:2] == b"\0\0", "GET_WIFI_STA, disabled in QEMU")
    t, p = c.command(GET_WIFI_AP)
    check(t == AIRFROG_CMD and len(p) >= 26 and p[:2] == b"\0\0", "GET_WIFI_AP, off in QEMU")
    t, p = c.command(GET_HOSTNAME)
    check(t == AIRFROG_CMD and p == text(HOST.encode()) * 2,
          "GET_HOSTNAME: the hostname in use and the configured hostname, both the default")
    t, p = c.command(LOOKUP_HOSTNAME, text(b"frog"))
    check(t == AIRFROG_CMD and p == bytes(4), "LOOKUP_HOSTNAME without mDNS in QEMU: no device")
    t, p = c.command(LOOKUP_HOSTNAME, text(b"-frog"))
    check(error_of(t, p) == OUT_OF_RANGE, "LOOKUP_HOSTNAME of a name starting with a hyphen is OUT_OF_RANGE")
    t, p = c.command(GET_PIN_MAP)
    check(t == AIRFROG_CMD and p == bytes(12), "GET_PIN_MAP without a board")
    t, p = c.command(GET_BOARDS)
    b = boards_of(p) if t == AIRFROG_CMD else None
    check(b is not None and len(b) == 20 and b[:4] == [(1, "Pico", ""), (2, "Pico 2", ""), (3, "Blue Pill", ""),
                                                      (4, "Black Pill", "")]
          and b[4] == (0x100, "One ROM", "fire-24-c") and b[19] == (0x10F, "One ROM", "fire-40-c"),
          f"GET_BOARDS, {len(p)} bytes")
    t, p = c.command(GET_SETTINGS)
    check(t == AIRFROG_CMD and p == struct.pack("<IHHHHIHH", 0, 0xFFFF, 1000, 0, 25, 3600, 10, 0),
          "GET_SETTINGS defaults, recovery off, with the automatic boot window of 25 ms")
    t, p = c.command(WIFI_SCAN, struct.pack("<H", 0))
    check(t == AIRFROG_CMD and p == struct.pack("<HH", 0, 0), "WIFI_SCAN before a scan")
    t, p = c.command(WIFI_SCAN, struct.pack("<H", 1))
    check(t == AIRFROG_CMD and p == struct.pack("<HH", 3, 0), "WIFI_SCAN fails without WiFi in QEMU")
    t, p = c.command(WIFI_AP_STOP)
    check(t == AIRFROG_CMD and p == b"", "WIFI_AP_STOP, without an access point in QEMU")
    t, p = c.command(SET_WIFI_STA, bytes(20) + text(b"home") + text(b"short"))
    check(error_of(t, p) == OUT_OF_RANGE, "SET_WIFI_STA with a 5-byte password is OUT_OF_RANGE")
    t, p = c.command(SET_HOSTNAME, text(b"-frog"))
    check(error_of(t, p) == OUT_OF_RANGE, "SET_HOSTNAME starting with a hyphen is OUT_OF_RANGE")

    # Settings: a fixed board, then automatic again.
    t, p = c.command(SET_SETTINGS, struct.pack("<IHHHHIHH", 5, 0xFFFF, 1000, 0, 0, 3600, 10, 0))
    check(error_of(t, p) == OUT_OF_RANGE, "SET_SETTINGS with an unknown board is OUT_OF_RANGE")
    t, p = c.command(SET_SETTINGS, struct.pack("<IHHHHIHH", 3, 0xFFFF, 1000, 0, 0, 3600, 10, 0))
    check(t == AIRFROG_CMD and wait_target(c, lambda t: (1, 1) in t.services and (1, 2) not in t.services),
          "SET_SETTINGS Blue Pill: RESET without RESET_BOOT")
    t, p = c.command(GET_PIN_MAP)
    check(struct.unpack("<IHHHH", p[:12]) == (3, 20, 0, 0, 3) and p[36:44] == b"NRST\0\0\0\0",
          "GET_PIN_MAP of the Blue Pill")
    t, p = c.command(SET_SETTINGS, struct.pack("<IHHHHIHH", 0, 10001, 1000, 0, 0, 3600, 10, 0))
    check(error_of(t, p) == OUT_OF_RANGE, "SET_SETTINGS with a boot window over 10 s is OUT_OF_RANGE")
    t, p = c.command(SET_SETTINGS, struct.pack("<IHHHHIHH", 0, 0xFFFF, 1000, 8, 0, 3600, 10, 0))
    check(error_of(t, p) == OUT_OF_RANGE, "SET_SETTINGS with a reserved flag is OUT_OF_RANGE")
    t, p = c.command(SET_SETTINGS, struct.pack("<IHHHHIHH", 0x101, 200, 500, 2, 0, 3600, 10, 0))
    check(t == AIRFROG_CMD and p == b"", "SET_SETTINGS fire-24-d, recovery off and WiFi power save on")
    check(wait_target(c, lambda t: (1, 0) in t.services), "TARGET with fire-24-d's RESET operations")
    t, p = c.command(GET_SETTINGS)
    check(p == struct.pack("<IHHHHIHH", 0x101, 200, 500, 2, 25, 3600, 10, 0),
          "GET_SETTINGS after SET_SETTINGS, with the flags")
    t, p = c.command(GET_PIN_MAP)
    check(struct.unpack("<IHHHH", p[:12]) == (0x101, 20, 10, 100, 8)
          and p[36:52] == b"SEL_D\0\0\0J1-3\0\0\0\0", "GET_PIN_MAP of the fixed board, with SEL_D and SEL_C")
    t, p = c.command(SET_SETTINGS, struct.pack("<IHHHHIHH", 0, 0xFFFF, 1000, 0, 0, 3600, 10, 0))
    check(t == AIRFROG_CMD and wait_target(c, lambda t: (1, 0) not in t.services),
          "SET_SETTINGS automatic again")
    for rescan_s, rescan_db, what in ((59, 10, "a rescan interval under 60 s"), (60, 0, "a rescan threshold of 0"),
                                      (60, 101, "a rescan threshold over 100 dB")):
        t, p = c.command(SET_SETTINGS, struct.pack("<IHHHHIHH", 0, 0xFFFF, 1000, 0, 0, rescan_s, rescan_db, 0))
        check(error_of(t, p) == OUT_OF_RANGE, f"SET_SETTINGS with {what} is OUT_OF_RANGE")
    t, p = c.command(SET_SETTINGS, struct.pack("<IHHHHIHH", 0, 0xFFFF, 1000, 0, 0, 0, 100, 0))
    t, p = c.command(GET_SETTINGS)
    check(p[12:] == struct.pack("<IHH", 0, 100, 0), "SET_SETTINGS rescans off, with a threshold of 100 dB")
    c.command(SET_SETTINGS, struct.pack("<IHHHHIHH", 0, 0xFFFF, 1000, 0, 0, 3600, 10, 0))

    # Host aliases
    t, p = c.command(GET_HOST_ALIASES)
    check(t == AIRFROG_CMD and p == b"\0\0", "GET_HOST_ALIASES without aliases")
    aliases = struct.pack("<H", 2) + text(b"frog.example") + text(b"Rom.Lan")
    t, p = c.command(SET_HOST_ALIASES, aliases)
    check(t == AIRFROG_CMD and p == b"", "SET_HOST_ALIASES")
    t, p = c.command(GET_HOST_ALIASES)
    check(p == aliases, "GET_HOST_ALIASES")
    check(status_of("GET / HTTP/1.1\r\nHost: FROG.EXAMPLE\r\n\r\n") == 200, "Host an alias, in another case")
    check(status_of("GET / HTTP/1.1\r\nHost: rom.lan:80\r\n\r\n") == 200, "Host an alias with a port")
    w = Client(host="frog.example", origin="http://frog.example")
    check(w.status == 101, "WebSocket with an alias as Host and Origin")
    w.sock.close()
    t, p = c.command(SET_HOST_ALIASES, struct.pack("<H", 5) + text(b"a") * 5)
    check(error_of(t, p) == OUT_OF_RANGE, "SET_HOST_ALIASES with 5 aliases is OUT_OF_RANGE")
    t, p = c.command(SET_HOST_ALIASES, struct.pack("<H", 1) + text(b"bad_alias"))
    check(error_of(t, p) == OUT_OF_RANGE, "SET_HOST_ALIASES with an underscore is OUT_OF_RANGE")
    t, p = c.command(SET_HOST_ALIASES, struct.pack("<H", 0))
    check(t == AIRFROG_CMD and status_of("GET / HTTP/1.1\r\nHost: frog.example\r\n\r\n") == 421,
          "SET_HOST_ALIASES with no aliases removes them")
    t, p = c.command(ADD_HOST_ALIAS, text(b"Frog.Example"))
    check(t == AIRFROG_CMD and status_of("GET / HTTP/1.1\r\nHost: frog.example\r\n\r\n") == 200,
          "ADD_HOST_ALIAS is accepted in Host at once")
    t, p = c.command(ADD_HOST_ALIAS, text(b"frog.EXAMPLE"))
    check(error_of(t, p) == EXISTS, "ADD_HOST_ALIAS of an alias listed in another case is EXISTS")
    t, p = c.command(REMOVE_HOST_ALIAS, text(b"frog.example"))
    check(t == AIRFROG_CMD and status_of("GET / HTTP/1.1\r\nHost: frog.example\r\n\r\n") == 421,
          "REMOVE_HOST_ALIAS removes it from Host at once")
    t, p = c.command(REMOVE_HOST_ALIAS, text(b"frog.example"))
    check(error_of(t, p) == NO_ENTRY, "REMOVE_HOST_ALIAS of an alias not listed is NO_ENTRY")

    # Authorised websites, saved in NVS: 8 of the longest, then one at a time
    t, p = c.command(GET_AUTHORISED_WEBSITES)
    check(t == AIRFROG_CMD and p == b"\0\0", "GET_AUTHORISED_WEBSITES without websites")
    host = b".".join([b"a" * 63] * 3 + [b"a" * 61])
    longest = [b"https://" + bytes([0x61 + i]) + host[1:] + b":65535" for i in range(8)]
    websites = struct.pack("<H", 8) + b"".join(text(w) for w in longest)
    t, p = c.command(SET_AUTHORISED_WEBSITES, websites)
    check(t == AIRFROG_CMD and p == b"" and len(longest[0]) == 267, "SET_AUTHORISED_WEBSITES with 8 of 267 bytes")
    t, p = c.command(GET_AUTHORISED_WEBSITES)
    check(p == websites, "GET_AUTHORISED_WEBSITES returns them")
    t, p = c.command(ADD_AUTHORISED_WEBSITE, text(b"https://onerom.org"))
    check(error_of(t, p) == NO_SPACE, "ADD_AUTHORISED_WEBSITE to a full list is NO_SPACE")
    t, p = c.command(REMOVE_AUTHORISED_WEBSITE, text(longest[0].upper()))
    check(t == AIRFROG_CMD, "REMOVE_AUTHORISED_WEBSITE ignoring case")
    t, p = c.command(ADD_AUTHORISED_WEBSITE, text(b"HTTPS://OneROM.org"))
    check(t == AIRFROG_CMD, "ADD_AUTHORISED_WEBSITE")
    t, p = c.command(ADD_AUTHORISED_WEBSITE, text(b"https://onerom.org"))
    check(error_of(t, p) == EXISTS, "ADD_AUTHORISED_WEBSITE of a listed website is EXISTS")
    t, p = c.command(ADD_AUTHORISED_WEBSITE, text(b"https://onerom.org/web"))
    check(error_of(t, p) == OUT_OF_RANGE, "a website with a path is OUT_OF_RANGE")
    t, p = c.command(REMOVE_AUTHORISED_WEBSITE, text(b"http://x.org"))
    check(error_of(t, p) == NO_ENTRY, "REMOVE_AUTHORISED_WEBSITE of a website not listed is NO_ENTRY")
    t, p = c.command(GET_AUTHORISED_WEBSITES)
    check(p == struct.pack("<H", 8) + b"".join(text(w) for w in longest[1:]) + text(b"https://onerom.org"),
          "the website added in lower case, after the others")

    interface_tests()
    extension_tests()
    reconnect_tests()
    close_race_tests()
    most_extensions_tests()
    module_tests()
    # c hasn't answered pings during the module tests.
    c = opened(Client())

    # The claim
    t, p = c.target_cmd(GPIO, 2, pin("J1-10"))
    check(error_of(t, p) == NOT_CLAIMED and len(p) == 2, "GPIO without the claim is NOT_CLAIMED")
    t, p = c.request(IDENTIFY, struct.pack("<HH", 0, 0))
    check(error_of(t, p) == NOT_CLAIMED, "IDENTIFY without the claim is NOT_CLAIMED")
    t, p = c.target_cmd(99, 1)
    check(error_of(t, p) == NOT_OFFERED, "an unknown service is NOT_OFFERED")
    t, p = c.target_cmd(SWD_MEMORY, 2, struct.pack("<IHH", 0x20000000, 4, 0) + bytes(4))
    check(error_of(t, p) == NOT_CLAIMED, "SWD_MEMORY WRITE without the claim is NOT_CLAIMED")
    t, p = c.request(CLAIM)
    check(t == CLAIM and p == b"", "CLAIM")
    d = opened(Client())
    t, p = d.request(CLAIM)
    check(error_of(t, p) == BUSY and p[2:] == text(b""), "BUSY with an empty text field")
    t, p = d.request(RELEASE)
    check(t == RELEASE, "RELEASE without the claim")
    t, p = c.request(RELEASE)
    t, p = d.request(CLAIM)
    check(t == CLAIM, "CLAIM after RELEASE")
    d.sock.close()
    time.sleep(0.5)
    t, p = c.request(CLAIM)
    check(t == CLAIM, "the claim is released when its connection closes")

    # RESTART_CANCEL
    t, p = c.command(RESTART_CANCEL)
    check(t == AIRFROG_CMD and p == b"", "RESTART_CANCEL without a restart waiting")
    x = opened(Client())
    t, p = x.command(EXT_BEGIN, ext_begin_fields(100))
    check(t == AIRFROG_CMD, "EXT_BEGIN before a graceful RESTART")
    d = opened(Client())
    t, p = d.command(RESTART, struct.pack("<HHI", 0, 0, 600000))
    t, p = d.request(CLAIM)
    check(error_of(t, p) == RESTARTING, "CLAIM while a graceful RESTART waits is RESTARTING")
    t, p = x.command(EXT_BEGIN, ext_begin_fields(100))
    check(error_of(t, p) == RESTARTING, "EXT_BEGIN during an install while a graceful RESTART waits")
    x.send(AIRFROG_CMD, struct.pack("<HI", EXT_WRITE, 0) + bytes(10))
    check(x.closed_with() == 4000, "EXT_BEGIN failing with RESTARTING ends the connection's install")
    t, p = d.command(EXT_BEGIN, ext_begin_fields(100))
    check(error_of(t, p) == RESTARTING, "EXT_BEGIN while a graceful RESTART waits is RESTARTING")
    t, p = d.command(RESTART_CANCEL)
    check(t == AIRFROG_CMD and p == b"", "RESTART_CANCEL")
    t, p = d.request(CLAIM)
    check(error_of(t, p) == BUSY, "CLAIM after RESTART_CANCEL is BUSY while the claim is held")
    c.request(RELEASE)
    t, p = d.request(CLAIM)
    check(t == CLAIM, "releasing the claim after RESTART_CANCEL doesn't restart Airfrog")
    d.sock.close()
    time.sleep(0.5)
    t, p = c.request(CLAIM)
    target_tests(c)

    # SET_HOSTNAME closes every connection with 4006. Airfrog then waits up
    # to CLOSE_DELIVERY_MS, 5 s, for a client that doesn't answer, and closes
    # a connection opened meanwhile with 4006 too.
    other = opened(Client())
    quiet = opened(Client())
    quiet.answers_close = False
    t, p = c.command(SET_HOSTNAME, text(b"frog2"))
    check(t == AIRFROG_CMD and p == b"", "SET_HOSTNAME")
    # Opened at once, so it is within the 5 s on a slow QEMU.
    late = Client(host="frog2")
    check(other.closed_with() == 4006 and c.closed_with() == 4006 and quiet.closed_with() == 4006,
          "every connection closes with 4006")
    check(status_of("GET / HTTP/1.1\r\nHost: frog2.local\r\n\r\n") == 200, "Host the new hostname")
    check(status_of(f"GET / HTTP/1.1\r\nHost: {HOST}\r\n\r\n") == 421, "421 for the old hostname")
    check(hello(late) is not None and late.closed_with() == 4006,
          "a connection opened while Airfrog waits for a close frame closes with 4006")
    time.sleep(5.5)
    c = opened(Client(host="frog2"))
    t, p = c.command(SET_HOSTNAME, text(HOST.encode()))
    check(t == AIRFROG_CMD and c.closed_with() == 4006, "SET_HOSTNAME back")
    time.sleep(1.5)
    c = opened(Client())

    # Pings
    c.sock.settimeout(12)
    try:
        op, data = c.frame()
        while op != 0x9:
            op, data = c.frame()
        c.send_frame(0xA, data)
    except socket.timeout:
        op = None
    check(op == 0x9, "Airfrog pings")
    c.sock.settimeout(10)

    # Protocol errors
    e = opened(Client())
    e.send_frame(0x1, b"text")
    check(e.closed_with() == 4000, "a text message closes with 4000")
    e = opened(Client())
    e.send(0x7F)
    check(e.closed_with() == 4000, "an unknown type closes with 4000")
    e = opened(Client())
    e.send(TARGET, counter=5)
    check(e.closed_with() == 4001, "a bad counter closes with 4001")
    e = opened(Client())
    e.send(AIRFROG_CMD, struct.pack("<H", 0x7E))
    check(e.closed_with() == 4000, "an unknown AIRFROG_CMD closes with 4000")
    e = opened(Client())
    e.send(TARGET_CMD, struct.pack("<HH", GPIO, 9))
    check(e.closed_with() == 4000, "an unknown operation closes with 4000")
    e = opened(Client())
    e.send(IDENTIFY, struct.pack("<HH", 0, 2) + bytes(4))
    check(e.closed_with() == 4000, "IDENTIFY of the wrong length closes with 4000")

    # Setting a password closes every connection with 4003.
    other = opened(Client())
    salt = os.urandom(16)
    k = hashlib.pbkdf2_hmac("sha256", b"secret", salt, h["iterations"])
    t, p = c.command(SET_PASSWORD, k + salt)
    check(t == AIRFROG_CMD and p == b"", "SET_PASSWORD")
    check(other.closed_with() == 4003, "the other connection closes with 4003")
    check(c.closed_with() == 4003, "the connection that set the password closes with 4003")

    # Login
    a = Client()
    ha = hello(a)
    check(ha["flags"] == 1 and ha["salt"] == salt and ha["ns"] != bytes(16) and ha["iterations"] == h["iterations"],
          "HELLO with a password")
    a.send(TARGET)
    check(a.closed_with() == 4000, "a request before LOGIN closes with 4000")

    t = Client()
    hello(t)
    start = time.time()
    code = t.closed_with()
    waited = time.time() - start
    check(code == 4005 and 5 <= waited < 7, f"no login within 5 s closes with 4005 ({waited:.1f} s)")

    a = Client()
    ha = hello(a)
    check(login(a, ha, k), "LOGIN and Airfrog's proof")
    t, p = a.recv()
    check(t == TARGET, "TARGET sent after the LOGIN response, signed")
    t, p = a.command(GET_HW_INFO)
    check(t == AIRFROG_CMD, "a signed request")
    a.send(TARGET, signed=False)
    check(a.closed_with() == 4001, "an unsigned request after login closes with 4001")

    b = Client()
    hello(b)
    b.send(LOGIN, os.urandom(16) + bytes(32))
    check(b.closed_with() == 4002, "a wrong proof closes with 4002")
    b = Client()
    hb = hello(b)
    nc = os.urandom(16)
    b.send(LOGIN, nc + hmac.new(k, b"login" + hb["ns"] + nc, hashlib.sha256).digest())
    check(b.closed_with() == 4007 and b.close_reason == b"1",
          "a correct proof straight after a failure closes with 4007 and the seconds left")
    time.sleep(1.2)
    b = Client()
    hb = hello(b)
    check(login(b, hb, k), "LOGIN once the block has passed")

    # Removing the password.
    b.recv()
    t, p = b.command(SET_PASSWORD, password_fields(bytes(32), bytes(16), b.session))
    check(t == AIRFROG_CMD, "SET_PASSWORD removes the password")
    check(b.closed_with() == 4003, "removing the password closes the connection with 4003")
    n = Client()
    check(hello(n)["flags"] == 0, "HELLO without a password again")
    n.sock.close()
    # A session closed above whose client hasn't read the close frame keeps
    # its place until ping() closes it, 1 to 2 s.
    time.sleep(2.5)

    # The session limit. Every earlier session has closed.
    full = [opened(Client()) for _ in range(16)]
    r = Client()
    check(r.status == 101 and r.closed_with() == 4004, "a 17th client is closed with 4004")
    # Another, which requests a page on its connection first and sends a TARGET
    # with its upgrade.
    sock, _ = http(f"GET /favicon.png HTTP/1.1\r\nHost: {HOST}\r\n\r\n")
    sock.sendall((f"GET /api/ws HTTP/1.1\r\nHost: {HOST}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                  f"Sec-WebSocket-Key: {base64.b64encode(bytes(16)).decode()}\r\nSec-WebSocket-Version: 13\r\n"
                  f"Sec-WebSocket-Protocol: airfrog-v1\r\n\r\n").encode()
                 + struct.pack("<BB4xH6xQ32x", 0x82, 0x80 | 48, TARGET, 1))
    data = b""
    while chunk := sock.recv(4096):
        data += chunk
    sock.close()
    check(data.endswith(struct.pack(">BBH", 0x88, 2, 4004)),
          "a client refused after a page request on its connection is closed with 4004")
    t, p = full[0].request(TARGET)
    check(t == TARGET, "the open sessions stay open")
    full[15].sock.close()
    time.sleep(1)
    f = Client()
    check(f.status == 101 and hello(f)["rev"] == 1, "a session that closes frees its place")
    # One at a time, as QEMU's network card loses packets that arrive together.
    for client in full[:15] + [f]:
        client.sock.shutdown(socket.SHUT_WR)
        while client.sock.recv(4096):
            pass
        client.sock.close()

    led_tests(first)

    print(f"{failures} failed")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(restarted() if RESTARTED else main())
