# Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
#
# MIT License

"""Tests Airfrog's home page with a headless Chrome, against firmware in QEMU
built with make_keys.py's test release key and backup key and an Airfrog
manifest address on MANIFEST_PORT (default 18190), where this script serves
the Airfrog manifest, the UI manifest, the firmware manifest, their minisign
signature files and a test full user interface.

Usage: qemu_home_page.py <port> <chrome> <airfrog.bin> <model key>

port is the host port QEMU forwards to Airfrog's port 80, chrome Chrome's
executable and airfrog.bin the firmware the firmware manifest's release
contains, in the release directory of its build.
"""

import base64
import hashlib
import http.server
import json
import os
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse
import urllib.request

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from qemu_ws import (SET_HOST_ALIASES, SET_PASSWORD, Client, check, hello, login, opened,  # noqa: E402
                     password_fields, text, wait_for_server)
import make_keys  # noqa: E402
import qemu_ws  # noqa: E402

PORT = int(sys.argv[1])
CHROME = sys.argv[2]
IMAGE = open(sys.argv[3], "rb").read()
MODEL_KEY = sys.argv[4]


def build_commit():
    """The commit the firmware was built at, from its build's AIRFROG_COMMIT,
    or "" when the build doesn't have one."""
    build = os.path.dirname(os.path.dirname(os.path.abspath(sys.argv[3])))
    with open(os.path.join(build, "compile_commands.json")) as f:
        entries = json.load(f)
    command = next(e["command"] for e in entries if e["file"].endswith("main/server.c"))
    return re.search(r'AIRFROG_COMMIT=\\"([^\\]*)\\"', command).group(1)


COMMIT = build_commit()
# The version in the image's app description, after the image header and the
# first segment header.
VERSION = IMAGE[48:80].split(b"\0")[0].decode()
MANIFEST_PORT = int(os.environ.get("MANIFEST_PORT", "18190"))
BASE = f"http://127.0.0.1:{MANIFEST_PORT}"
# The firmware manifest's release: IMAGE as a signed file, signed with the
# test release key.
FIRMWARE = (IMAGE + bytes(-len(IMAGE) % 4) + qemu_ws.s.SIGNATURE_MAGIC.encode()
            + make_keys.signature("release", IMAGE))
PAGE = f"http://127.0.0.1:{PORT}/"

# What the server serves: path to (status, bytes).
served = {}
requested = []
# The paths the server doesn't answer, those it stops part way through the
# body of, and those it closes the connection for without a response.
silent = set()
stalled = set()
dropped = set()


class Handler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        path = self.path.split("?")[0]
        requested.append(path)
        if path in silent:
            time.sleep(60)
            return
        if path in dropped:
            self.close_connection = True
            return
        status, body = served.get(path, (404, b""))
        self.send_response(status)
        self.send_header("Access-Control-Allow-Origin", "*")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if path in stalled:
            self.wfile.write(body[:len(body) // 2])
            self.wfile.flush()
            time.sleep(60)
            return
        self.wfile.write(body)

    def log_message(self, *args):
        pass


def minisig(body, key):
    """body's minisign signature file by test key key, as the signing server
    writes it."""
    sig = make_keys.sign(key, body)
    trusted = b"timestamp:0\tfile:manifest.json"
    return (b"untrusted comment: signature from the Airfrog signing server\n"
            + base64.b64encode(b"Ed" + make_keys.public(key)[:8] + sig) + b"\ntrusted comment: " + trusted
            + b"\n" + base64.b64encode(make_keys.sign(key, sig + trusted)) + b"\n")


def ui_js(rejects=False):
    """A full user interface that records its start() call on the page.
    rejects is True for a start() that rejects, or 'newer' for one that
    rejects as a full user interface that requires newer firmware does."""
    if rejects == "newer":
        return (b'export async function start() {\n'
                b'  throw Object.assign(new Error("Newer firmware required. Update firmware."), { tab: "system" });\n}\n')
    if rejects:
        return b'export async function start() { throw new Error("the test UI failed"); }\n'
    return (b"export async function start(options) {\n"
            b"  document.body.dataset.started = JSON.stringify({ keys: Object.keys(options) });\n}\n")


def serve_signed(path, manifest, damage=False, key="release"):
    """Serves manifest at path and its signature file by key at path.minisig."""
    body = json.dumps(manifest, indent=2).encode()
    signature = minisig(body, key)
    if damage:
        body = body.replace(b'"version"', b'"version" ')
    served[path] = (200, body)
    served[path + ".minisig"] = (200, signature)


def firmware_manifest(type="firmware", latest=True):
    sha = hashlib.sha256(FIRMWARE).hexdigest()
    image = {"url": f"{BASE}/firmware/airfrog.bin", "size": len(FIRMWARE), "sha256": sha}
    release = {"version": "9.9.9", "commit": "1a2b3c4d", "image": image,
               "setup": {"url": f"{BASE}/setup.js", "size": 1, "sha256": "ab" * 32},
               "flash_size": 4 << 20,
               "files": [{"offset": 0x50000, **image, "url": f"{BASE}/firmware/factory/airfrog.bin"}]}
    return {
        "type": type,
        "version": 1,
        "latest": {"airfrog-" + MODEL_KEY: "9.9.9"} if latest else {},
        "firmware": {"airfrog-" + MODEL_KEY: [release]},
    }


def publish(release, min_home_page=1, rejects=False, damage=None, firmware=None, airfrog=None):
    """Serves the Airfrog manifest, a UI manifest, its files and a firmware
    manifest. The Airfrog manifest is signed with the test release key. The
    UI manifest's key in it is the other test key, and the firmware
    manifest's is the backup key. release is a number in the full user
    interface's version and address. damage is the UI manifest's: None,
    'signature', 'hash', 'size', 'missing', 'type', 'field', without
    min_home_page, or 'key', signed with the release key. firmware is the
    firmware manifest's damage: None, 'missing', 'signature', 'type', or
    'latest', without a latest release. airfrog is the Airfrog manifest's
    damage: None, 'signature', 'type', 'minisig', a missing signature file,
    'field', without ui_manifest, 'backup', signed with the backup key,
    'other', signed with the other key, 'http', the UI manifest's entry
    without a key at an http address, or 'websites', without
    full_access_websites."""
    ui = ui_js(rejects)
    extra = os.urandom(1000)
    files = {f"/ui/{release}/ui.js": ui, "/extra.bin": extra}
    manifest = {
        "type": "firmware" if damage == "type" else "ui",
        "version": 1,
        "ui_version": "0.0.%d" % release,
        "min_home_page": min_home_page,
        "entry": f"{BASE}/ui/{release}/ui.js",
        "files": {BASE + p: {"size": len(d), "sha256": hashlib.sha256(d).hexdigest()}
                  for p, d in files.items()},
    }
    if damage == "hash":
        manifest["files"][BASE + "/extra.bin"]["sha256"] = "0" * 64
    if damage == "size":
        manifest["files"][BASE + "/extra.bin"]["size"] += 1
    if damage == "field":
        del manifest["min_home_page"]
    served.clear()
    silent.clear()
    stalled.clear()
    dropped.clear()
    def entry(path, key):
        return {"url": BASE + path, "key": make_keys.public(key).hex()}
    top = {
        "type": "ui" if airfrog == "type" else "airfrog",
        "version": 1,
        "ui_manifest": entry("/ui/manifest.json", "other"),
        "firmware_manifest": entry("/firmware/manifest.json", "backup"),
        "support_firmware_manifest": {"url": "https://example.org/support-firmware/manifest.json"},
        "cli_manifest": entry("/cli/manifest.json", "release"),
        "extensions_manifest": entry("/extensions/manifest.json", "release"),
        "js_library": f"{BASE}/js/",
        "full_access_websites": ["https://example.org"],
    }
    if airfrog == "field":
        del top["ui_manifest"]
    if airfrog == "http":
        del top["ui_manifest"]["key"]
    if airfrog == "websites":
        del top["full_access_websites"]
    serve_signed("/manifest.json", top, airfrog == "signature",
                 airfrog if airfrog in ("backup", "other") else "release")
    if airfrog == "minisig":
        served.pop("/manifest.json.minisig")
    serve_signed("/ui/manifest.json", manifest, damage == "signature", "release" if damage == "key" else "other")
    for p, d in files.items():
        served[p] = (200, d)
    if firmware != "missing":
        serve_signed("/firmware/manifest.json",
                     firmware_manifest("ui" if firmware == "type" else "firmware", firmware != "latest"),
                     firmware == "signature", "backup")
    served["/firmware/airfrog.bin"] = (200, FIRMWARE)
    if damage == "missing":
        served.pop("/extra.bin")
    requested.clear()


class Cdp:
    """Chrome's DevTools protocol over a WebSocket, for one page."""

    def __init__(self, url):
        host, _, path = url[len("ws://"):].partition("/")
        h, p = host.split(":")
        self.sock = socket.create_connection((h, int(p)))
        key = base64.b64encode(os.urandom(16)).decode()
        self.sock.sendall((f"GET /{path} HTTP/1.1\r\nHost: {host}\r\nUpgrade: websocket\r\n"
                           f"Connection: Upgrade\r\nSec-WebSocket-Key: {key}\r\n"
                           "Sec-WebSocket-Version: 13\r\n\r\n").encode())
        self.buf = b""
        while b"\r\n\r\n" not in self.buf:
            self.buf += self.sock.recv(4096)
        self.buf = self.buf.split(b"\r\n\r\n", 1)[1]
        self.id = 0

    def _read(self, n):
        while len(self.buf) < n:
            self.buf += self.sock.recv(65536)
        out, self.buf = self.buf[:n], self.buf[n:]
        return out

    def _frame(self):
        b0, b1 = self._read(2)
        n = b1 & 0x7F
        if n == 126:
            n = struct.unpack(">H", self._read(2))[0]
        elif n == 127:
            n = struct.unpack(">Q", self._read(8))[0]
        return self._read(n)

    def call(self, method, **params):
        self.id += 1
        data = json.dumps({"id": self.id, "method": method, "params": params}).encode()
        mask = os.urandom(4)
        n = len(data)
        head = struct.pack("!BB", 0x81, 0x80 | n) if n < 126 else struct.pack("!BBH", 0x81, 0xFE, n)
        self.sock.sendall(head + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(data)))
        while True:
            msg = json.loads(self._frame())
            if msg.get("id") == self.id:
                return msg.get("result", {})

    def eval(self, expression):
        r = self.call("Runtime.evaluate", expression=expression, returnByValue=True, awaitPromise=True)
        return r.get("result", {}).get("value")

    def wait(self, expression, timeout=30):
        """The value of expression once it is truthy, or None."""
        deadline = time.time() + timeout
        while time.time() < deadline:
            v = self.eval(expression)
            if v:
                return v
            time.sleep(0.25)
        return None


def start_chrome(profile):
    proc = subprocess.Popen([CHROME, "--headless=new", "--no-first-run", "--no-default-browser-check",
                             f"--user-data-dir={profile}", "--remote-debugging-port=0", "--disable-popup-blocking",
                             "about:blank"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    port_file = os.path.join(profile, "DevToolsActivePort")
    deadline = time.time() + 30
    while not os.path.exists(port_file) and time.time() < deadline:
        time.sleep(0.2)
    port = int(open(port_file).read().split()[0])
    targets = json.load(urllib.request.urlopen(f"http://127.0.0.1:{port}/json/list"))
    page = next(t for t in targets if t["type"] == "page")
    return proc, Cdp(page["webSocketDebuggerUrl"])


# A website's page that opens a bridge window and puts what it posts in its
# title.
OPENER = f"""<!doctype html><title></title><script>
addEventListener("message", (e) => {{ document.title = JSON.stringify(e.data); }});
window.bridge = open("{PAGE}#bridge=" + encodeURIComponent(location.origin));
</script>"""

STARTED = "document.body.dataset.started"
REASON = "(e => e && e.textContent)(document.getElementById('reason'))"
SETTINGS = "(e => e && !e.hidden)(document.querySelector('.content'))"


def load(cdp, url=PAGE, timeout=30):
    cdp.call("Page.navigate", url="about:blank")
    cdp.call("Page.navigate", url=url)
    return cdp.wait(f"({STARTED}) || ({REASON}) || ({SETTINGS} && 'local')", timeout)


# Opens WebSockets from the page and reports how each closed: a text message
# (4000), a close from the page (1000), a wrong LOGIN (4002) and a LOGIN while
# logins are blocked (4007).
CLOSES = """(async () => {
  const open = () => new Promise((resolve) => {
    const ws = new WebSocket("ws://" + location.host + "/api/ws", "airfrog-v1");
    ws.binaryType = "arraybuffer";
    ws.onopen = () => setTimeout(() => resolve(ws), 300);
  });
  const closed = (ws) => new Promise((resolve) => {
    ws.onclose = (e) => resolve({ code: e.code, clean: e.wasClean, reason: e.reason });
  });
  const login = new Uint8Array(96);
  login[0] = 2;
  login[8] = 1;
  const out = {};
  let ws = await open(), c = closed(ws);
  ws.send("text");
  out.protocol = await c;
  ws = await open(); c = closed(ws);
  ws.close(1000);
  out.client = await c;
  ws = await open(); c = closed(ws);
  ws.send(login);
  out.login = await c;
  ws = await open(); c = closed(ws);
  ws.send(login);
  out.blocked = await c;
  return JSON.stringify(out);
})()"""


def close_codes(cdp):
    """Checks the close codes a browser sees, with a password set."""
    c = opened(Client())
    salt = b"s" * 16
    k = hashlib.pbkdf2_hmac("sha256", b"pw", salt, 100000, 32)
    c.command(SET_PASSWORD, k + salt)
    load(cdp, PAGE + "#local")
    got = json.loads(cdp.eval(CLOSES) or "{}")
    p, cl, lg, bl = (got.get(n, {}) for n in ("protocol", "client", "login", "blocked"))
    check(p.get("code") == 4000 and p.get("clean"), f"a browser sees 4000, cleanly: {p}")
    check(cl.get("code") == 1000 and cl.get("clean"), f"a browser's own close is 1000, cleanly: {cl}")
    check(lg.get("code") == 4002 and lg.get("clean"), f"a browser sees 4002 for a wrong LOGIN: {lg}")
    check(bl.get("code") == 4007 and bl.get("clean") and bl.get("reason") in ("1", "2"),
          f"a browser sees 4007 and its seconds while logins are blocked: {bl}")
    time.sleep(3)
    c = Client()
    h = hello(c)
    check(login(c, h, k), "logs in once the block ends")
    c.recv()
    c.command(SET_PASSWORD, password_fields(bytes(32), bytes(16), c.session))


def main():
    check(wait_for_server(), "Airfrog serves its page")
    c = opened(Client())
    t, _ = c.command(SET_HOST_ALIASES, struct.pack("<H", 1) + text(b"127.0.0.1"))
    check(t == qemu_ws.AIRFROG_CMD, "127.0.0.1 is a host alias")
    c.sock.close()

    server = http.server.ThreadingHTTPServer(("127.0.0.1", MANIFEST_PORT), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    profile = tempfile.mkdtemp()
    chrome, cdp = start_chrome(profile)
    try:
        publish(5)
        got = load(cdp)
        info = json.loads(got) if got and got.startswith("{") else {}
        check(info.get("keys") == [], f"the full user interface starts with start({{}}): {got}")
        check("/extra.bin" in requested, "every file in the UI manifest is fetched")
        check("/firmware/manifest.json" not in requested,
              "the firmware manifest isn't fetched when the full user interface starts")

        publish(4)
        check((load(cdp) or "").startswith("{"), "another release loads")

        # A download that receives nothing for DOWNLOAD_TIMEOUT_MS fails.
        for paths, what, path in ((silent, "a server that doesn't answer", "/manifest.json"),
                                  (stalled, "a manifest that stops part way", "/ui/manifest.json"),
                                  (stalled, "a file that stops part way", "/extra.bin")):
            publish(5)
            paths.add(path)
            got = load(cdp, timeout=60) or ""
            check("Download failed (timed out)." in got and path in requested,
                  f"{what} opens Airfrog's setup: {got}")

        for damage, words in (("signature", "Invalid signature"),
                              ("type", "Invalid manifest"),
                              ("hash", "Download corrupt"),
                              ("size", "Download corrupt"),
                              ("missing", "Download failed"),
                              ("field", "Invalid manifest"),
                              ("key", "Invalid signature")):
            publish(6, damage=damage)
            got = load(cdp) or ""
            check(words in got, f"a damaged UI manifest ({damage}) opens Airfrog's setup: {got}")

        # A download that fails without a response.
        publish(6)
        dropped.add("/manifest.json")
        got = load(cdp) or ""
        check(got == "Full Airfrog UI not loaded. Check this browser's internet access.",
              f"a failed download's warning card: {got}")

        publish(6, airfrog="backup")
        check((load(cdp) or "").startswith("{"), "an Airfrog manifest signed with the backup key loads")

        for airfrog, words in (("signature", "Invalid signature"),
                               ("other", "Invalid signature"),
                               ("type", "Invalid manifest"),
                               ("minisig", "Download failed (HTTP 404)."),
                               ("field", "Invalid manifest"),
                               ("http", "Invalid manifest"),
                               ("websites", "Invalid manifest")):
            publish(6, airfrog=airfrog)
            got = load(cdp) or ""
            check(words in got, f"a damaged Airfrog manifest ({airfrog}) opens Airfrog's setup: {got}")

        publish(6, rejects=True)
        got = load(cdp) or ""
        check("Start failed. Reload the page." in got, "start() rejecting opens Airfrog's setup")
        check(got.startswith("Full Airfrog UI not loaded."), f"the reason's wording: {got}")

        served.clear()
        got = load(cdp) or ""
        check("Download failed" in got, "a missing Airfrog manifest opens Airfrog's setup")

        publish(7)
        check(load(cdp, PAGE + "#local") == "local" and "/manifest.json" not in requested,
              "#local opens Airfrog's setup without fetching the Airfrog manifest")
        check(cdp.wait("(e => e && e.textContent.startsWith('v'))(document.getElementById('firmware-version'))"),
              "Airfrog's setup connects")

        # Over the access point, in every AP mode, the page provides Airfrog's
        # setup and fetches nothing from the internet.
        mark = b"const ACCESS_POINT = "
        page = urllib.request.urlopen(PAGE).read()
        check(mark + b"/*ACCESS_POINT*/false;" in page, "over the station the page's ACCESS_POINT is false")
        check(qemu_ws.qemu_route("/qemu-ap?page=1"), "the next page request counts as over the access point")
        page = urllib.request.urlopen(PAGE).read()
        check(mark + b"true;" in page, "over the access point the page's ACCESS_POINT is true")
        publish(7)
        check(qemu_ws.qemu_route("/qemu-ap?page=1&session=1"), "the next page and session count as over the access point")
        check(load(cdp) == "local" and not requested,
              f"over the access point the page opens Airfrog's setup and fetches nothing from the internet: {requested}")
        check(cdp.wait("document.body.innerText.includes(TEXT.ACCESS_POINT)"),
              "over the access point Airfrog's setup displays the access point's notice")
        publish(7)
        check(qemu_ws.qemu_route("/qemu-ap?page=1"), "the next page request counts as over the access point")
        cdp.call("Page.navigate", url="about:blank")
        cdp.call("Page.navigate", url=PAGE + "#bridge=" + urllib.parse.quote(BASE, safe=""))
        got = cdp.wait("(e => e && e.className === 'bad' && e.textContent)(document.getElementById('loading'))") or ""
        check(got == "Airfrog Access Point. Full Airfrog UI not available." and not requested,
              f"over the access point a bridge window displays the access point's notice and fetches nothing: {got}")
        # What the page that opened the bridge window receives.
        publish(7)
        served["/opener.html"] = (200, OPENER.encode())
        check(qemu_ws.qemu_route("/qemu-ap?page=1"), "the next page request counts as over the access point")
        cdp.call("Page.navigate", url="about:blank")
        cdp.call("Page.navigate", url=BASE + "/opener.html")
        got = cdp.wait("document.title.startsWith('{') && document.title") or ""
        check(json.loads(got or "{}") == {"airfrogBridge": {"close": {"code": "ACCESS_POINT", "detail": None}}}
              and set(requested) <= {"/opener.html", "/favicon.ico"},
              f"over the access point a bridge window posts ACCESS_POINT to its opener and fetches nothing: {got} {requested}")
        # The open bridge window would slow this page's timers.
        cdp.eval("window.bridge.close()")

        close_codes(cdp)

        # A newer min_home_page opens Airfrog's setup on System with the
        # firmware manifest's release, or why it isn't there.
        offer = "(b => b && b.offsetParent && b.textContent)(document.getElementById('firmware-offer'))"
        version = "(e => e && e.textContent)(document.getElementById('firmware-version'))"
        publish(8, min_home_page=2)
        got = load(cdp) or ""
        check("Newer firmware required" in got, "a newer min_home_page opens Airfrog's setup")
        button = cdp.wait(offer)
        check(button == "Update to v9.9.9 (1a2b3c4d)", f"Airfrog's setup opens on System with the release offered: {button}")
        publish(8, rejects="newer")
        load(cdp)
        button = cdp.wait(offer)
        check(button == "Update to v9.9.9 (1a2b3c4d)",
              f"a full user interface that requires newer firmware opens System with the release offered: {button}")
        for firmware, words in (("missing", "Download failed (HTTP 404)."),
                                ("signature", "Invalid firmware manifest signature."),
                                ("type", "Invalid firmware manifest.")):
            publish(8, min_home_page=2, firmware=firmware)
            got = load(cdp) or ""
            note = cdp.wait(f"(t => t && t.includes('Latest release unknown.') && t)({version})") or ""
            check("Newer firmware required" in got and f"Latest release unknown. {words}" in note
                  and not cdp.eval(offer),
                  f"a firmware manifest failure ({firmware}) is displayed under Version: {note}")

        publish(8, min_home_page=2, firmware="latest")
        load(cdp)
        cdp.wait(f"(t => t && t.startsWith('v') && t)({version})")
        check(not cdp.eval(offer), "a firmware without a latest release isn't offered")

        # The release offered updates Airfrog through the page.
        publish(8, min_home_page=2)
        load(cdp)
        button = cdp.wait(offer)
        check(button == "Update to v9.9.9 (1a2b3c4d)", f"the release is offered again: {button}")
        cdp.eval("window.beforeUpdate = true; document.getElementById('firmware-offer').click()")
        msg = cdp.wait("(e => e && /Updated|failed|not confirmed/.test(e.textContent) && e.textContent)"
                       "(document.getElementById('firmware-msg'))", 180)
        running = f"v{VERSION} ({COMMIT})" if COMMIT else f"v{VERSION}"
        check(msg == f"Updated to firmware {running}.", f"the page updates the firmware and confirms it: {msg}")
        check(cdp.eval("window.beforeUpdate === undefined"),
              "the page reloads once the update is confirmed, and then displays the result")
        check("/firmware/airfrog.bin" in requested, "the firmware came from the firmware manifest's URL")
    finally:
        chrome.kill()
        chrome.wait()
        shutil.rmtree(profile, ignore_errors=True)
        server.shutdown()
    print(f"{qemu_ws.failures} failed")
    return 1 if qemu_ws.failures else 0


if __name__ == "__main__":
    sys.exit(main())
