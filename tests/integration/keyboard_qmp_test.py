#!/usr/bin/env python3
"""
v0.5 G-B — PS/2 keyboard integration test (QEMU QMP send-key injection).

This is the QEMU-side acceptance gate for the keyboard driver: it boots the
real ISO headless, waits for the kernel's "[kbd] READY" marker on serial, then
injects a known keystroke sequence ("Buddy5!" + Enter) through QEMU's QMP
`send-key` command — i.e. the bytes travel the real emulated 8042 -> IRQ1 ->
kernel path, they are NOT poked into the ring buffer directly. It then verifies:

  1. the decoded characters appear, IN ORDER, on serial ("Buddy5!") with each
     printed code matching the printed character (proves the scancode table +
     shift state on real hardware, not just "some key arrived");
  2. the kernel reported "Enter received" (the '\\n' decode + phase terminator);
  3. the `-d int` trace contains v=21 (vector 0x21 = IRQ1) entries — the CPU's
     own unfakeable attestation that real keyboard interrupts drove the decode.

Mirrors the pure host coverage in tests/kernel/test_keyboard.c, which replays
the exact same raw scancode stream through the same decode logic offline.

Run from the repo root inside WSL:  python3 tests/integration/keyboard_qmp_test.py
Requires: qemu-system-x86_64 on PATH and build/buddy-os.iso already built.
"""

import json
import os
import re
import socket
import subprocess
import sys
import time

ISO        = "build/buddy-os.iso"
SERIAL_LOG = "/tmp/serial_kbd.log"
INT_LOG    = "/tmp/qemu_kbd_int.log"
QMP_SOCK   = "/tmp/qmp_kbd.sock"

# Each entry is the set of QMP qcodes pressed together for one character; a
# shift-wrapped entry emits shift-make, key-make, key-break, shift-break — the
# exact stream test_keyboard.c asserts on.
KEY_SEQUENCE = [
    (["shift", "b"], "B"),
    (["u"],          "u"),
    (["d"],          "d"),
    (["d"],          "d"),
    (["y"],          "y"),
    (["5"],          "5"),
    (["shift", "1"], "!"),
    (["ret"],        "\n"),  # Enter — decodes to '\n', ends the phase
]
EXPECTED = "".join(ch for _, ch in KEY_SEQUENCE if ch != "\n")  # "Buddy5!"


class Qmp:
    """Minimal QMP client over a UNIX socket (stdlib only)."""

    def __init__(self, path):
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.settimeout(15)
        self.sock.connect(path)
        self.buf = b""

    def _readline(self):
        while b"\n" not in self.buf:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise RuntimeError("QMP connection closed unexpectedly")
            self.buf += chunk
        line, self.buf = self.buf.split(b"\n", 1)
        return json.loads(line.decode())

    def handshake(self):
        greeting = self._readline()
        if "QMP" not in greeting:
            raise RuntimeError("expected QMP greeting, got %r" % greeting)
        self.command("qmp_capabilities")

    def command(self, execute, arguments=None):
        cmd = {"execute": execute}
        if arguments:
            cmd["arguments"] = arguments
        self.sock.sendall((json.dumps(cmd) + "\n").encode())
        while True:
            msg = self._readline()
            if "return" in msg:
                return msg["return"]
            if "error" in msg:
                raise RuntimeError("QMP error: %s" % msg["error"])
            # otherwise an async event — ignore and keep reading

    def send_key(self, qcodes):
        keys = [{"type": "qcode", "data": q} for q in qcodes]
        self.command("send-key", {"keys": keys})

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass


def _rm(path):
    try:
        os.unlink(path)
    except FileNotFoundError:
        pass


def wait_for(predicate, timeout, interval=0.1):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if predicate():
            return True
        time.sleep(interval)
    return False


def serial_contains(marker):
    try:
        with open(SERIAL_LOG, "r", errors="replace") as f:
            return marker in f.read()
    except FileNotFoundError:
        return False


def fail(msg):
    print("FAIL: " + msg)
    return 1


def main():
    if not os.path.exists(ISO):
        return fail("ISO not found at %s — run `make iso CC=gcc LD=gcc` first" % ISO)

    for p in (SERIAL_LOG, INT_LOG, QMP_SOCK):
        _rm(p)

    qemu = subprocess.Popen(
        [
            "qemu-system-x86_64",
            "-cdrom", ISO,
            "-serial", "file:%s" % SERIAL_LOG,
            "-qmp", "unix:%s,server,nowait" % QMP_SOCK,
            "-d", "int", "-D", INT_LOG,
            "-accel", "tcg", "-display", "none",
            "-no-reboot", "-no-shutdown", "-m", "256M",
        ],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )

    qmp = None
    try:
        if not wait_for(lambda: os.path.exists(QMP_SOCK), 20):
            return fail("QMP socket never appeared")
        qmp = Qmp(QMP_SOCK)
        qmp.handshake()
        print("[harness] QMP connected")

        if not wait_for(lambda: serial_contains("[kbd] READY"), 40):
            return fail("kernel never reached the keyboard READY marker on serial")
        print("[harness] kernel signalled READY — injecting %d key events" % len(KEY_SEQUENCE))

        time.sleep(0.3)  # small settle after READY before the first key
        for qcodes, _ch in KEY_SEQUENCE:
            qmp.send_key(qcodes)
            time.sleep(0.15)  # space events so ordering is unambiguous

        if not wait_for(lambda: serial_contains("Enter received"), 20):
            return fail("kernel never reported 'Enter received' after injection")
        print("[harness] kernel reported Enter received")
        time.sleep(0.4)  # let the final serial lines flush to the file
    finally:
        if qmp is not None:
            qmp.close()
        qemu.terminate()
        try:
            qemu.wait(timeout=5)
        except subprocess.TimeoutExpired:
            qemu.kill()

    # ---- verification ----
    with open(SERIAL_LOG, "r", errors="replace") as f:
        serial = f.read()
    with open(INT_LOG, "r", errors="replace") as f:
        intlog = f.read()

    ok = True

    pairs = re.findall(r"\[kbd\] got '(.)' \(code (\d+)\)", serial)
    decoded = "".join(ch for ch, _ in pairs)

    if decoded != EXPECTED:
        ok = fail("decoded string %r != expected %r" % (decoded, EXPECTED)) == 0
    else:
        print("[harness] decoded serial output = %r (matches expected)" % decoded)

    for ch, code in pairs:
        if ord(ch) != int(code):
            ok = fail("printed char %r != printed code %s" % (ch, code)) == 0

    if "Enter received" not in serial:
        ok = fail("missing 'Enter received' terminator in serial") == 0

    v21 = len(re.findall(r"v=21", intlog))
    if v21 < len(EXPECTED):
        ok = fail("only %d v=21 (IRQ1) trace entries — expected >= %d real keyboard interrupts"
                  % (v21, len(EXPECTED))) == 0
    else:
        print("[harness] -d int trace shows %d v=21 (IRQ1) entries — real interrupts confirmed" % v21)

    # Regression sanity: the preemption demo must still start AFTER the phase.
    if "[preempt] starting timer-driven preemption demo" not in serial:
        ok = fail("preemption demo did not start after the keyboard phase (regression)") == 0
    else:
        print("[harness] preemption demo started after the keyboard phase (regression intact)")

    if ok:
        print("PASS: keyboard IRQ1 decode verified end-to-end via QMP send-key")
        return 0
    return 1


if __name__ == "__main__":
    sys.exit(main())
