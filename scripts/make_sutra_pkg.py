#!/usr/bin/env python3
"""Build a .SUTRA local package (user/sutra_pkg.h layout).

Usage:
    python3 scripts/make_sutra_pkg.py --elf <payload.elf> --name <pkgname>
        --entry <APPS-filename> [--version v] [--description text]
        [--caps text] -o <out.sutra>

Layout (all integers LE32, see user/sutra_pkg.h):
    0   8   "SUTAPKG"   8  version=1   12 manifest_len   16 payload_len
    20  32  payload SHA-256   52  manifest text   52+M  payload bytes

The manifest is plain "key: value" text. This tool SELF-CHECKS: it parses its
own output back, re-hashes the payload, and refuses to write a package that
would not survive its own reader. This script is the canonical author; the
guest installer (ai_exec.c pkg handlers) is the canonical consumer, and
tests/kernel/test_sutra_pkg.c pins the two together byte for byte.
"""

import argparse
import hashlib
import struct
import sys

MAGIC = b"SUTAPKG\x00"  # 8 bytes: "SUTAPKG" + NUL, matches the C reader exactly
VERSION = 1
MANIFEST_MAX = 2048
PAYLOAD_MAX = 1024 * 1024


def build(manifest: str, payload: bytes) -> bytes:
    mb = manifest.encode("utf-8")
    if not 1 <= len(mb) <= MANIFEST_MAX:
        raise SystemExit("manifest must be 1..%d bytes, got %d"
                         % (MANIFEST_MAX, len(mb)))
    if not 1 <= len(payload) <= PAYLOAD_MAX:
        raise SystemExit("payload must be 1..%d bytes, got %d"
                         % (PAYLOAD_MAX, len(payload)))
    sha = hashlib.sha256(payload).digest()
    header = MAGIC + struct.pack("<III", VERSION, len(mb), len(payload)) + sha
    assert len(header) == 52, len(header)
    return header + mb + payload


def parse(data: bytes):
    """Mirror of sutra_pkg_parse_header + manifest split, for self-checks."""
    if len(data) < 52:
        raise SystemExit("self-check: shorter than a header")
    if data[:8] != MAGIC:
        raise SystemExit("self-check: magic mismatch")
    version, mlen, plen = struct.unpack_from("<III", data, 8)
    if version != VERSION:
        raise SystemExit("self-check: version %d" % version)
    if not 1 <= mlen <= MANIFEST_MAX or not 1 <= plen <= PAYLOAD_MAX:
        raise SystemExit("self-check: lengths %d/%d" % (mlen, plen))
    sha = data[20:52]
    manifest = data[52:52 + mlen].decode("utf-8")
    payload = data[52 + mlen:52 + mlen + plen]
    if len(payload) != plen:
        raise SystemExit("self-check: payload truncated")
    if hashlib.sha256(payload).digest() != sha:
        raise SystemExit("self-check: payload hash mismatch")
    fields = {}
    for line in manifest.splitlines():
        if ":" in line:
            k, _, v = line.partition(":")
            fields[k.strip()] = v.strip()
    return fields, payload, sha


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--elf", required=True, help="payload ELF to package")
    ap.add_argument("--name", required=True, help="package name (manifest)")
    ap.add_argument("--entry", required=True,
                    help="filename to install into /APPS")
    ap.add_argument("--version", default="1.0")
    ap.add_argument("--description", default="SUTRA package")
    ap.add_argument("--caps", default="")
    ap.add_argument("-o", "--out", required=True, help="output .sutra path")
    args = ap.parse_args()

    for value, what in ((args.name, "--name"), (args.entry, "--entry")):
        if not value or any(c not in
                            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"
                            "0123456789._-" for c in value) or value.startswith("."):
            raise SystemExit("%s must be a single safe name: %r" % (what, value))

    with open(args.elf, "rb") as f:
        payload = f.read()

    lines = [
        "name: %s" % args.name,
        "version: %s" % args.version,
        "entry: %s" % args.entry,
        "description: %s" % args.description,
    ]
    if args.caps:
        lines.append("caps: %s" % args.caps)
    manifest = "\n".join(lines) + "\n"

    blob = build(manifest, payload)

    # SELF-CHECK: refuse to emit a package our own reader would reject.
    fields, back, _ = parse(blob)
    for key, want in (("name", args.name), ("version", args.version),
                      ("entry", args.entry)):
        if fields.get(key) != want:
            raise SystemExit("self-check: manifest %s=%r != %r"
                             % (key, fields.get(key), want))
    if back != payload:
        raise SystemExit("self-check: payload did not round-trip")

    with open(args.out, "wb") as f:
        f.write(blob)
    print("wrote %s (%d bytes): name=%s version=%s entry=%s payload=%d sha256=%s"
          % (args.out, len(blob), args.name, args.version, args.entry,
             len(payload), hashlib.sha256(payload).hexdigest()[:16]))
    return 0


if __name__ == "__main__":
    sys.exit(main())
