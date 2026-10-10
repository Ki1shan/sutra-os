#!/usr/bin/env python3
"""
VMMouse absolute-pointer integration test (QEMU + QMP input injection).

Proves the guest<->host seamless mouse for real, with nothing faked:

  1. The guest DETECTS the VMware/QEMU backdoor at runtime and switches to absolute
     mode  -> serial "[mouse] VMMouse absolute pointer active".
  2. We inject KNOWN absolute pointer positions over QMP `input-send-event` (the
     exact mechanism a host GUI uses when the pointer moves over the VM window).
  3. The guest's IRQ12 ISR drains those absolute packets from the backdoor and logs
     the raw coordinates it received -> serial "[vmmouse] abs packet x=.. y=..".

The cross-check is independent and exact: QMP abs axes run 0..0x7FFF (32767); the
VMMouse device rescales them to 0..0xFFFF (QEMU hw/i386/vmmouse.c +
qemu_input_scale_axis, include/ui/input.h INPUT_EVENT_ABS_MAX=0x7fff). So for an
injected value V the guest MUST report round_down(V*65535/32767). We inject three
distinct positions and require the guest to log all three at the computed values.
A relative mouse literally cannot produce these (it only ever sees deltas), so a
match can only mean the absolute backdoor path is genuinely live.

Run from the repo root inside WSL:  python3 tests/integration/vmmouse_test.py
Requires: qemu-system-x86_64 on PATH and build/buddy-os.iso already built.
"""

import json
import os
import socket
import subprocess
import sys
import time

ISO        = "build/buddy-os.iso"
SERIAL_LOG = "/tmp/serial_vmmouse.log"
QMP_PORT   = 4455

# QMP abs axis range (include/ui/input.h) -> VMMouse queue range (hw/i386/vmmouse.c).
QMP_ABS_MAX = 0x7FFF
VMM_MAX     = 0xFFFF

# Three injected positions (qmp_x, qmp_y). Distinct, spanning the axis.
INJECT = [(0, 0), (16384, 8192), (32767, 32767)]


def expected(v):
    # qemu_input_scale_axis: value * range_out / range_in, integer division.
    return (v * VMM_MAX) // QMP_ABS_MAX


def wait_for(predicate, timeout, interval=0.2):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if predicate():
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
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            s = socket.create_connection(("127.0.0.1", port), timeout=2)
            return s
        except OSError:
            time.sleep(0.3)
    return None


def qmp_recv(sock):
    """Read one line of JSON from the QMP socket."""
    buf = b""
    while not buf.endswith(b"\n"):
        chunk = sock.recv(4096)
        if not chunk:
            break
        buf += chunk
    return buf


def qmp_cmd(sock, obj):
    sock.sendall((json.dumps(obj) + "\n").encode())
    return qmp_recv(sock)


def fail(msg):
    print("FAIL: " + msg)
    return 1


def main():
    if not os.path.exists(ISO):
        return fail("ISO not found at %s — run `make iso CC=gcc LD=gcc` first" % ISO)
    try:
        os.unlink(SERIAL_LOG)
    except FileNotFoundError:
        pass

    qemu = subprocess.Popen(
        [
            "qemu-system-x86_64",
            "-cdrom", ISO,
            "-boot", "d",
            "-serial", "file:%s" % SERIAL_LOG,
            "-qmp", "tcp:127.0.0.1:%d,server,nowait" % QMP_PORT,
            "-accel", "tcg", "-display", "none",
            "-no-reboot", "-no-shutdown", "-m", "256M",
        ],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )

    try:
        # 1. Wait for the guest to detect + activate absolute mode.
        if not wait_for(lambda: "VMMouse absolute pointer active" in serial_read(), 45):
            if "VMMouse not present" in serial_read():
                return fail("guest did NOT detect the backdoor (logged 'VMMouse not "
                            "present') — vmmouse device missing or detection broken")
            return fail("guest never logged VMMouse activation within 45s")
        print("[harness] guest detected + activated VMMouse absolute mode")

        # 2. Connect QMP and negotiate.
        sock = qmp_connect(QMP_PORT)
        if sock is None:
            return fail("could not connect to QMP on port %d" % QMP_PORT)
        qmp_recv(sock)                              # greeting
        qmp_cmd(sock, {"execute": "qmp_capabilities"})

        # 3. Inject the three absolute positions. One event = one queue sync = one
        #    packet the guest ISR drains and logs.
        for (x, y) in INJECT:
            qmp_cmd(sock, {
                "execute": "input-send-event",
                "arguments": {"events": [
                    {"type": "abs", "data": {"axis": "x", "value": x}},
                    {"type": "abs", "data": {"axis": "y", "value": y}},
                ]},
            })
            time.sleep(0.25)                        # let IRQ12 fire + drain
        sock.close()
        print("[harness] injected %d absolute positions over QMP" % len(INJECT))

        # 4. Give the guest a moment to flush the packet log lines.
        want = ["[vmmouse] abs packet x=%d y=%d" % (expected(x), expected(y))
                for (x, y) in INJECT]
        wait_for(lambda: all(w in serial_read() for w in want), 5)
    finally:
        qemu.terminate()
        try:
            qemu.wait(timeout=5)
        except subprocess.TimeoutExpired:
            qemu.kill()

    serial = serial_read()

    # 5. Verify: every injected position must appear at its EXACTLY computed guest
    #    coordinate. Print what we expected vs. what showed, for an honest trace.
    missing = []
    for (x, y) in INJECT:
        ex, ey = expected(x), expected(y)
        marker = "[vmmouse] abs packet x=%d y=%d" % (ex, ey)
        present = marker in serial
        print("[check] qmp(%5d,%5d) -> guest(%5d,%5d)  %s"
              % (x, y, ex, ey, "OK" if present else "MISSING"))
        if not present:
            missing.append((x, y, ex, ey))

    if missing:
        # Dump the packet lines the guest actually logged, so a mismatch is diagnosable.
        got = [ln for ln in serial.splitlines() if "[vmmouse] abs packet" in ln]
        print("[harness] guest actually logged: %s" % (got or "(no abs packet lines)"))
        return fail("%d injected position(s) did not appear at the computed guest "
                    "coordinate — absolute path not tracking 1:1" % len(missing))

    print("PASS: VMMouse absolute pointer verified — the guest detected the backdoor, "
          "switched to absolute mode, and reported host-injected pointer positions at "
          "the exact scaled coordinates (seamless guest<->host tracking, no capture)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
