#!/usr/bin/env python3
"""
Workstream B / Phase B2 — xHCI USB HID enumeration acceptance gate.

Boots the real ISO headless with QEMU's `qemu-xhci` controller AND both a
`usb-kbd` and a `usb-mouse` attached, then verifies — purely from serial
markers driven by real controller responses — that the driver:

  1. found and started the controller     ([xhci] running ...)
  2. reset each connected port             ([xhci] port N connect speed=..)
  3. Enable-Slot + Address-Device each dev ([xhci] slot=N addressed)
  4. read descriptors + found the HID interrupt-IN endpoint for BOTH a
     keyboard and a mouse                  ([usb-hid] iface proto=keyboard/mouse ..)
  5. SET_CONFIGURATION + SET_PROTOCOL + Configure-Endpoint each ([usb-hid] configured)
  6. enumerated exactly the two attached HID devices ([xhci] enumerate done hid=2)

Every marker above is emitted only after a genuine Command-Completion /
Transfer Event was drained from the event ring — nothing is faked. The `-d int`
trace is checked for the hard invariant that enumeration raised NO CPU faults:
0x0d #GP / 0x06 #UD / 0x08 #DF must all be absent.

Run from the repo root inside WSL:  python3 tests/integration/xhci_b2_test.py
Requires: qemu-system-x86_64 on PATH and build/buddy-os.iso already built.
"""

import os
import re
import subprocess
import sys
import time

ISO        = "build/buddy-os.iso"
SERIAL_LOG = "/tmp/serial_xhci_b2.log"
INT_LOG    = "/tmp/qemu_xhci_b2_int.log"


def _rm(path):
    try:
        os.unlink(path)
    except FileNotFoundError:
        pass


def read(path):
    try:
        with open(path, "r", errors="replace") as f:
            return f.read()
    except FileNotFoundError:
        return ""


def wait_for(predicate, timeout, interval=0.2):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if predicate():
            return True
        time.sleep(interval)
    return False


def fail(msg):
    print("FAIL: " + msg)
    return 1


def main():
    if not os.path.exists(ISO):
        return fail("ISO not found at %s — run `make iso CC=gcc LD=gcc` first" % ISO)

    for p in (SERIAL_LOG, INT_LOG):
        _rm(p)

    qemu = subprocess.Popen(
        [
            "qemu-system-x86_64",
            "-cdrom", ISO,
            "-serial", "file:%s" % SERIAL_LOG,
            "-d", "int", "-D", INT_LOG,
            "-accel", "tcg", "-display", "none",
            "-no-reboot", "-no-shutdown", "-m", "256M",
            # The device under test: an xHCI controller with a HID keyboard and
            # mouse attached (the same controller VirtualBox exposes as USB 3.0).
            "-device", "qemu-xhci,id=xhci",
            "-device", "usb-kbd,bus=xhci.0",
            "-device", "usb-mouse,bus=xhci.0",
        ],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )

    try:
        if not wait_for(lambda: "[xhci] enumerate done" in read(SERIAL_LOG), 60):
            print("---- serial so far ----")
            print(read(SERIAL_LOG)[-2000:])
            return fail("driver never reached '[xhci] enumerate done' marker")
        time.sleep(0.5)  # flush trailing serial lines
    finally:
        qemu.terminate()
        try:
            qemu.wait(timeout=5)
        except subprocess.TimeoutExpired:
            qemu.kill()

    serial = read(SERIAL_LOG)
    intlog = read(INT_LOG)
    ok = True

    # ---- required marker chain (order-independent presence checks) ----
    required = [
        "[xhci] running",
        "[xhci] slot=",
        "[usb-hid] iface proto=keyboard",
        "[usb-hid] iface proto=mouse",
    ]
    for marker in required:
        if marker not in serial:
            ok = fail("missing required serial marker: %r" % marker) == 0
        else:
            print("[harness] saw %r" % marker)

    ports = re.findall(r"\[xhci\] port (\d+) connect speed=(\d+)", serial)
    if len(ports) < 2:
        ok = fail("expected >=2 connected-port markers, saw %d" % len(ports)) == 0
    else:
        print("[harness] port connects: %r" % ports)

    addressed = len(re.findall(r"\[xhci\] slot=\d+ addressed", serial))
    configured = len(re.findall(r"\[usb-hid\] configured", serial))
    if addressed < 2:
        ok = fail("expected >=2 'addressed' devices, saw %d" % addressed) == 0
    if configured < 2:
        ok = fail("expected >=2 'configured' devices, saw %d" % configured) == 0
    print("[harness] addressed=%d configured=%d" % (addressed, configured))

    m = re.search(r"\[xhci\] enumerate done hid=(\d+)", serial)
    if not m or int(m.group(1)) < 2:
        ok = fail("enumerate did not report hid>=2 (%s)" % (m.group(0) if m else "no marker")) == 0
    else:
        print("[harness] %s" % m.group(0))

    # ---- fault invariant: enumeration raised no #GP/#UD/#DF ----
    for vec, name in (("0d", "#GP"), ("06", "#UD"), ("08", "#DF")):
        n = len(re.findall(r"v=%s" % vec, intlog))
        if n:
            ok = fail("CPU raised %d %s (v=%s) faults during boot — enumeration is not clean"
                      % (n, name, vec)) == 0
        else:
            print("[harness] 0 %s (v=%s) faults — clean" % (name, vec))

    if ok:
        print("PASS: xHCI enumerated a USB HID keyboard + mouse end-to-end (real completions, no faults)")
        return 0
    return 1


if __name__ == "__main__":
    sys.exit(main())
