#!/usr/bin/env python3
"""
Workstream B / Phase B3 — xHCI HID boot-keyboard end-to-end acceptance gate.

Boots the real ISO headless with QEMU's `qemu-xhci` controller AND a `usb-kbd`
attached, waits for the driver to enumerate + configure it, then injects a known
keystroke sequence through QMP `send-key`. Those bytes travel the REAL path:
emulated HID keyboard -> interrupt-IN endpoint -> xHCI event ring (DMA) ->
xhci_poll() drain -> HID boot-report decode -> push_gui_event(2,...). The driver
logs each decoded key ONLY after a genuine Transfer Event was drained, so:

  [usb-hid] key code=<ascii> '<char>'

is unfakeable evidence the keystroke crossed the controller. We assert the
decoded characters spell the injected string, that each code matches its char
(proves the HID-usage -> set-1 -> ASCII + shift path, not just "a key arrived"),
and that enumeration raised NO CPU faults (0x0d #GP / 0x06 #UD / 0x08 #DF).

Mirrors tests/integration/keyboard_qmp_test.py (the PS/2 IRQ1 gate) but over USB.

Run from the repo root inside WSL:  python3 tests/integration/xhci_kbd_test.py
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
SERIAL_LOG = "/tmp/serial_xhci_kbd.log"
INT_LOG    = "/tmp/qemu_xhci_kbd_int.log"
QMP_SOCK   = "/tmp/qmp_xhci_kbd.sock"

# One QMP qcode set per character; a shift-wrapped entry emits the full
# shift-make/key/shift-break stream the boot report carries in its modifier byte.
KEY_SEQUENCE = [
    (["shift", "b"], "B"),
    (["u"],          "u"),
    (["d"],          "d"),
    (["d"],          "d"),
    (["y"],          "y"),
    (["5"],          "5"),
    (["shift", "1"], "!"),
]
EXPECTED = "".join(ch for _, ch in KEY_SEQUENCE)  # "Buddy5!"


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


def read(path):
    try:
        with open(path, "r", errors="replace") as f:
            return f.read()
    except FileNotFoundError:
        return ""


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
            "-device", "qemu-xhci,id=xhci",
            "-device", "usb-kbd,bus=xhci.0",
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

        # The keyboard must be enumerated + its interrupt-IN endpoint armed before
        # injected keys can produce transfer events. "enumerate done" is emitted
        # after hid_arm() queued the first transfer.
        if not wait_for(lambda: "[xhci] enumerate done" in read(SERIAL_LOG), 60):
            print(read(SERIAL_LOG)[-2000:])
            return fail("driver never reached '[xhci] enumerate done'")
        if "[usb-hid] iface proto=keyboard" not in read(SERIAL_LOG):
            return fail("driver never found a boot-keyboard interface")
        print("[harness] xHCI enumerated the boot keyboard — injecting %d keys" % len(KEY_SEQUENCE))

        time.sleep(0.5)  # let the desktop/timer-tick poll get going
        for qcodes, _ch in KEY_SEQUENCE:
            qmp.send_key(qcodes)
            time.sleep(0.2)  # space events; xhci_poll drains at timer-tick rate

        # Wait until all expected characters have been logged (poll latency).
        wait_for(lambda: len(re.findall(r"\[usb-hid\] key code=\d+", read(SERIAL_LOG)))
                 >= len(EXPECTED), 10)
        time.sleep(0.5)  # flush trailing serial
    finally:
        if qmp is not None:
            qmp.close()
        qemu.terminate()
        try:
            qemu.wait(timeout=5)
        except subprocess.TimeoutExpired:
            qemu.kill()

    serial = read(SERIAL_LOG)
    intlog = read(INT_LOG)
    ok = True

    # Each decoded key: code=<ascii> optionally followed by '<char>'.
    events = re.findall(r"\[usb-hid\] key code=(\d+)(?: '(.)')?", serial)
    decoded = "".join(ch for _code, ch in events if ch)

    if decoded != EXPECTED:
        print("[harness] key events logged: %r" % events)
        ok = fail("decoded string %r != expected %r" % (decoded, EXPECTED)) == 0
    else:
        print("[harness] decoded USB HID keystrokes = %r (matches expected)" % decoded)

    # Char must match its own printed ASCII code — proves the decode, not luck.
    for code, ch in events:
        if ch and ord(ch) != int(code):
            ok = fail("printed char %r != printed code %s" % (ch, code)) == 0

    for vec, name in (("0d", "#GP"), ("06", "#UD"), ("08", "#DF")):
        n = len(re.findall(r"v=%s" % vec, intlog))
        if n:
            ok = fail("CPU raised %d %s (v=%s) faults — HID path not clean" % (n, name, vec)) == 0
        else:
            print("[harness] 0 %s (v=%s) faults — clean" % (name, vec))

    if ok:
        print("PASS: xHCI HID boot keyboard decoded injected keystrokes end-to-end "
              "(real interrupt-IN transfers drained from the event ring, no faults)")
        return 0
    return 1


if __name__ == "__main__":
    sys.exit(main())
