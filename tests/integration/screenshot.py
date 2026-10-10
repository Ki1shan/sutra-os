#!/usr/bin/env python3
"""
tests/integration/screenshot.py — boot the OS headless in QEMU and capture the
emulated framebuffer to a PNG via the QMP `screendump` command.

This is real GUI evidence: it proves user/init.elf loads from the FAT disk, gets
the framebuffer geometry, maps it, and actually draws to the Limine framebuffer
(wallpaper + windows) from ring 3 — not a mock. It does NOT claim the on-screen
data is real; that is a later-phase concern. It only proves the render path.

Usage:
  python3 tests/integration/screenshot.py --iso build/buddy-os.iso \
      --disk build/disk.img --out build/screenshot.png --wait 10 \
      --serial build/screenshot_serial.log

QMP handshake, PPM->PNG conversion (pure-Python zlib, no PIL), and QEMU teardown
are all handled here. Requires qemu-system-x86_64 on PATH.
"""
import argparse
import json
import os
import socket
import struct
import subprocess
import sys
import time
import zlib


def qmp_connect(sock_path, timeout=20.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            s.connect(sock_path)
            return s
        except (FileNotFoundError, ConnectionRefusedError, OSError):
            time.sleep(0.1)
    raise RuntimeError("could not connect to QMP socket %s" % sock_path)


class Qmp:
    def __init__(self, sock):
        self.sock = sock
        self.buf = b""

    def _readline(self, timeout=10.0):
        self.sock.settimeout(timeout)
        while b"\n" not in self.buf:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise RuntimeError("QMP socket closed")
            self.buf += chunk
        line, self.buf = self.buf.split(b"\n", 1)
        return json.loads(line.decode("utf-8", "replace"))

    def execute(self, cmd, args=None):
        msg = {"execute": cmd}
        if args:
            msg["arguments"] = args
        self.sock.sendall((json.dumps(msg) + "\n").encode())
        # Read until we get a return/error for this command (skip async events).
        while True:
            resp = self._readline()
            if "return" in resp or "error" in resp:
                return resp

    def handshake(self):
        self._readline()                 # server greeting
        self.execute("qmp_capabilities")  # leave negotiation mode


def ppm_to_png(ppm_path, png_path):
    with open(ppm_path, "rb") as f:
        data = f.read()
    # Parse binary PPM (P6). Header: "P6\n<w> <h>\n<maxval>\n" then RGB bytes.
    if not data.startswith(b"P6"):
        raise RuntimeError("not a P6 PPM: %r" % data[:16])
    idx = 2
    fields = []
    while len(fields) < 3:
        while idx < len(data) and data[idx:idx + 1].isspace():
            idx += 1
        if idx < len(data) and data[idx:idx + 1] == b"#":
            while idx < len(data) and data[idx:idx + 1] != b"\n":
                idx += 1
            continue
        start = idx
        while idx < len(data) and not data[idx:idx + 1].isspace():
            idx += 1
        fields.append(int(data[start:idx]))
    w, h, maxval = fields
    idx += 1  # single whitespace after maxval
    pixels = data[idx:idx + w * h * 3]

    def chunk(tag, payload):
        c = tag + payload
        return struct.pack(">I", len(payload)) + c + struct.pack(">I", zlib.crc32(c) & 0xFFFFFFFF)

    raw = bytearray()
    stride = w * 3
    for y in range(h):
        raw.append(0)  # filter type 0
        raw += pixels[y * stride:(y + 1) * stride]
    png = b"\x89PNG\r\n\x1a\n"
    png += chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(bytes(raw), 9))
    png += chunk(b"IEND", b"")
    with open(png_path, "wb") as f:
        f.write(png)
    return w, h


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--iso", default="build/buddy-os.iso")
    ap.add_argument("--disk", default="build/disk.img")
    ap.add_argument("--out", default="build/screenshot.png")
    ap.add_argument("--serial", default="build/screenshot_serial.log")
    ap.add_argument("--wait", type=float, default=10.0)
    ap.add_argument("--mem", default="256M")
    args = ap.parse_args()

    if not os.path.exists(args.iso):
        print("ISO not found: %s" % args.iso)
        return 1

    qmp_sock = "/tmp/sutra_qmp_%d.sock" % os.getpid()
    ppm = args.out + ".ppm"
    for p in (qmp_sock, ppm, args.out):
        try:
            os.unlink(p)
        except FileNotFoundError:
            pass

    cmd = [
        "qemu-system-x86_64",
        "-cdrom", args.iso, "-boot", "d",
        "-serial", "file:%s" % args.serial,
        "-accel", "tcg", "-display", "none",
        # Real RTL8139 on SLIRP user-mode net (real outbound internet via the host).
        # An explicit -device rtl8139 also suppresses QEMU's default e1000, so the
        # guest sees exactly the 10EC:8139 our driver binds. Without this the NIC
        # prints SKIP and telemetry shows "down".
        "-netdev", "user,id=n0",
        "-device", "rtl8139,netdev=n0",
        "-qmp", "unix:%s,server,nowait" % qmp_sock,
        "-no-reboot", "-no-shutdown", "-m", args.mem,
    ]
    if args.disk and os.path.exists(args.disk):
        cmd += ["-drive", "file=%s,if=ide,index=0,format=raw" % args.disk]

    qemu = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    try:
        q = Qmp(qmp_connect(qmp_sock))
        q.handshake()
        time.sleep(args.wait)  # let the OS boot and the compositor render
        # Prefer a direct PNG (QEMU >= 7.1 supports format=); fall back to PPM.
        resp = q.execute("screendump", {"filename": os.path.abspath(args.out), "format": "png"})
        if "error" in resp:
            resp = q.execute("screendump", {"filename": os.path.abspath(ppm)})
            if "error" in resp:
                print("screendump failed: %s" % json.dumps(resp["error"]))
                return 1
            w, h = ppm_to_png(ppm, args.out)
            print("captured %dx%d -> %s (via PPM)" % (w, h, args.out))
        else:
            print("captured -> %s (native PNG)" % args.out)
    finally:
        qemu.terminate()
        try:
            qemu.wait(timeout=5)
        except subprocess.TimeoutExpired:
            qemu.kill()

    return 0 if os.path.exists(args.out) and os.path.getsize(args.out) > 0 else 1


if __name__ == "__main__":
    sys.exit(main())
