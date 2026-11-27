# Copyright (C) 2026 Piers Finlayson <piers@piers.rocks>
#
# MIT License

"""Generates the keys the tests use, with the openssl command, into build/test-keys
(git-ignored). Nothing is stored in the repository.

Usage: make_keys.py [dir]
       make_keys.py --keys [dir]
       make_keys.py --sign NAME FILE [dir]

The files are written once. A directory that already contains them is left as
it is, so a firmware built with the test release keys keeps matching.
--keys prints the release keys for AIRFROG_KEYS. --sign prints FILE's
signature by key NAME, as OTA_BEGIN and EXT_BEGIN contain it, in hex.

- ed25519/release.pem, ed25519/backup.pem: Ed25519 keys, the test release key
  and backup key, which test firmware is built with
- ed25519/other.pem: an Ed25519 key test firmware isn't built with
- net/ca.pem: CA certificate "Airfrog test CA"
- net/other-ca.pem: CA certificate "Airfrog other test CA", which signed
  nothing
- net/server.pem, net/server-key.pem: certificate for 10.0.2.2 signed by the
  CA, and its key
- net/wrong.pem, net/wrong-key.pem: as server, for 10.0.2.99

The certificates are EC P-256 and valid for 100 years.
"""

import os
import shutil
import subprocess
import sys
import tempfile

KEYS = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "build", "test-keys")

# Sections for req -extensions and x509 -extensions. The same file serves both.
CONFIG = """\
[req]
distinguished_name = dn
[dn]
[ca]
subjectKeyIdentifier = hash
basicConstraints = critical,CA:TRUE
keyUsage = critical,keyCertSign
[leaf10_0_2_2]
subjectAltName = IP:10.0.2.2
basicConstraints = CA:FALSE
extendedKeyUsage = serverAuth
[leaf10_0_2_99]
subjectAltName = IP:10.0.2.99
basicConstraints = CA:FALSE
extendedKeyUsage = serverAuth
"""

DAYS = "36500"


def openssl(*args):
    subprocess.run(["openssl", *args], check=True, capture_output=True)


def ec_key(path):
    openssl("genpkey", "-algorithm", "EC", "-pkeyopt", "ec_paramgen_curve:prime256v1", "-out", path)


def ca(work, name, subject, out):
    key = os.path.join(work, name + "-ca-key.pem")
    ec_key(key)
    openssl("req", "-new", "-x509", "-key", key, "-subj", "/CN=" + subject, "-days", DAYS,
            "-sha256", "-config", os.path.join(work, "openssl.cnf"), "-extensions", "ca", "-out", out)
    return key


def leaf(work, ca_pem, ca_key, name, address, out_dir):
    key = os.path.join(out_dir, name + "-key.pem")
    request = os.path.join(work, name + ".csr")
    config = os.path.join(work, "openssl.cnf")
    ec_key(key)
    openssl("req", "-new", "-key", key, "-subj", "/CN=" + name, "-config", config, "-out", request)
    openssl("x509", "-req", "-in", request, "-CA", ca_pem, "-CAkey", ca_key, "-CAcreateserial",
            "-CAserial", os.path.join(work, "ca.srl"), "-days", DAYS, "-sha256",
            "-extfile", config, "-extensions", "leaf" + address.replace(".", "_"),
            "-out", os.path.join(out_dir, name + ".pem"))


ED25519 = ("release", "backup", "other")


def ed25519(out):
    """Generates the Ed25519 keys in out/ed25519 unless it exists."""
    path = os.path.join(out, "ed25519")
    if os.path.isdir(path):
        return
    work = tempfile.mkdtemp(dir=out)
    try:
        for name in ED25519:
            openssl("genpkey", "-algorithm", "ed25519", "-out", os.path.join(work, name + ".pem"))
        os.rename(work, path)
    except OSError:
        # Another run generated the directory first.
        shutil.rmtree(work, ignore_errors=True)
        if not os.path.isdir(path):
            raise


def public(name, out=KEYS):
    """Key name's 32-byte public key."""
    return subprocess.run(["openssl", "pkey", "-in", os.path.join(ensure(out), "ed25519", name + ".pem"),
                           "-pubout", "-outform", "DER"], check=True, capture_output=True).stdout[-32:]


def release_keys(out=KEYS):
    """AIRFROG_KEYS for test firmware: the test release key and backup key."""
    return ",".join(public(name, out).hex() for name in ("release", "backup"))


def sign(name, data, out=KEYS):
    """Key name's 64-byte Ed25519 signature of data."""
    with tempfile.NamedTemporaryFile(delete=False) as f:
        f.write(data)
    try:
        return subprocess.run(["openssl", "pkeyutl", "-sign", "-rawin", "-inkey",
                               os.path.join(ensure(out), "ed25519", name + ".pem"), "-in", f.name],
                              check=True, capture_output=True).stdout
    finally:
        os.unlink(f.name)


def signature(name, data, out=KEYS):
    """Key name's signature of data as OTA_BEGIN and EXT_BEGIN contain it:
    Ed, the key ID and the Ed25519 signature."""
    return b"Ed" + public(name, out)[:8] + sign(name, data, out)


def generate(out):
    work = tempfile.mkdtemp(dir=os.path.dirname(out))
    try:
        net = os.path.join(work, "net")
        os.mkdir(net)
        with open(os.path.join(work, "openssl.cnf"), "w") as f:
            f.write(CONFIG)
        ca_pem = os.path.join(net, "ca.pem")
        ca_key = ca(work, "test", "Airfrog test CA", ca_pem)
        ca(work, "other", "Airfrog other test CA", os.path.join(net, "other-ca.pem"))
        leaf(work, ca_pem, ca_key, "server", "10.0.2.2", net)
        leaf(work, ca_pem, ca_key, "wrong", "10.0.2.99", net)
        for name in os.listdir(work):
            if name.endswith(("-ca-key.pem", ".csr", ".srl", ".cnf")):
                os.unlink(os.path.join(work, name))
        os.rename(work, out)
    except OSError:
        # Another run generated the directory first.
        shutil.rmtree(work, ignore_errors=True)
        if not os.path.isdir(out):
            raise
    except BaseException:
        shutil.rmtree(work, ignore_errors=True)
        raise


def ensure(out=KEYS):
    """Generates the keys in out unless it exists, and returns out."""
    if not os.path.isdir(out):
        os.makedirs(os.path.dirname(out), exist_ok=True)
        generate(out)
    ed25519(out)
    return out


if __name__ == "__main__":
    if sys.argv[1:2] == ["--keys"]:
        print(release_keys(*sys.argv[2:3]))
    elif sys.argv[1:2] == ["--sign"]:
        print(signature(sys.argv[2], open(sys.argv[3], "rb").read(), *sys.argv[4:5]).hex())
    else:
        print(ensure(*sys.argv[1:2]))
