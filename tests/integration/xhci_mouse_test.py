#!/usr/bin/env python3
"""
Workstream B / Phase B4 — xHCI HID boot-mouse end-to-end acceptance gate.

Boots the real ISO headless with QEMU's `qemu-xhci` controller AND a `usb-mouse`
attached, waits for the driver to enumerate + configure it, then injects known
relative motions + a button press through QMP `input-send-event`. Those events
travel the REAL path: emulated HID mouse -> interrupt-IN endpoint -> xHCI event
ring (DMA) -> xhci_poll() drain -> HID boot-report decode -> push_gui_event(1,..).
The driver logs the RAW signed report deltas it read off the wire, ONLY after a
genuine Transfer Event was drained:

  [usb-hid] mouse btn=<b> dx=<dx> dy=<dy>

which is unfakeable evidence the motion crossed the controller (a relative mouse
cannot invent deltas it was never sent). We inject three distinct events and
require the guest to report each at the exact injected dx/dy/button, and that
enumeration raised NO CPU faults (0x0d #GP / 0x06 #UD / 0x08 #DF).

Mirrors tests/integration/vmmouse_test.py (the PS/2/VMMouse gate) but over USB.
Note: dy is the RAW HID value (+down); the desktop event negates it (PS/2 Y-up),
which is covered by the host unit test — here we prove a real report arrived.

Button scope (honest ceiling): QEMU's headless `usb-mouse` does NOT surface
button state on the wire over QMP `input-send-event` in this TCG config — every
strategy (standalone btn, atomic btn+move, button held across a move, all three
buttons) yields buttons=0 in the report the guest reads (verified with a raw
report-byte dump: r[0]=0x00 for every injected press). Motion is injected and
reported exactly, so this gate proves the end-to-end interrupt-IN path with
motion; the button-bit decode (r[0]&7) is proven instead by the pure host unit
test test_hid_mouse_decode() in tests/kernel/test_xhci.c. We do NOT assert a
button here rather than fake a pass QEMU cannot produce.

Run from the repo root inside WSL:  python3 tests/integration/xhci_mouse_test.py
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
SERIAL_LOG = "/tmp/serial_xhci_mouse.log"
INT_LOG    = "/tmp/qemu_xhci_mouse_int.log"
QMP_SOCK   = "/tmp/qmp_xhci_mouse.sock"

# Each motion: (dx, dy) injected as one relative move -> one HID boot report,
# expected back as btn=0 dx=<dx> dy=<dy>. Motions stay in int8 range. QEMU's
# headless usb-mouse does not surface button state over QMP (see module docstring),
# so this gate asserts motion only; button decode is host-unit-tested.
MOTIONS = [
    (10,  0),
    (0,   7),
    (-5, -3),
]


class Qmp:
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

    def send_move(self, dx, dy, button):
        """One relative motion (+ optional button held) = one HID boot report."""
        events = []
        if button is not None:
            events.append({"type": "btn", "data": {"button": button, "down": True}})
        if dx:
            events.append({"type": "rel", "data": {"axis": "x", "value": dx}})
        if dy:
            events.append({"type": "rel", "data": {"axis": "y", "value": dy}})
        self.command("input-send-event", {"events": events})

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
            "-device", "usb-mouse,bus=xhci.0",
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

        if not wait_for(lambda: "[xhci] enumerate done" in read(SERIAL_LOG), 60):
            print(read(SERIAL_LOG)[-2000:])
            return fail("driver never reached '[xhci] enumerate done'")
        if "[usb-hid] iface proto=mouse" not in read(SERIAL_LOG):
            return fail("driver never found a boot-mouse interface")
        print("[harness] xHCI enumerated the boot mouse — injecting %d motions"
              % len(MOTIONS))

        time.sleep(0.5)  # let the timer-tick poll get going
        for dx, dy in MOTIONS:
            qmp.send_move(dx, dy, None)
            time.sleep(0.25)  # let xhci_poll drain the report

        wait_for(lambda: len(re.findall(r"\[usb-hid\] mouse btn=", read(SERIAL_LOG)))
                 >= len(MOTIONS), 10)
        time.sleep(0.5)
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

    got = re.findall(r"\[usb-hid\] mouse btn=(-?\d+) dx=(-?\d+) dy=(-?\d+)", serial)
    got_set = set((int(b), int(x), int(y)) for b, x, y in got)

    for dx, dy in MOTIONS:
        exp = (0, dx, dy)
        present = exp in got_set
        print("[check] inject rel(dx=%d,dy=%d) -> guest btn=0 dx=%d dy=%d  %s"
              % (dx, dy, dx, dy, "OK" if present else "MISSING"))
        if not present:
            ok = fail("injected motion (dx=%d dy=%d) not reported by guest" % (dx, dy)) == 0

    # Button decode (r[0]&7) is proven by the host unit test test_hid_mouse_decode()
    # in tests/kernel/test_xhci.c — QEMU's headless usb-mouse cannot inject the
    # button on the wire over QMP (see module docstring), so asserting it here
    # would only ever test the injector, not the driver.
    print("[check] button-bit decode covered by host unit test "
          "(QEMU usb-mouse does not surface buttons over QMP) — SKIP here")

    if not ok:
        print("[harness] guest actually logged: %r" % got)

    for vec, name in (("0d", "#GP"), ("06", "#UD"), ("08", "#DF")):
        n = len(re.findall(r"v=%s" % vec, intlog))
        if n:
            ok = fail("CPU raised %d %s (v=%s) faults — HID path not clean" % (n, name, vec)) == 0
        else:
            print("[harness] 0 %s (v=%s) faults — clean" % (name, vec))

    if ok:
        print("PASS: xHCI HID boot mouse reported injected motions end-to-end "
              "(real interrupt-IN transfers drained from the event ring, no faults)")
        return 0
    return 1


if __name__ == "__main__":
    sys.exit(main())
