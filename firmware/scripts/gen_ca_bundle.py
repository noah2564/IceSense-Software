"""Builds firmware/certs/x509_crt_bundle.bin: Mozilla's list of root certificates (from Python's certifi) in the
ESP-IDF esp_crt_bundle format, for WiFiClientSecure::setCACertBundle(). The data-server upload checks the server's
HTTPS certificate against it, so any server with a certificate from a public CA (Let's Encrypt, ...) works.

    ~/.platformio/penv/bin/python scripts/gen_ca_bundle.py [--pem cacert.pem] [--force]

PlatformIO runs it before every build (extra_scripts) and writes the file only when it is missing: the committed
bundle stays as it is. To refresh it from the installed certifi: delete it (or --force) and build.

Format (esp_crt_bundle.c in the Arduino core): u16 count, then for every CA, sorted by the DER bytes of its subject
(the board does a binary search on the issuer name): u16 subject length, u16 key length, subject (DER Name),
public key (DER SubjectPublicKeyInfo); all big-endian. Same as ESP-IDF's gen_crt_bundle.py, without its
dependency on the `cryptography` package (a minimal DER walk is enough here).
"""
import argparse
import base64
import os
import re
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__)) if "__file__" in globals() else os.getcwd()
ROOT = os.path.dirname(HERE)
OUT_REL = os.path.join("certs", "x509_crt_bundle.bin")   # = board_build.embed_files in platformio.ini


def tlv(der: bytes, i: int):
    """(tag, start of the whole element, start of the content, end) of the DER element at i."""
    tag, n = der[i], der[i + 1]
    j = i + 2
    if n & 0x80:
        k = n & 0x7F
        n = int.from_bytes(der[j:j + k], "big")
        j += k
    return tag, i, j, j + n


def subject_and_key(der: bytes):
    _, _, cert, _ = tlv(der, 0)                    # Certificate ::= SEQUENCE { tbsCertificate, ... }
    _, _, p, _ = tlv(der, cert)                    # tbsCertificate ::= SEQUENCE {
    if der[p] == 0xA0:                             #   [0] version OPTIONAL
        p = tlv(der, p)[3]
    for _ in range(4):                             #   serialNumber, signature, issuer, validity
        p = tlv(der, p)[3]
    _, s0, _, s1 = tlv(der, p)                     #   subject
    _, k0, _, k1 = tlv(der, s1)                    #   subjectPublicKeyInfo
    return der[s0:s1], der[k0:k1]


def bundle_from_pem(pem: str) -> bytes:
    entries = {}
    for b64 in re.findall(r"-----BEGIN CERTIFICATE-----(.+?)-----END CERTIFICATE-----", pem, re.S):
        name, key = subject_and_key(base64.b64decode("".join(b64.split())))
        entries.setdefault(name, key)              # same subject twice: keep the first, like the IDF bundle
    out = [struct.pack(">H", len(entries))]
    for name in sorted(entries):
        key = entries[name]
        out.append(struct.pack(">HH", len(name), len(key)) + name + key)
    return b"".join(out)


def build(root: str, pem_path: str = None, force: bool = False) -> str:
    out = os.path.join(root, OUT_REL)
    if os.path.exists(out) and not force:
        return out
    if pem_path is None:
        try:
            import certifi
        except ImportError:
            sys.exit("gen_ca_bundle: Python package certifi missing; pip install certifi, or pass --pem cacert.pem")
        pem_path = certifi.where()
    with open(pem_path, encoding="ascii") as fh:
        data = bundle_from_pem(fh.read())
    os.makedirs(os.path.dirname(out), exist_ok=True)
    with open(out, "wb") as fh:
        fh.write(data)
    print(f"gen_ca_bundle: {struct.unpack('>H', data[:2])[0]} CAs from {pem_path} -> {out} ({len(data)} bytes)")
    return out


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--pem", help="PEM file with the CAs (default: certifi's)")
    ap.add_argument("--force", action="store_true", help="rewrite the bundle even if it exists")
    a = ap.parse_args()
    build(ROOT, a.pem, a.force)
else:  # executed by PlatformIO (SCons) where __file__ is not defined
    try:
        Import("env")  # noqa: F821
        ROOT = env.subst("$PROJECT_DIR")  # noqa: F821
    except NameError:
        pass
    build(ROOT)
