#!/usr/bin/env python3
"""
v0.5 G-B — PS/2 keyboard integration test (QEMU QMP send-key injection).

This is the QEMU-side acceptance gate for the PS/2 keyboard interrupt path. It
waits until the kernel reports the keyboard handler installed, injects a known
key sequence through QMP `send-key` (the emulated 8042 -> IRQ1 path), and checks
the CPU's `-d int` trace for real vector 0x21 deliveries. Character translation,
including shift state, is covered by tests/kernel/test_keyboard.c. The kernel's
normal desktop consumes decoded events, so this test does not enable a boot-time
interactive echo phase merely to produce serial output.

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
            "-boot", "d",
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

        if not wait_for(lambda: serial_contains("[kbd] IRQ1 handler installed"), 40):
            return fail("kernel never reported the keyboard handler installed on serial")
        print("[harness] keyboard handler installed — injecting %d key events" % len(KEY_SEQUENCE))

        time.sleep(0.3)  # small settle after READY before the first key
        for qcodes, _ch in KEY_SEQUENCE:
            qmp.send_key(qcodes)
            time.sleep(0.15)  # space events so ordering is unambiguous

        time.sleep(0.5)  # allow the IRQ trace to flush after the final key
    finally:
        if qmp is not None:
            qmp.close()
        qemu.terminate()
        try:
            qemu.wait(timeout=5)
        except subprocess.TimeoutExpired:
            qemu.kill()

    # ---- verification ----
    with open(INT_LOG, "r", errors="replace") as f:
        intlog = f.read()

    ok = True

    v21 = len(re.findall(r"v=21", intlog))
    if v21 < len(KEY_SEQUENCE):
        ok = fail("only %d v=21 (IRQ1) trace entries — expected at least %d real keyboard interrupts"
                  % (v21, len(KEY_SEQUENCE))) == 0
    else:
        print("[harness] -d int trace shows %d v=21 (IRQ1) entries — real interrupts confirmed" % v21)

    if ok:
        print("PASS: PS/2 keyboard IRQ1 delivery verified end-to-end via QMP send-key; "
              "scancode translation is covered by test_keyboard")
        return 0
    return 1


if __name__ == "__main__":
    sys.exit(main())
