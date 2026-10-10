#!/usr/bin/env python3
"""
v0.5 G-F — RTL8139 networking integration test (QEMU, `-netdev user` / SLIRP).

This is the QEMU-side acceptance gate for the network stack (Part A: Ethernet +
ARP; Part B: IPv4 + ICMP echo). It attaches an RTL8139 on QEMU's user-mode
(SLIRP) backend and taps the virtual wire with a packet capture:

    -netdev user,id=n0 -device rtl8139,netdev=n0
    -object filter-dump,id=dump0,netdev=n0,file=/tmp/net.pcap

Attaching an explicit `-device rtl8139` also suppresses QEMU's default e1000, so
the guest sees exactly one NIC and it is the 10EC:8139 the driver binds. The
kernel's polled net_selftest() then reads the card MAC, broadcasts an ARP
"who-has 10.0.2.2" from 10.0.2.15, polls the RX ring for the SLIRP gateway's
reply and parses it (learning the gateway MAC — never hardcoding it), and then
sends an ICMP echo request (a real ping) to 10.0.2.2 and parses the echo reply.

The harness then verifies, from the OUTSIDE, things the kernel cannot fake:

  1. Serial: the kernel found the card, printed a MAC, transmitted the ARP
     request, parsed a reply from 10.0.2.2, then transmitted an ICMP echo
     request and parsed a matching echo reply with the payload echoed intact —
     ending in PASS.
  2. PCAP (independent capture of the actual wire):
       - a real ARP *request* (opcode 1, target IP 10.0.2.2) left the guest with
         a source MAC equal to the MAC the kernel printed; and a real ARP *reply*
         (opcode 2, sender IP 10.0.2.2) came back whose sender MAC equals the
         gateway MAC the kernel printed;
       - a real ICMP *echo request* (type 8, dst 10.0.2.2) left the guest with a
         source MAC equal to the kernel MAC and IP source 10.0.2.15; and a real
         ICMP *echo reply* (type 0, src 10.0.2.2) came back to 10.0.2.15 with the
         same identifier/sequence and a payload byte-for-byte equal to the
         request's. This ties every serial claim to bytes physically on the wire.
  3. The networking phase introduced no CPU faults and the boot proceeded past
     it cleanly (the `-d int` trace shows the unchanged 5x#PF / 2xsyscall
     profile and zero #GP/#UD/#DF, and the boot reached the later `[kbd] READY`).

The pure host mirror of the frame build/parse logic is tests/kernel/test_net.c
and tests/kernel/test_rtl8139.c; this proves the privileged port-I/O + DMA path
those host tests deliberately never touch.

Run from the repo root inside WSL:  python3 tests/integration/net_test.py
Requires: qemu-system-x86_64 on PATH and build/buddy-os.iso already built.
"""

import os
import re
import struct
import subprocess
import sys
import time

ISO        = "build/buddy-os.iso"
SERIAL_LOG = "/tmp/serial_net.log"
INT_LOG    = "/tmp/qemu_net_int.log"
PCAP       = "/tmp/net.pcap"

ETHERTYPE_ARP = 0x0806
ETHERTYPE_IPV4 = 0x0800
ARP_OP_REQUEST = 1
ARP_OP_REPLY   = 2
IPPROTO_ICMP   = 1
ICMP_TYPE_ECHO_REQUEST = 8
ICMP_TYPE_ECHO_REPLY   = 0
GATEWAY_IP = bytes([10, 0, 2, 2])     # SLIRP gateway alias
GUEST_IP   = bytes([10, 0, 2, 15])    # our static address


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


def parse_mac(text):
    """'52:54:00:12:34:56' -> b'\\x52\\x54\\x00\\x12\\x34\\x56' (or None)."""
    parts = text.strip().split(":")
    if len(parts) != 6:
        return None
    try:
        return bytes(int(p, 16) for p in parts)
    except ValueError:
        return None


def read_pcap_frames(path):
    """Parse a classic libpcap file into a list of raw Ethernet frames (bytes).

    Handles both byte orders via the magic number. Only the 24-byte global
    header + 16-byte per-record headers are interpreted; the frame bytes are
    returned verbatim. Raises ValueError on a malformed/pcapng file."""
    with open(path, "rb") as f:
        data = f.read()
    if len(data) < 24:
        raise ValueError("pcap shorter than its 24-byte global header")
    magic = data[0:4]
    if magic == b"\xd4\xc3\xb2\xa1":
        endian = "<"
    elif magic == b"\xa1\xb2\xc3\xd4":
        endian = ">"
    else:
        raise ValueError("not a classic pcap file (magic=%s; pcapng is unsupported)"
                         % magic.hex())
    frames = []
    off = 24
    while off + 16 <= len(data):
        _ts_s, _ts_u, incl, _orig = struct.unpack_from(endian + "IIII", data, off)
        off += 16
        if off + incl > len(data):
            break
        frames.append(data[off:off + incl])
        off += incl
    return frames


def classify_arp(frame):
    """Return ('request'|'reply', src_mac, sender_ip, target_ip) for an ARP
    Ethernet frame, else None."""
    if len(frame) < 42:
        return None
    if struct.unpack_from(">H", frame, 12)[0] != ETHERTYPE_ARP:
        return None
    htype, ptype = struct.unpack_from(">HH", frame, 14)
    hlen, plen = frame[18], frame[19]
    opcode = struct.unpack_from(">H", frame, 20)[0]
    if htype != 1 or ptype != 0x0800 or hlen != 6 or plen != 4:
        return None
    eth_src   = frame[6:12]
    sender_ip = frame[28:32]
    target_ip = frame[38:42]
    if opcode == ARP_OP_REQUEST:
        return ("request", eth_src, sender_ip, target_ip)
    if opcode == ARP_OP_REPLY:
        return ("reply", eth_src, sender_ip, target_ip)
    return None


def classify_icmp(frame):
    """For an IPv4/ICMP-echo Ethernet frame return a dict with the fields needed
    to tie it to the kernel's claims, else None. Uses the IPv4 total-length field
    (authoritative) to bound the ICMP payload, so trailing Ethernet padding on a
    short frame is not mistaken for payload."""
    if len(frame) < 14 + 20 + 8:
        return None
    if struct.unpack_from(">H", frame, 12)[0] != ETHERTYPE_IPV4:
        return None
    ihl = (frame[14] & 0x0F) * 4
    if frame[14] >> 4 != 4 or ihl < 20:
        return None
    if frame[14 + 9] != IPPROTO_ICMP:
        return None
    total_len = struct.unpack_from(">H", frame, 14 + 2)[0]
    if total_len < ihl or 14 + total_len > len(frame):
        return None
    src_ip = frame[14 + 12:14 + 16]
    dst_ip = frame[14 + 16:14 + 20]
    icmp = frame[14 + ihl:14 + total_len]
    if len(icmp) < 8:
        return None
    itype, icode = icmp[0], icmp[1]
    ident, seq = struct.unpack_from(">HH", icmp, 4)
    return {
        "type": itype, "code": icode, "ident": ident, "seq": seq,
        "src_ip": src_ip, "dst_ip": dst_ip, "eth_src": frame[6:12],
        "payload": bytes(icmp[8:]),
    }


# NIC under test. The driver stack is rtl8139_init() -> (fallback) pcnet_init();
# QEMU's `-device pcnet` IS the Am79C970A (1022:2000) that pcnet.c binds, and
# `-device rtl8139` is the 10EC:8139. Same SLIRP round-trip proves either path.
# VirtualBox's default NIC is an e1000 (unsupported); its PCnet-PCI II option is
# this 1022:2000 — so the pcnet proof is what backs the shipped appliance's NIC.
NIC_MODELS = {"rtl8139": "RTL8139", "pcnet": "PCnet"}


def main():
    nic = sys.argv[1] if len(sys.argv) > 1 else "rtl8139"
    if nic not in NIC_MODELS:
        return fail("unknown NIC %r; use one of: %s" % (nic, ", ".join(NIC_MODELS)))
    driver_name = NIC_MODELS[nic]

    if not os.path.exists(ISO):
        return fail("ISO not found at %s — run `make iso CC=gcc LD=gcc` first" % ISO)

    for p in (SERIAL_LOG, INT_LOG, PCAP):
        _rm(p)

    qemu = subprocess.Popen(
        [
            "qemu-system-x86_64",
            "-cdrom", ISO,
            "-netdev", "user,id=n0",
            "-device", "%s,netdev=n0" % nic,
            "-object", "filter-dump,id=dump0,netdev=n0,file=%s" % PCAP,
            "-serial", "file:%s" % SERIAL_LOG,
            "-d", "int", "-D", INT_LOG,
            "-accel", "tcg", "-display", "none",
            "-no-reboot", "-no-shutdown", "-m", "256M",
        ],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )

    try:
        # net_selftest() runs early (masked window). Waiting for the later
        # "[kbd] READY" proves the boot ran THROUGH the net phase into
        # vmm/usermode/ipc without wedging.
        if not wait_for(lambda: serial_contains("[kbd] READY"), 45):
            return fail("boot never reached the post-net '[kbd] READY' marker "
                        "(the networking phase may have wedged the boot)")
        time.sleep(0.5)  # let the [net] serial lines + pcap flush
    finally:
        qemu.terminate()
        try:
            qemu.wait(timeout=5)
        except subprocess.TimeoutExpired:
            qemu.kill()

    with open(SERIAL_LOG, "r", errors="replace") as f:
        serial = f.read()
    with open(INT_LOG, "r", errors="replace") as f:
        intlog = f.read()

    ok = True

    # ---- 1. Serial: the kernel's own account ----
    if "no RTL8139 (10EC:8139) on the PCI bus" in serial:
        return fail("kernel reported SKIP — no NIC bound (neither 10EC:8139 nor the "
                    "1022:2000 PCnet fallback was seen; check the -device %s,netdev=n0 "
                    "mapping)" % nic)

    m = re.search(r"\[net\] %s up: MAC=([0-9a-f:]+)" % driver_name, serial)
    if not m:
        return fail("no '[net] %s up: MAC=' line on serial" % driver_name)
    kernel_mac = parse_mac(m.group(1))
    if kernel_mac is None:
        return fail("could not parse the kernel-printed MAC %r" % m.group(1))
    print("[harness] kernel bound %s, MAC=%s" % (driver_name, m.group(1)))

    if "[net] TX ARP request: who-has 10.0.2.2 tell 10.0.2.15" not in serial:
        ok = fail("kernel did not report transmitting the ARP request") == 0

    r = re.search(r"\[net\] RX ARP reply: 10\.0\.2\.2 is-at ([0-9a-f:]+)", serial)
    if not r:
        ok = fail("kernel did not report parsing an ARP reply from 10.0.2.2") == 0
        kernel_gw_mac = None
    else:
        kernel_gw_mac = parse_mac(r.group(1))
        print("[harness] kernel learned gateway 10.0.2.2 is-at %s" % r.group(1))

    if "[net] TX ICMP echo request: ping 10.0.2.2" not in serial:
        ok = fail("kernel did not report transmitting the ICMP echo request") == 0
    if re.search(r"\[net\] RX ICMP echo reply: 10\.0\.2\.2 id=0xb0dd seq=1 "
                 r"\(\d+-byte payload echoed intact\)", serial):
        print("[harness] kernel received an ICMP echo reply from 10.0.2.2 "
              "(id/seq matched, payload echoed intact)")
    else:
        ok = fail("kernel did not report a valid ICMP echo reply from 10.0.2.2") == 0

    if "[net] v0.5 G-F networking self-test: PASS" not in serial:
        ok = fail("kernel networking self-test did not report PASS") == 0

    # ---- 2. PCAP: independent capture of the actual wire ----
    try:
        frames = read_pcap_frames(PCAP)
    except (OSError, ValueError) as e:
        return fail("could not read the packet capture %s: %s" % (PCAP, e))
    print("[harness] captured %d frames on the virtual wire" % len(frames))

    arps = [c for c in (classify_arp(fr) for fr in frames) if c is not None]

    req = next((a for a in arps
                if a[0] == "request" and a[3] == GATEWAY_IP), None)
    if req is None:
        ok = fail("no ARP *request* for 10.0.2.2 found in the capture") == 0
    else:
        _, req_src_mac, req_sender_ip, _ = req
        if req_src_mac != kernel_mac:
            ok = fail("captured ARP request source MAC %s != kernel-printed MAC %s"
                      % (req_src_mac.hex(":"), kernel_mac.hex(":"))) == 0
        elif req_sender_ip != GUEST_IP:
            ok = fail("captured ARP request sender IP %s != 10.0.2.15"
                      % ".".join(map(str, req_sender_ip))) == 0
        else:
            print("[harness] pcap: guest %s really sent ARP who-has 10.0.2.2 "
                  "(matches kernel MAC)" % req_src_mac.hex(":"))

    rep = next((a for a in arps
                if a[0] == "reply" and a[2] == GATEWAY_IP), None)
    if rep is None:
        ok = fail("no ARP *reply* from 10.0.2.2 found in the capture") == 0
    else:
        _, rep_src_mac, _, _ = rep
        if kernel_gw_mac is not None and rep_src_mac != kernel_gw_mac:
            ok = fail("captured ARP reply sender MAC %s != kernel-learned gateway MAC %s"
                      % (rep_src_mac.hex(":"), kernel_gw_mac.hex(":"))) == 0
        else:
            print("[harness] pcap: 10.0.2.2 really replied is-at %s "
                  "(matches kernel-learned gateway MAC)" % rep_src_mac.hex(":"))

    # ICMP echo request/reply, tied to the kernel MAC and to each other's payload.
    icmps = [c for c in (classify_icmp(fr) for fr in frames) if c is not None]

    echo_req = next((c for c in icmps
                     if c["type"] == ICMP_TYPE_ECHO_REQUEST and c["dst_ip"] == GATEWAY_IP), None)
    if echo_req is None:
        ok = fail("no ICMP *echo request* to 10.0.2.2 found in the capture") == 0
    elif echo_req["eth_src"] != kernel_mac:
        ok = fail("captured ICMP echo request source MAC %s != kernel-printed MAC %s"
                  % (echo_req["eth_src"].hex(":"), kernel_mac.hex(":"))) == 0
    elif echo_req["src_ip"] != GUEST_IP:
        ok = fail("captured ICMP echo request source IP %s != 10.0.2.15"
                  % ".".join(map(str, echo_req["src_ip"]))) == 0
    else:
        print("[harness] pcap: guest %s really sent an ICMP echo request to 10.0.2.2 "
              "(id=0x%04x seq=%d, %d-byte payload)"
              % (echo_req["eth_src"].hex(":"), echo_req["ident"],
                 echo_req["seq"], len(echo_req["payload"])))

    echo_rep = next((c for c in icmps
                     if c["type"] == ICMP_TYPE_ECHO_REPLY and c["src_ip"] == GATEWAY_IP), None)
    if echo_rep is None:
        ok = fail("no ICMP *echo reply* from 10.0.2.2 found in the capture") == 0
    elif echo_rep["dst_ip"] != GUEST_IP:
        ok = fail("captured ICMP echo reply destination IP %s != 10.0.2.15"
                  % ".".join(map(str, echo_rep["dst_ip"]))) == 0
    elif kernel_gw_mac is not None and echo_rep["eth_src"] != kernel_gw_mac:
        ok = fail("captured ICMP echo reply source MAC %s != kernel-learned gateway MAC %s"
                  % (echo_rep["eth_src"].hex(":"), kernel_gw_mac.hex(":"))) == 0
    elif echo_req is not None and (echo_rep["ident"] != echo_req["ident"]
                                   or echo_rep["seq"] != echo_req["seq"]):
        ok = fail("ICMP echo reply id/seq (0x%04x/%d) != request id/seq (0x%04x/%d)"
                  % (echo_rep["ident"], echo_rep["seq"],
                     echo_req["ident"], echo_req["seq"])) == 0
    elif echo_req is not None and echo_rep["payload"] != echo_req["payload"]:
        ok = fail("ICMP echo reply payload does not match the request payload") == 0
    else:
        print("[harness] pcap: 10.0.2.2 really replied to the ping "
              "(id=0x%04x seq=%d, payload echoed back byte-for-byte)"
              % (echo_rep["ident"], echo_rep["seq"]))

    # ---- 3. Fault trace: polled NIC adds no faults; chain intact ----
    def vcount(vec):
        return len(re.findall(r"v=%s" % vec, intlog))

    pf, sc = vcount("0e"), vcount("80")
    gp, ud, df = vcount("0d"), vcount("06"), vcount("08")
    if pf != 5 or sc != 2:
        ok = fail("unexpected fault profile: v=0e=%d (want 5), v=80=%d (want 2)" % (pf, sc)) == 0
    elif gp or ud or df:
        ok = fail("net phase introduced CPU faults: v=0d=%d v=06=%d v=08=%d" % (gp, ud, df)) == 0
    else:
        print("[harness] -d int trace: 5x#PF, 2xsyscall, 0x#GP/#UD/#DF — net added no faults")

    if ok:
        print("PASS: %s ARP + ICMP-echo round-trips verified end-to-end in QEMU "
              "(serial + independent pcap)" % driver_name)
        return 0
    return 1


if __name__ == "__main__":
    sys.exit(main())
