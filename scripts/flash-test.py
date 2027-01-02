#!/usr/bin/env python3
# Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
#
# MIT License

"""Flashes and tests Airfrogs one after another, through a Pico serial
adapter. Nothing is saved on a board.

Usage: flash-test.py --model MODEL --wifi NAME [options]

Flashes the latest published release with `airfrog commission`. The CLI is
rust/target/release/airfrog, or AIRFROG in the environment.
"""

import argparse
import base64
import csv
import hashlib
import json
import os
import re
import select
import struct
import subprocess
import sys
import tempfile
import termios
import threading
import time
import urllib.request
from fcntl import ioctl

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "ci"))
import awp  # noqa: E402

CLI = os.environ.get("AIRFROG", os.path.join(ROOT, "rust", "target", "release", "airfrog"))
MANIFEST = os.environ.get("AIRFROG_MANIFEST", "https://meta.piers.rocks/airfrog/manifest.json")
# The USB product name of the Pico's serial adapter firmware.
ADAPTER = "Airfrog Serial Adapter"

# The colours of One ROM's commission.sh at One ROM's default 25% brightness.
YELLOW = bytes([63, 63, 0])
GREEN = bytes([0, 63, 0])
RED = bytes([63, 0, 0])

BUTTON_LOG = b"Recovery button: access point rights for"
BUTTON_WAIT_S = 30
AP_WAIT_S = 15
# macOS returns a scan's results again for about 10 s, so the Mac scans for a
# time and not a number of times.
MAC_WAIT_S = 35
BOARD_SCANS = 3
SCAN_WAIT_S = 60

# GET_SECURITY_INFO's chip IDs and each chip's eFuse registers.
EFUSE = {5: 0x60008800, 9: 0x60007000}

# GET_FW_INFO's fields that must match the release.
VERSIONS = {"version": "Firmware version", "commit": "Firmware commit",
            "factory_version": "Factory app version", "factory_commit": "Factory app commit",
            "bootloader": "Bootloader version", "bootloader_commit": "Bootloader commit"}

COLUMNS = ["time", "mac", "version", "commit", "factory_version", "factory_commit", "bootloader",
           "bootloader_commit", "board_signal", "mac_signal", "button", "result", "reasons"]

# The ROM loader's SYNC request in its SLIP frame.
SYNC = b"\xc0" + struct.pack("<BBHI", 0, 8, 36, 0) + b"\x07\x07\x12\x20" + b"\x55" * 32 + b"\xc0"

# Run with `swift`: macOS hides network names from a compiled program.
# Each line read is a network name. Each line written is the number of
# networks, the number with names and the strongest signal of the one asked for.
SCAN_SWIFT = r"""
import CoreWLAN
import Foundation

let interface = CWWiFiClient.shared().interface()
while let wanted = readLine() {
    do {
        guard let interface = interface else {
            print("error This Mac has no WiFi interface")
            fflush(stdout)
            continue
        }
        let found = try interface.scanForNetworks(withName: nil)
        let named = found.filter { $0.ssid != nil }.count
        let signal = found.filter { $0.ssid == wanted }.map { $0.rssiValue }.max()
        print("\(found.count) \(named) \(signal.map(String.init) ?? "-")")
    } catch {
        print("error \(error.localizedDescription)")
    }
    fflush(stdout)
}
"""


class Retry(Exception):
    """The board wasn't reached, or the connection to it was lost."""


class Port:
    """The Pico's serial port."""

    def __init__(self, path):
        self.fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        attrs = termios.tcgetattr(self.fd)
        attrs[0] = attrs[1] = attrs[3] = 0
        attrs[2] = termios.CS8 | termios.CREAD | termios.CLOCAL | termios.HUPCL
        attrs[4] = attrs[5] = termios.B115200
        termios.tcsetattr(self.fd, termios.TCSANOW, attrs)
        self.lines(True, True)

    def lines(self, dtr, rts):
        """Sets J2's DTR and RTS, True for high, in one request."""
        bits, = struct.unpack("i", ioctl(self.fd, termios.TIOCMGET, bytes(4)))
        for high, bit in ((dtr, termios.TIOCM_DTR), (rts, termios.TIOCM_RTS)):
            bits = bits & ~bit if high else bits | bit
        ioctl(self.fd, termios.TIOCMSET, struct.pack("i", bits))

    def read(self, timeout):
        if not select.select([self.fd], [], [], timeout)[0]:
            return b""
        data = os.read(self.fd, 4096)
        if not data:
            raise OSError("the port closed")
        return data

    def write(self, data):
        while data:
            if not select.select([], [self.fd], [], 3)[1]:
                raise OSError("the port doesn't accept data")
            data = data[os.write(self.fd, data):]

    def close(self):
        try:
            # Closing would otherwise wait for data that can't be sent.
            termios.tcflush(self.fd, termios.TCIOFLUSH)
        except termios.error:
            pass
        os.close(self.fd)


class Scanner:
    """The Mac's WiFi scan."""

    def __init__(self, directory):
        script = os.path.join(directory, "scan.swift")
        with open(script, "w") as f:
            f.write(SCAN_SWIFT)
        self.process = subprocess.Popen(["swift", script], stdin=subprocess.PIPE,
                                        stdout=subprocess.PIPE, text=True)
        self.lock = threading.Lock()

    def scan(self, name):
        """The number of networks, the number with names, and name's signal in
        dBm, or None."""
        with self.lock:
            self.process.stdin.write(name + "\n")
            self.process.stdin.flush()
            line = self.process.stdout.readline().strip()
        if not line or line.startswith("error"):
            raise RuntimeError(line[6:] or "the scan stopped")
        total, named, signal = line.split()
        return int(total), int(named), None if signal == "-" else int(signal)

    def close(self):
        self.process.kill()


class Board:
    """Airfrog's messages over serial, mixed with its log."""

    def __init__(self, port):
        self.port = port
        self.buffer = b""
        self.messages = []
        self.button = False
        self.started = False

    def listen(self, timeout):
        self.buffer += self.port.read(timeout)
        *lines, self.buffer = self.buffer.split(b"\n")
        for line in lines:
            if line.startswith(b"@af "):
                message = base64.b64decode(line[4:].strip())
                self.messages.append(message)
            elif BUTTON_LOG in line:
                self.button = True
            elif self.started and line.startswith(b"ESP-ROM:"):
                raise Retry("Airfrog restarted. Check 5V and GND.")

    def request(self, kind, payload=b"", timeout=2.0, tries=2):
        header = bytearray(awp.HEADER_LEN)
        struct.pack_into("<H", header, awp.TYPE_OFFSET, kind)
        line = b"@af " + base64.b64encode(bytes(header) + payload) + b"\n"
        for _ in range(tries):
            self.messages.clear()
            self.port.write(line)
            deadline = time.monotonic() + timeout
            while time.monotonic() < deadline:
                self.listen(0.05)
                while self.messages:
                    message = self.messages.pop(0)
                    got, flags = struct.unpack_from("<HH", message)
                    if not flags & awp.HEADER_RESPONSE:
                        continue
                    if got == awp.ERROR:
                        code, = struct.unpack_from("<H", message, awp.HEADER_LEN)
                        raise Retry(f"Airfrog returned ERROR {awp.ERROR_NAMES.get(code, code)}")
                    if got == kind:
                        return message[awp.HEADER_LEN:]
        raise Retry("Airfrog stopped responding")

    def command(self, command, fields=b""):
        return self.request(awp.AIRFROG_CMD, struct.pack("<H", command) + fields)

    def rgb(self, colour):
        """Sets the RGB LED without saving the colour."""
        self.command(awp.CMD_SET_RGB, struct.pack("<HH", awp.RGB_CURRENT, 1) + colour)


def text_at(data, at):
    """The AWP text at offset at, and the offset after it."""
    length, = struct.unpack_from("<H", data, at)
    end = at + 2 + length
    return data[at + 2:end].decode("utf-8", "replace"), end


def version(data):
    return "%d.%d.%d" % tuple(data[:3])


def fw_info(payload):
    commit, at = text_at(payload, awp.FW_INFO_HEAD)
    factory_commit, end = text_at(payload, at + 3)
    return {
        "version": version(payload[awp.FW_INFO_VERSION_OFFSET:]),
        "commit": commit,
        "factory_version": version(payload[at:]),
        "factory_commit": factory_commit,
        "bootloader": str(struct.unpack_from("<H", payload, awp.FW_INFO_BOOTLOADER_OFFSET)[0]),
        "bootloader_commit": text_at(payload, end)[0],
    }


def scan_networks(payload):
    """WIFI_SCAN's state and each network's name and signal."""
    state, count = struct.unpack_from("<HH", payload)
    networks, at = {}, awp.SCAN_HEAD
    for _ in range(count):
        length, = struct.unpack_from("<H", payload, at)
        entry = payload[at + 2:at + 2 + length]
        signal, = struct.unpack_from("<b", entry, awp.NETWORK_RSSI_OFFSET)
        networks[text_at(entry, awp.NETWORK_HEAD)[0]] = signal
        at += 2 + length
    return state, networks


def download(url):
    with urllib.request.urlopen(url, timeout=30) as response:
        return response.read()


def release_files(model):
    """The version, commit and files of model's latest published release."""
    manifest = json.loads(download(MANIFEST))["firmware_manifest"]["url"]
    manifest = json.loads(download(manifest))
    name = f"airfrog-{model}"
    latest = manifest["latest"][name]
    release = next(r for r in manifest["firmware"][name] if r["version"] == latest)
    return release["version"], release["commit"], [(f, download(f["url"])) for f in release["files"]]


def local_build(model):
    """The directory of the factory files ci/build.sh builds."""
    return os.path.join(ROOT, "build", "airfrog", model, "release", f"airfrog-{model}.factory")


def local_files(directory):
    with open(os.path.join(directory, "commission.json")) as f:
        build = json.load(f)
    files = []
    for entry in build["files"]:
        with open(os.path.join(directory, entry["file"]), "rb") as f:
            files.append((entry, f.read()))
    return build["version"], build["commit"], files


def merged(files):
    """The factory files as one image, written at 0x0."""
    image = bytearray()
    for entry, data in sorted(files, key=lambda f: f[0]["offset"]):
        if len(data) != entry["size"] or hashlib.sha256(data).hexdigest() != entry["sha256"]:
            sys.exit(f"The file at {entry['offset']:#x} has the wrong size or SHA-256")
        image += b"\xff" * (entry["offset"] - len(image)) + data
    return bytes(image)


def factory_app(image):
    """The factory app's image, found in the partition table."""
    for at in range(0x8000, 0x8C00, 32):
        magic, kind, subtype, offset, size = struct.unpack_from("<HBBII", image, at)
        if magic != 0x50AA:
            break
        if kind == 0 and subtype == 0:
            return image[offset:offset + size]
    sys.exit("The firmware doesn't have a factory app")


def image_commit(image, offset, what):
    """The commit at offset in an image."""
    field = image[offset:offset + awp.IMAGE_COMMIT_LEN].rstrip(b"\0")
    if not field or any(b not in b"0123456789abcdef" for b in field):
        sys.exit(f"The {what} doesn't contain its commit. Rebuild the firmware.")
    return field.decode()


def expected(release, commit, image):
    """What GET_FW_INFO of a board flashed with image contains."""
    app = factory_app(image)
    return {
        "version": release,
        "commit": commit,
        "factory_version": app[48:80].rstrip(b"\0").decode().lstrip("v"),
        "factory_commit": image_commit(app, awp.IMAGE_COMMIT_OFFSET, "factory app"),
        # esp_bootloader_desc_t's version, after the image and segment headers.
        "bootloader": str(struct.unpack_from("<I", image, 36)[0]),
        "bootloader_commit": image_commit(image, awp.BOOTLOADER_COMMIT_OFFSET, "bootloader"),
    }


def commission(model, image, port, offline):
    """Runs `airfrog commission`, which flashes and verifies image and waits
    for the firmware to respond."""
    env = dict(os.environ)
    if offline:
        # The CLI downloads the firmware manifest to check a local file. The
        # file was checked at startup, so the download fails at once.
        env["HTTPS_PROXY"] = env["https_proxy"] = "http://127.0.0.1:9"
        env.pop("NO_PROXY", None)
        env.pop("no_proxy", None)
    return subprocess.run([CLI, "commission", "--model", model, "--firmware", image,
                           "--serial-adapter", port, "--verify"],
                          env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                          timeout=180)


def check_signature(model, image):
    """Fails unless the CLI finds image in the signed firmware manifest. The
    port doesn't exist, so the CLI stops after the check."""
    port = "/dev/airfrog-no-port"
    output = commission(model, image, port, False).stdout
    if port not in output or "Unsigned firmware." in output:
        sys.exit("The downloaded firmware failed the CLI's check:\n" + output)


def adapter_ports():
    """The serial port of each Pico running the serial adapter firmware."""
    found = subprocess.run(["ioreg", "-r", "-c", "IOUSBHostDevice", "-n", ADAPTER, "-l", "-w0"],
                           stdout=subprocess.PIPE, text=True, check=True).stdout
    return sorted(re.findall(r'"IOCalloutDevice" = "([^"]+)"', found))


def find_port(requested):
    ports = [requested] if requested else adapter_ports()
    if not ports or not os.path.exists(ports[0]):
        raise Retry("No Pico found. Check the Pico's USB cable.")
    if len(ports) > 1:
        raise Retry(f"More than one Pico ({', '.join(ports)}). Use --port.")
    return ports[0]


def check_connection(port):
    """Resets the board into download mode and sends the ROM loader's SYNC."""
    received = b""
    # The longer hold is for a slow EN rise, as in esptool.
    for hold in (0.05, 0.55):
        port.lines(True, False)
        time.sleep(0.1)
        port.lines(False, True)
        time.sleep(hold)
        port.lines(True, True)
        for _ in range(5):
            port.write(SYNC)
            deadline = time.monotonic() + 0.1
            while time.monotonic() < deadline:
                received += port.read(0.02)
                if b"\xc0\x01\x08" in received:
                    return
    if not received:
        raise Retry("No response from Airfrog. Check 5V, GND and J2-8.")
    raise Retry("Airfrog didn't enter download mode. Check J2-4, J2-5 and J2-7.")


def rom_command(port, op, data=b"", want=0):
    """Sends a ROM loader request. Returns the response's value and data."""
    request = struct.pack("<BBHI", 0, op, len(data), 0) + data
    request = request.replace(b"\xdb", b"\xdb\xdd").replace(b"\xc0", b"\xdb\xdc")
    for _ in range(3):
        port.write(b"\xc0" + request + b"\xc0")
        received = b""
        deadline = time.monotonic() + 1
        while time.monotonic() < deadline:
            received += port.read(0.05)
            for frame in received.split(b"\xc0")[:-1]:
                frame = frame.replace(b"\xdb\xdc", b"\xc0").replace(b"\xdb\xdd", b"\xdb")
                # SYNC's responses, which the ROM loader repeats, are skipped.
                if len(frame) < 8 or frame[0] != 1 or frame[1] != op:
                    continue
                body = frame[8:]
                if len(body) < want + 2 or body[want]:
                    raise Retry(f"Airfrog's ROM loader failed command {op:#04x}")
                return frame[4:8], body[:want]
    raise Retry("Airfrog stopped responding")


def read_mac(port):
    """The MAC address in the chip's eFuses, read from the ROM loader."""
    # Flags, flash_crypt_cnt and key purposes, then the chip ID.
    info = rom_command(port, 0x14, want=20)[1]
    chip, = struct.unpack_from("<I", info, 12)
    if chip not in EFUSE:
        raise Retry(f"Chip ID {chip} isn't an ESP32-C3 or ESP32-S3")
    low, high = (rom_command(port, 0x0A, struct.pack("<I", EFUSE[chip] + at))[0]
                 for at in (0x44, 0x48))
    return ":".join(f"{b:02X}" for b in high[1::-1] + low[::-1])


def mac_scan(scanner, name, minimum, result, stop):
    """Scans until name is found at minimum or above, for up to MAC_WAIT_S."""
    deadline = time.monotonic() + MAC_WAIT_S
    try:
        while True:
            total, named, signal = scanner.scan(name)
            result.update(total=total, named=named)
            if signal is not None and (result.get("signal") is None or signal > result["signal"]):
                result["signal"] = signal
            good = signal is not None and (minimum is None or signal >= minimum)
            hidden = total and not named
            if good or hidden or time.monotonic() > deadline or stop.wait(1):
                break
    except (OSError, RuntimeError, ValueError) as e:
        result["error"] = str(e)


def signal_result(signal, minimum, who, name):
    """A scan's signal as displayed, and the reason it fails."""
    if signal is None:
        return "not found", f"{who} didn't find {name}"
    if minimum is not None and signal < minimum:
        return (f"{signal} dBm, too weak",
                f"{who}'s signal for {name} is {signal} dBm, below {minimum} dBm")
    return f"{signal} dBm", None


def test_wifi(board, scanner, args):
    """Airfrog's scan and the Mac's scan, at once. Returns both signals and the
    reasons for a failure."""
    start = time.monotonic()
    board.button = False
    board_signal, board_scans, board_done = None, 1, False
    ap_name, thread, mac, mac_done = None, None, {}, False
    scan_failed = False
    stop = threading.Event()
    reasons = []
    shown = 0
    width = max(len(args.wifi), len("Airfrog's WiFi")) + 3

    def show(name, value, reason):
        nonlocal shown
        print(f"  {name + ':':<{width}}{value}")
        shown += 1
        if reason:
            reasons.append(reason)

    def show_network():
        if not board_done:
            show(args.wifi, "scan didn't finish", "Airfrog's WiFi scan didn't finish")
        elif scan_failed and board_signal is None:
            show(args.wifi, "scan failed", "Airfrog's WiFi scan failed")
        else:
            show(args.wifi, *signal_result(board_signal, args.min_board_signal, "Airfrog", args.wifi))

    def show_airfrog():
        if ap_name is None:
            show("Airfrog's WiFi", "didn't turn on", "Airfrog's access point didn't turn on")
        elif "error" in mac:
            show("Airfrog's WiFi", f"scan failed: {mac['error']}", f"The Mac's scan failed: {mac['error']}")
        elif not mac_done:
            show("Airfrog's WiFi", "scan didn't finish", "The Mac's scan didn't finish")
        else:
            show("Airfrog's WiFi",
                 *signal_result(mac.get("signal"), args.min_mac_signal, "The Mac", ap_name))

    print("\nTesting WiFi")
    board.command(awp.CMD_WIFI_SCAN, struct.pack("<H", awp.SCAN_START))
    try:
        while True:
            elapsed = time.monotonic() - start
            ap = board.command(awp.CMD_GET_WIFI_AP)
            if thread is None and not mac_done:
                if struct.unpack_from("<H", ap)[0] == awp.AP_ON:
                    ap_name = text_at(ap, awp.WIFI_AP_HEAD)[0]
                    thread = threading.Thread(target=mac_scan, daemon=True,
                                              args=(scanner, ap_name, args.min_mac_signal, mac, stop))
                    thread.start()
                elif elapsed > AP_WAIT_S:
                    mac_done = True
            if thread is not None and not mac_done and not thread.is_alive():
                mac_done = True
            if not board_done:
                state, networks = scan_networks(board.command(awp.CMD_WIFI_SCAN, bytes(2)))
                if state != awp.SCAN_SCANNING:
                    signal = networks.get(args.wifi)
                    if signal is not None and (board_signal is None or signal > board_signal):
                        board_signal = signal
                    scan_failed = state == awp.SCAN_FAILED
                    weak = signal is None or (args.min_board_signal is not None
                                              and signal < args.min_board_signal)
                    if weak and board_scans < BOARD_SCANS:
                        board_scans += 1
                        board.command(awp.CMD_WIFI_SCAN, struct.pack("<H", awp.SCAN_START))
                    else:
                        board_done = True
            if board_done and shown == 0:
                show_network()
            if mac_done and shown == 1:
                show_airfrog()
            if shown == 2 or elapsed > SCAN_WAIT_S:
                break
            board.listen(0.2)
    finally:
        stop.set()

    if shown == 0:
        show_network()
    if shown == 1:
        show_airfrog()
    return board_signal, mac.get("signal"), reasons


def wait_for_button(board):
    """Whether the button has been held, waiting up to BUTTON_WAIT_S."""
    deadline = time.monotonic() + BUTTON_WAIT_S
    while not board.button and time.monotonic() < deadline:
        # A command each time finds a lost connection.
        board.command(awp.CMD_GET_WIFI_AP)
        board.listen(0.2)
    return board.button


def test_board(args, want, image, scanner):
    """Flashes and tests the board. Returns its results."""
    path = find_port(args.port)
    port = Port(path)
    try:
        check_connection(port)
        mac = read_mac(port)
    finally:
        port.close()
    print(f"\nMAC address: {mac}")

    print("\nProgramming")
    try:
        done = commission(args.model, image, path, True)
    except subprocess.TimeoutExpired:
        raise Retry("Programming failed: the CLI didn't finish")
    if done.returncode:
        lines = [f"  {line}" for line in done.stdout.splitlines() if line != "Unsigned firmware."]
        raise Retry("\n".join(["Programming failed:"] + lines))

    port = Port(path)
    try:
        board = Board(port)
        board.request(awp.HELLO, timeout=0.5, tries=20)
        board.started = True
        found = fw_info(board.command(awp.CMD_GET_FW_INFO))
        wrong = [f"{label} is {found[key] or 'empty'}, not {want[key]}"
                 for key, label in VERSIONS.items() if found[key] != want[key]]
        board_signal, mac_signal, failures = test_wifi(board, scanner, args)
        reasons = wrong + failures
        button = "not tested"
        if wrong:
            print("\n" + "\n".join(wrong))
        if not reasons:
            board.rgb(YELLOW)
            print("\nHold the button until the LED turns green")
            button = "held" if wait_for_button(board) else "not held"
            if button == "not held":
                print("\nButton not held")
                reasons.append("Button not held")
        board.rgb(RED if reasons else GREEN)
    finally:
        port.close()

    return {
        "time": time.strftime("%Y-%m-%dT%H:%M:%S%z"), "mac": mac, **found,
        "board_signal": "" if board_signal is None else board_signal,
        "mac_signal": "" if mac_signal is None else mac_signal,
        "button": button,
        "result": "fail" if reasons else "pass",
        "reasons": " / ".join(reasons),
    }


def check_mac_scan(scanner, wifi):
    """Fails unless the Mac's scan returns network names and finds wifi."""
    result = {}
    mac_scan(scanner, wifi, None, result, threading.Event())
    if "error" in result:
        sys.exit(f"\nThe Mac's scan failed: {result['error']}")
    if result.get("signal") is not None:
        return
    total, named = result["total"], result["named"]
    if total and not named:
        sys.exit("\nmacOS is hiding network names. Turn on Location Services for this terminal in\n"
                 "System Settings > Privacy & Security > Location Services.")
    if not total:
        sys.exit("\nThe Mac's scan found no networks. Check the Mac's WiFi is on.")
    sys.exit(f"\nThe Mac didn't find {wifi}. Check the name.")


def run(args, directory):
    if not os.access(CLI, os.X_OK):
        sys.exit(f"{CLI} not found. Build it: cargo build --release -p airfrog")
    if args.log:
        with open(args.log, "a", newline="") as f:
            if not f.tell():
                csv.writer(f).writerow(COLUMNS)

    if args.local is None:
        print("Downloading the latest release\n")
    try:
        release, commit, files = (local_files(args.local or local_build(args.model)) if args.local is not None
                                  else release_files(args.model))
    except (OSError, ValueError, KeyError, StopIteration) as e:
        sys.exit(f"Can't read the firmware: {e}")
    data = merged(files)
    want = expected(release, commit, data)
    image = os.path.join(directory, f"airfrog-{args.model}.factory.bin")
    with open(image, "wb") as f:
        f.write(data)
    if args.local is None:
        check_signature(args.model, image)
    print(f"Airfrog {args.model.capitalize()}")
    print(f"  Firmware:     {want['version']} ({want['commit']})")
    print(f"  Factory app:  {want['factory_version']} ({want['factory_commit']})")
    print(f"  Bootloader:   {want['bootloader']} ({want['bootloader_commit']})")
    if args.log:
        print(f"  Log:          {os.path.abspath(args.log)}")

    print("\nStarting local WiFi scan")
    scanner = Scanner(directory)
    passed = failed = 0
    try:
        check_mac_scan(scanner, args.wifi)
        while True:
            input("\nConnect an Airfrog and press Enter")
            try:
                row = test_board(args, want, image, scanner)
            except Retry as e:
                print(f"\n{e}")
                continue
            except (OSError, termios.error, ValueError, struct.error) as e:
                print(f"\nConnection lost: {e}. Check the Pico's USB cable and the J2 pins.")
                continue
            if args.log:
                with open(args.log, "a", newline="") as f:
                    csv.DictWriter(f, COLUMNS).writerow(row)
            if row["result"] == "pass":
                passed += 1
                print("\nPASSED")
            else:
                failed += 1
                print("\nFAILED")
            print(f"\n{passed} passed, {failed} failed")
    except (KeyboardInterrupt, EOFError):
        print(f"\n\n{passed} passed, {failed} failed")
    finally:
        scanner.close()


def main():
    parser = argparse.ArgumentParser(description="Programs and tests Airfrogs")
    parser.add_argument("--model", required=True, help="the Airfrog model, for example mini")
    parser.add_argument("--wifi", required=True, metavar="NAME", help="your WiFi network")
    parser.add_argument("--log", metavar="FILE", help="add a row for each Airfrog to this CSV file")
    parser.add_argument("--min-board-signal", type=int, metavar="DBM",
                        help="lowest passing signal of your network at Airfrog")
    parser.add_argument("--min-mac-signal", type=int, metavar="DBM",
                        help="lowest passing signal of Airfrog's access point at the Mac")
    parser.add_argument("--local", nargs="?", const="", metavar="DIR",
                        help="program a local build's factory files (default DIR: ci/build.sh's for MODEL)")
    parser.add_argument("--port", metavar="PORT", help="the Pico's serial port")
    args = parser.parse_args()
    sys.stdout.reconfigure(line_buffering=True)
    with tempfile.TemporaryDirectory() as directory:
        try:
            run(args, directory)
        except KeyboardInterrupt:
            sys.exit(130)


if __name__ == "__main__":
    main()
