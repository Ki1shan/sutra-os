#!/usr/bin/env python3
"""
Native-language terminal fetch proof (QEMU + QMP input + pcap).

Boots the desktop with a real RTL8139 on SLIRP user-mode net, builds a disposable
runtime disk from the current user binaries, and drives the visible user path:
open Quick Access, select Terminal, focus sutra-shell, and type a bare host
("example.com") through QMP input events. On Enter, terminal_kbd's natural-language
line falls through to fetch_handle(), which parses the URL and performs a real ring-3
GET to example.com:80 (kernel DNS via SLIRP 10.0.2.3, TCP, send, recv).

Crucially this harness NEVER opens the Apps launcher or the installed NET app, so the
ONLY thing in the whole system that can open a :80 connection is the terminal's own
fetch. Proof is external and unfakeable:

  1. PCAP: an independent wire capture must show a TCP SYN from the guest to port 80
     and a real inbound data segment from :80 — bytes the guest cannot invent, and
     here provably caused by the typed URL (no NET app was launched).

Run from repo root inside WSL:  python3 tests/integration/terminal_fetch_proof.py
Requires: qemu-system-x86_64, mtools, build/buddy-os.iso, and user/init.elf.
"""

import json
import os
import socket
import struct
import subprocess
import sys
import tempfile
import time

ISO        = "build/buddy-os.iso"
INIT_ELF   = "user/init.elf"
SERIAL_LOG = "/tmp/serial_term_fetch.log"
PCAP       = "/tmp/term_fetch.pcap"
QMP_PORT   = 4459
SCREEN_W, SCREEN_H = 1280, 720

# Open the top-bar Quick Access panel, select its Terminal tile, then click the
# visible terminal body so keyboard events reach terminal_kbd.
QUICK_ACCESS_CLICK = (20, 15)
TERMINAL_TILE_CLICK = (72, 205)
TERM_CLICK = (300, 250)

# The URL we type. A bare dotted host ending in a known TLD == the fetch intent in
# natural language (no command verb). "example.com" contains none of the terminal's
# command substrings (ls/dir/cat/help/clear/status), so it falls straight to fetch.
URL = "example.com"
CHAR_QCODE = {
    "a": "a", "b": "b", "c": "c", "d": "d", "e": "e", "f": "f", "g": "g",
    "h": "h", "i": "i", "j": "j", "k": "k", "l": "l", "m": "m", "n": "n",
    "o": "o", "p": "p", "q": "q", "r": "r", "s": "s", "t": "t", "u": "u",
    "v": "v", "w": "w", "x": "x", "y": "y", "z": "z", ".": "dot",
}


def abs_axis(px, span):
    return int(px * 32767 // span)


def wait_for(pred, timeout, interval=0.2):
    end = time.time() + timeout
    while time.time() < end:
        if pred():
            return True
        time.sleep(interval)
    return False


def serial_read():
    try:
        with open(SERIAL_LOG, "r", errors="replace") as f:
            return f.read()
    except FileNotFoundError:
        return ""


def qmp_connect(port, timeout=30):
    end = time.time() + timeout
    while time.time() < end:
        try:
            return socket.create_connection(("127.0.0.1", port), timeout=2)
        except OSError:
            time.sleep(0.3)
    return None


class Qmp:
    def __init__(self, sock):
        self.sock = sock
        self.buf = b""

    def _readline(self):
        while b"\n" not in self.buf:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise RuntimeError("QMP connection closed")
            self.buf += chunk
        line, self.buf = self.buf.split(b"\n", 1)
        return json.loads(line.decode("utf-8", "replace"))

    def command(self, execute, arguments=None):
        cmd = {"execute": execute}
        if arguments:
            cmd["arguments"] = arguments
        self.sock.sendall((json.dumps(cmd) + "\n").encode())
        while True:                       # skip async events, wait for return/error
            msg = self._readline()
            if "error" in msg:
                raise RuntimeError("QMP %s failed: %s" % (execute, msg["error"]))
            if "return" in msg:
                return msg

    def handshake(self):
        self._readline()                  # greeting
        self.command("qmp_capabilities")

    def click(self, x, y):
        ex, ey = abs_axis(x, SCREEN_W), abs_axis(y, SCREEN_H)
        self.command("input-send-event", {"events": [
            {"type": "abs", "data": {"axis": "x", "value": ex}},
            {"type": "abs", "data": {"axis": "y", "value": ey}},
            {"type": "btn", "data": {"button": "left", "down": True}},
        ]})
        time.sleep(0.15)
        self.command("input-send-event", {"events": [
            {"type": "btn", "data": {"button": "left", "down": False}},
        ]})

    def send_key(self, qcode):
        """Press+release one key via the SAME input-send-event path the mouse uses
        (the legacy `send-key` command does not reach INIT in the desktop build)."""
        self.command("input-send-event", {"events": [
            {"type": "key", "data": {"down": True, "key": {"type": "qcode", "data": qcode}}},
        ]})
        time.sleep(0.03)
        self.command("input-send-event", {"events": [
            {"type": "key", "data": {"down": False, "key": {"type": "qcode", "data": qcode}}},
        ]})


def read_pcap_frames(path):
    with open(path, "rb") as f:
        data = f.read()
    if len(data) < 24:
        return []
    endian = "<" if data[0:4] == b"\xd4\xc3\xb2\xa1" else ">"
    frames, off = [], 24
    while off + 16 <= len(data):
        _, _, incl, _ = struct.unpack_from(endian + "IIII", data, off)
        off += 16
        if off + incl > len(data):
            break
        frames.append(data[off:off + incl])
        off += incl
    return frames


def tcp_ports(frame):
    """(src_port, dst_port, syn, payload_len) for an IPv4/TCP frame, else None."""
    if len(frame) < 14 + 20 + 20 or struct.unpack_from(">H", frame, 12)[0] != 0x0800:
        return None
    ihl = (frame[14] & 0x0F) * 4
    if frame[14 + 9] != 6:  # not TCP
        return None
    total = struct.unpack_from(">H", frame, 16)[0]
    t = 14 + ihl
    sp, dp = struct.unpack_from(">HH", frame, t)
    doff = (frame[t + 12] >> 4) * 4
    flags = frame[t + 13]
    plen = (14 + total) - (t + doff)
    return (sp, dp, bool(flags & 0x02), max(plen, 0))


def fail(msg):
    print("FAIL: " + msg)
    return 1


def create_test_disk():
    fd, path = tempfile.mkstemp(prefix="sutra-http-", suffix=".img")
    os.close(fd)
    try:
        subprocess.run(
            [sys.executable, "tests/integration/make_fat_image.py", path, "32", "--scratch"],
            check=True,
        )
    except Exception:
        os.unlink(path)
        raise
    return path


def main():
    for p in (ISO, INIT_ELF):
        if not os.path.exists(p):
            return fail("%s not found — build the ISO and userspace first" % p)
    for p in (SERIAL_LOG, PCAP):
        try:
            os.unlink(p)
        except FileNotFoundError:
            pass

    disk = create_test_disk()
    qemu = None
    try:
        qemu = subprocess.Popen(
            [
                "qemu-system-x86_64",
                "-cdrom", ISO, "-boot", "d",
                "-drive", "file=%s,if=ide,index=0,format=raw" % disk,
                "-netdev", "user,id=n0",
                "-device", "rtl8139,netdev=n0",
                "-object", "filter-dump,id=dump0,netdev=n0,file=%s" % PCAP,
                "-serial", "file:%s" % SERIAL_LOG,
                "-qmp", "tcp:127.0.0.1:%d,server,nowait" % QMP_PORT,
                "-d", "int", "-D", "/tmp/term_fetch_int.log",
                "-accel", "tcg", "-display", "none",
                "-no-reboot", "-no-shutdown", "-m", "512M",
            ],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )
        if not wait_for(lambda: "[kbd] READY" in serial_read(), 60):
            return fail("boot never reached '[kbd] READY'")
        print("[harness] kernel booted; giving INIT time to compose the desktop")
        time.sleep(9)  # let INIT map the fb and build the desktop

        sock = qmp_connect(QMP_PORT)
        if sock is None:
            return fail("could not connect QMP")
        qmp = Qmp(sock)
        qmp.handshake()

        qmp.click(*QUICK_ACCESS_CLICK)
        time.sleep(0.3)
        qmp.click(*TERMINAL_TILE_CLICK)
        time.sleep(0.5)
        qmp.click(*TERM_CLICK)
        time.sleep(0.6)
        print("[harness] opened Quick Access -> Terminal and focused sutra-shell")

        for ch in URL:                     # type the URL as natural-language text
            qmp.send_key(CHAR_QCODE[ch])
            time.sleep(0.12)
        qmp.send_key("ret")                # Enter -> terminal_kbd -> fetch_handle
        print("[harness] typed %r + Enter into the terminal" % URL)

        # Wait for a real response payload, not merely the outbound GET.
        def wire_done():
            try:
                frames = read_pcap_frames(PCAP)
            except FileNotFoundError:
                return False
            tcps = [t for t in (tcp_ports(fr) for fr in frames) if t]
            return any(sp == 80 and pl > 0 for (sp, _dp, _syn, pl) in tcps)
        wait_for(wire_done, 30)
        time.sleep(3.0)  # allow the bounded synchronous recv loop and redraw to finish
        # Visual evidence of the terminal state (did the URL land? did output render?)
        try:
            qmp.command("screendump", {"filename": "/tmp/term_fetch.png", "format": "png"})
        except Exception:
            try:
                qmp.command("screendump", {"filename": "/tmp/term_fetch.ppm"})
            except Exception:
                pass
        sock.close()
    finally:
        if qemu is not None:
            qemu.terminate()
            try:
                qemu.wait(timeout=5)
            except subprocess.TimeoutExpired:
                qemu.kill()
        os.unlink(disk)

    # ---- PCAP: independent wire capture, attributable to the terminal fetch ----
    frames = read_pcap_frames(PCAP)
    tcps = [t for t in (tcp_ports(fr) for fr in frames) if t]
    syn80 = any(dp == 80 and syn for (_sp, dp, syn, _pl) in tcps)
    data_in = any(sp == 80 and pl > 0 for (sp, _dp, _syn, pl) in tcps)
    ok = True
    if not syn80:
        ok = fail("no TCP SYN to port 80 captured — the typed URL did not fetch") == 0
    else:
        print("[harness] pcap: the terminal really sent a TCP SYN to :80")
    if not data_in:
        ok = fail("no inbound TCP data segment from port 80 captured") == 0
    else:
        print("[harness] pcap: a real HTTP data segment came back from :80")

    if ok:
        print("PASS: typing a bare host into the sutra-shell terminal drove a REAL "
              "ring-3 HTTP fetch (pcap shows the real TCP round-trip to :80; the NET "
              "app was never launched, so the fetch came from the terminal itself)")
        return 0
    return 1


if __name__ == "__main__":
    sys.exit(main())
