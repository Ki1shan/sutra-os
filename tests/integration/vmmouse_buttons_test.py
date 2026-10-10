#!/usr/bin/env python3
"""
VMMouse button-translation proof (QEMU + QMP).

Companion to vmmouse_test.py (which proves absolute POSITION 1:1). This closes the
button gap: it injects three distinct button states over QMP and requires the guest
to log the PS/2-order button bitmask the kernel ISR decoded from the VMMouse flags.

VMMouse button flags (hw/i386/vmmouse.c): LEFT=0x20, RIGHT=0x10, MIDDLE=0x08.
Kernel translates -> PS/2 order the userspace decodes: bit0=L, bit1=R, bit2=M.
So: left=1, right=2, middle=4. We hold the pointer fixed and toggle buttons, so each
QMP sync produces one packet the ISR drains and logs "[vmmouse] abs packet ... buttons=N".

The ISR only logs the FIRST 3 packets per boot (bounded evidence), so this harness
gets a FRESH boot and spends all three slots on button states.

Run from repo root inside WSL:  python3 tests/integration/vmmouse_buttons_test.py
Requires: qemu-system-x86_64 on PATH and build/buddy-os.iso built.
"""

import json
import os
import socket
import subprocess
import sys
import time

ISO        = "build/buddy-os.iso"
SERIAL_LOG = "/tmp/serial_vmmouse_btn.log"
QMP_PORT   = 4456

# (button name as QMP expects, expected PS/2-order mask the guest must log)
SEQUENCE = [("left", 1), ("right", 2), ("middle", 4)]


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
            return socket.create_connection(("127.0.0.1", port), timeout=2)
        except OSError:
            time.sleep(0.3)
    return None


def qmp_recv(sock):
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
        return fail("ISO not found at %s" % ISO)
    try:
        os.unlink(SERIAL_LOG)
    except FileNotFoundError:
        pass

    qemu = subprocess.Popen(
        [
            "qemu-system-x86_64",
            "-cdrom", ISO, "-boot", "d",
            "-serial", "file:%s" % SERIAL_LOG,
            "-qmp", "tcp:127.0.0.1:%d,server,nowait" % QMP_PORT,
            "-accel", "tcg", "-display", "none",
            "-no-reboot", "-no-shutdown", "-m", "256M",
        ],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    )

    try:
        if not wait_for(lambda: "VMMouse absolute pointer active" in serial_read(), 45):
            return fail("guest never activated VMMouse absolute mode")
        print("[harness] guest activated VMMouse absolute mode")

        sock = qmp_connect(QMP_PORT)
        if sock is None:
            return fail("could not connect QMP")
        qmp_recv(sock)
        qmp_cmd(sock, {"execute": "qmp_capabilities"})

        # The ISR logs only the FIRST 3 packets per boot, so we spend those 3 slots
        # on exactly 3 distinct single-button states. Absolute mode retains the last
        # position, so we anchor it in the first event and never touch it again; each
        # event releases the previous button and presses the next -> one packet, one
        # clean single-button mask.
        #   pkt1: pos + left down                 -> buttons=1
        #   pkt2: left up + right down            -> buttons=2
        #   pkt3: right up + middle down          -> buttons=4
        qmp_cmd(sock, {"execute": "input-send-event", "arguments": {"events": [
            {"type": "abs", "data": {"axis": "x", "value": 16384}},
            {"type": "abs", "data": {"axis": "y", "value": 16384}},
            {"type": "btn", "data": {"button": "left", "down": True}},
        ]}})
        time.sleep(0.3)
        qmp_cmd(sock, {"execute": "input-send-event", "arguments": {"events": [
            {"type": "btn", "data": {"button": "left", "down": False}},
            {"type": "btn", "data": {"button": "right", "down": True}},
        ]}})
        time.sleep(0.3)
        qmp_cmd(sock, {"execute": "input-send-event", "arguments": {"events": [
            {"type": "btn", "data": {"button": "right", "down": False}},
            {"type": "btn", "data": {"button": "middle", "down": True}},
        ]}})
        time.sleep(0.3)
        sock.close()
        print("[harness] injected left/right/middle single-button states")

        want = ["buttons=%d" % m for (_b, m) in SEQUENCE]
        wait_for(lambda: all(w in serial_read() for w in want), 5)
    finally:
        qemu.terminate()
        try:
            qemu.wait(timeout=5)
        except subprocess.TimeoutExpired:
            qemu.kill()

    serial = serial_read()
    pkt_lines = [ln for ln in serial.splitlines() if "[vmmouse] abs packet" in ln]
    print("[harness] guest packet log:")
    for ln in pkt_lines:
        print("    " + ln.strip())

    # The first packet is the anchor move (buttons=0). The button presses follow.
    # Require each expected mask to appear on some packet line.
    missing = []
    for (btn, mask) in SEQUENCE:
        marker = "buttons=%d" % mask
        present = any(marker in ln for ln in pkt_lines)
        print("[check] %-6s down -> PS/2 mask %d  %s"
              % (btn, mask, "OK" if present else "MISSING"))
        if not present:
            missing.append(btn)

    if missing:
        return fail("button(s) %s did not translate to the expected PS/2 mask — the "
                    "VMMouse->PS/2 button decode is wrong" % ", ".join(missing))

    print("PASS: VMMouse button translation verified — left/right/middle each arrived "
          "at the guest as the correct PS/2-order bit (1/2/4), decoded from the backdoor "
          "flags by the kernel ISR")
    return 0


if __name__ == "__main__":
    sys.exit(main())
