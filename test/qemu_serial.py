# Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
#
# MIT License

"""A client of QEMU's serial port, for the QEMU tests."""

import base64
import socket
import struct
import threading
import time

from qemu_ws import AIRFROG_CMD, ERROR, HELLO, RESPONSE, check


class SerialClient:
    """QEMU's serial port: every line Airfrog writes, and the requests."""

    def __init__(self, port):
        deadline = time.time() + 30
        while True:
            try:
                self.sock = socket.create_connection(("127.0.0.1", port))
                break
            except OSError:
                if time.time() > deadline:
                    raise
                time.sleep(0.2)
        self.lines = []
        self.closed = False
        self.cond = threading.Condition()
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        buf = b""
        while True:
            chunk = self.sock.recv(4096)
            if not chunk:
                with self.cond:
                    self.closed = True
                    self.cond.notify_all()
                return
            buf += chunk
            *done, buf = buf.split(b"\n")
            with self.cond:
                self.lines += [d.rstrip(b"\r").decode("latin-1") for d in done]
                self.cond.notify_all()

    def mark(self):
        with self.cond:
            return len(self.lines)

    def wait(self, pred, timeout, start=0):
        """The first line from start for which pred holds, or None."""
        deadline = time.time() + timeout
        with self.cond:
            while True:
                for line in self.lines[start:]:
                    if pred(line):
                        return line
                left = deadline - time.time()
                if left <= 0:
                    return None
                self.cond.wait(left)

    def wait_closed(self, timeout):
        """Whether QEMU closes the serial port within timeout."""
        with self.cond:
            return self.cond.wait_for(lambda: self.closed, timeout)

    def seen(self, text, start=0, timeout=0):
        return self.wait(lambda line: text in line, timeout, start) is not None

    def send_line(self, line):
        self.sock.sendall(line.encode() + b"\n")

    def request(self, msg_type, payload=b"", timeout=5):
        """Sends a message, with the header's flags, counter and hmac 0, and
        returns the response, or None. A response of another type, from a
        request that timed out, for example hello()'s, is skipped."""
        start = self.mark()
        self.send_line("@af " + base64.b64encode(struct.pack("<H46x", msg_type) + payload).decode())

        def response(line):
            if not line.startswith("@af "):
                return False
            t, = struct.unpack("<H", base64.b64decode(line[4:])[:2])
            return t in (msg_type, ERROR)
        line = self.wait(response, timeout, start)
        if line is None:
            return None, None
        msg = base64.b64decode(line[4:], validate=True)
        t, self.flags = struct.unpack("<HH", msg[:4])
        if self.flags != RESPONSE or msg[4:48] != bytes(44):
            check(False, f"a serial response of type {t:#x} has RESPONSE set, counter and hmac 0")
        return t, msg[48:]

    def command(self, cmd, fields=b"", timeout=20):
        return self.request(AIRFROG_CMD, struct.pack("<H", cmd) + fields, timeout)

    def hello(self, timeout):
        deadline = time.time() + timeout
        while time.time() < deadline:
            t, p = self.request(HELLO, timeout=0.5)
            if t == HELLO:
                return p
        return None
