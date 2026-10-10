#!/usr/bin/env python3
"""
Userspace HTTP fetch proof (QEMU + QMP + pcap).

Boots the FULL desktop (INIT + dock) with a real RTL8139 on SLIRP user-mode net,
then drives the REAL user path with QMP mouse clicks: open the Apps launcher from
the dock, click the installed NET app (/APPS/NET.ELF == user/net_test.c). That app,
in ring 3, resolves example.com via the kernel DNS syscall, opens a TCP socket to
:80, sends a real GET, and prints the ACTUAL server bytes to stdout (serial).

Proof is external and unfakeable:
  1. Serial: the ring-3 app logs DNS/CONNECT/SEND OK then the real response, which
     MUST begin "HTTP/" and end with the app's SUCCESS marker.
  2. PCAP: an independent capture of the wire must show a TCP SYN from the guest to
     port 80 and a real data segment coming back — bytes the guest cannot invent.

Run from repo root inside WSL:  python3 tests/integration/fetch_proof.py
Requires: qemu-system-x86_64, build/buddy-os.iso and build/disk.img built.
"""

import json
import os
import socket
import struct
import subprocess
import sys
import time

ISO        = "build/buddy-os.iso"
DISK       = "build/disk.img"
SERIAL_LOG = "/tmp/serial_fetch.log"
PCAP       = "/tmp/fetch.pcap"
QMP_PORT   = 4458
SCREEN_W, SCREEN_H = 1280, 720

# Screen coords (px) of the things we click. Dock Apps icon: dock is 545 wide,
# centered, 10px above the bottom; the 8th icon sits at dock_x+15+7*65, 50px wide.
DOCK_X = (SCREEN_W - 545) // 2
DOCK_Y = SCREEN_H - 70 - 10
APPS_ICON = (DOCK_X + 15 + 7 * 65 + 25, DOCK_Y + 35)
# Apps window at (330,120,360,300); rows start at y+58, 26px pitch. Click both the
# first two rows (order-agnostic) — one of them is NET.ELF and does the fetch.
APPS_ROWS = [(500, 120 + 58 + i * 26 + 10) for i in range(2)]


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


def click(sock, x, y):
    ex = abs_axis(x, SCREEN_W)
    ey = abs_axis(y, SCREEN_H)
    qmp_cmd(sock, {"execute": "input-send-event", "arguments": {"events": [
        {"type": "abs", "data": {"axis": "x", "value": ex}},
        {"type": "abs", "data": {"axis": "y", "value": ey}},
        {"type": "btn", "data": {"button": "left", "down": True}},
    ]}})
    time.sleep(0.15)
    qmp_cmd(sock, {"execute": "input-send-event", "arguments": {"events": [
        {"type": "btn", "data": {"button": "left", "down": False}},
    ]}})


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


def main():
    for p in (ISO, DISK):
        if not os.path.exists(p):
            return fail("%s not found — build iso + disk.img first" % p)
    for p in (SERIAL_LOG, PCAP):
        try:
            os.unlink(p)
        except FileNotFoundError:
            pass

    qemu = subprocess.Popen(
        [
            "qemu-system-x86_64",
            "-cdrom", ISO, "-boot", "d",
            "-drive", "file=%s,if=ide,index=0,format=raw" % DISK,
            "-netdev", "user,id=n0",
            "-device", "rtl8139,netdev=n0",
            "-object", "filter-dump,id=dump0,netdev=n0,file=%s" % PCAP,
            "-serial", "file:%s" % SERIAL_LOG,
            "-qmp", "tcp:127.0.0.1:%d,server,nowait" % QMP_PORT,
            "-accel", "tcg", "-display", "none",
            "-no-reboot", "-no-shutdown", "-m", "512M",
        ],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    )

    try:
        if not wait_for(lambda: "[kbd] READY" in serial_read(), 60):
            return fail("boot never reached '[kbd] READY'")
        print("[harness] kernel booted; giving INIT time to compose the desktop")
        time.sleep(9)  # let INIT map the fb, build windows + dock

        sock = qmp_connect(QMP_PORT)
        if sock is None:
            return fail("could not connect QMP")
        qmp_recv(sock)
        qmp_cmd(sock, {"execute": "qmp_capabilities"})

        click(sock, *APPS_ICON)          # open the Apps launcher
        time.sleep(1.0)
        for (rx, ry) in APPS_ROWS:       # launch the installed apps (one is NET)
            click(sock, rx, ry)
            time.sleep(1.5)
        print("[harness] clicked Apps -> launched installed app rows")

        # The fetch runs in ring 3 and logs to serial. Real internet over SLIRP.
        wait_for(lambda: "SUCCESS" in serial_read()
                 or "FAIL" in serial_read().split("RECV")[-1], 40)
        time.sleep(1.0)
        sock.close()
    finally:
        qemu.terminate()
        try:
            qemu.wait(timeout=5)
        except subprocess.TimeoutExpired:
            qemu.kill()

    serial = serial_read()
    ok = True

    # ---- 1. Serial: the ring-3 app's own account ----
    for marker in ("DNS OK", "CONNECT OK", "SEND OK", "RECV OK"):
        if marker not in serial:
            ok = fail("ring-3 net app did not log '%s'" % marker) == 0
    if "HTTP/" not in serial:
        ok = fail("no real 'HTTP/...' response line on serial (server bytes missing)") == 0
    else:
        # echo the real status line back to the operator
        line = next((ln.strip() for ln in serial.splitlines() if "HTTP/" in ln), "")
        print("[harness] server really answered: %s" % line)
    if "SUCCESS" not in serial:
        ok = fail("ring-3 net app did not reach SUCCESS") == 0

    # ---- 2. PCAP: independent wire capture ----
    frames = read_pcap_frames(PCAP)
    tcps = [t for t in (tcp_ports(fr) for fr in frames) if t]
    syn80 = any(dp == 80 and syn for (_sp, dp, syn, _pl) in tcps)
    data_in = any(sp == 80 and pl > 0 for (sp, _dp, _syn, pl) in tcps)
    if not syn80:
        ok = fail("no TCP SYN to port 80 captured on the wire") == 0
    else:
        print("[harness] pcap: guest really sent a TCP SYN to :80")
    if not data_in:
        ok = fail("no inbound TCP data segment from port 80 captured") == 0
    else:
        print("[harness] pcap: a real HTTP data segment came back from :80")

    if ok:
        print("PASS: a ring-3 SUTRA process fetched a real page over HTTP "
              "(serial shows real server bytes; pcap shows the real TCP round-trip)")
        return 0
    return 1


if __name__ == "__main__":
    sys.exit(main())
