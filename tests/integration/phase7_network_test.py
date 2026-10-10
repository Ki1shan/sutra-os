#!/usr/bin/env python3
"""Phase 7 network acceptance gate for QEMU and VirtualBox.

The harness is deliberately strict: a missing executable, missing ISO, timeout,
or an absent expected marker is a failure, never a skip.  Artifacts are kept in
build/phase7-network so this also works on Windows (and does not use /tmp).
"""

import argparse
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[2]
ISO = ROOT / "build" / "buddy-os.iso"
OUT = ROOT / "build" / "phase7-network"
NIC = "Am79C970A"  # VirtualBox's emulated AMD PCnet adapter.


def die(message):
    print("FAIL: " + message)
    return 1


def require_tool(name):
    if shutil.which(name) is None:
        raise RuntimeError("%s is not installed/on PATH" % name)


def vbox_manage():
    return shutil.which("VBoxManage") or shutil.which("VBoxManage.exe")


def vbox_path(path, vbox=None):
    """Return a path understood by the VirtualBox host process."""
    if vbox and str(vbox).lower().endswith((".exe", ".bat", ".cmd")):
        converter = shutil.which("wslpath") or shutil.which("cygpath")
        if converter is None:
            raise RuntimeError("wslpath or cygpath is required for Windows VirtualBox")
        flag = "-w" if converter.lower().endswith("wslpath") else "-w"
        result = subprocess.run([converter, flag, str(path)],
                                check=True, capture_output=True, text=True)
        return result.stdout.strip()
    if os.name == "nt":
        return str(path)
    try:
        result = subprocess.run(["wslpath", "-w", str(path)],
                                check=True, capture_output=True, text=True)
    except (OSError, subprocess.CalledProcessError):
        return str(path)
    return result.stdout.strip()


def read(path):
    try:
        return path.read_text(errors="replace")
    except OSError as exc:
        raise RuntimeError("cannot read %s: %s" % (path, exc))


def pcap_protocols(path):
    data = path.read_bytes()
    if len(data) < 24 or data[:4] not in (b"\xd4\xc3\xb2\xa1", b"\xa1\xb2\xc3\xd4"):
        raise RuntimeError("QEMU pcap is missing or not classic libpcap")
    endian = "<" if data[:4] == b"\xd4\xc3\xb2\xa1" else ">"
    found = set()
    off = 24
    while off + 16 <= len(data):
        _, _, size, _ = struct.unpack_from(endian + "IIII", data, off)
        off += 16
        if off + size > len(data):
            raise RuntimeError("truncated QEMU pcap record")
        frame = data[off:off + size]
        off += size
        if len(frame) < 14:
            continue
        ethertype = struct.unpack_from(">H", frame, 12)[0]
        if ethertype == 0x0806 and len(frame) >= 22:
            opcode = struct.unpack_from(">H", frame, 20)[0]
            found.add("arp-request" if opcode == 1 else "arp-reply" if opcode == 2 else "arp-other")
        elif ethertype == 0x0800 and len(frame) >= 24 and frame[23] == 1:
            ihl = (frame[14] & 0x0f) * 4
            if len(frame) >= 14 + ihl + 2:
                found.add("icmp-request" if frame[14 + ihl] == 8
                          else "icmp-reply" if frame[14 + ihl] == 0 else "icmp-other")
    return found


def markers(serial, unavailable=False, pcnet=False):
    if unavailable:
        wanted = (
            "[net] no RTL8139 (10EC:8139) on the PCI bus",
            "[net] ===== end G-F self-test (skipped, no NIC) =====",
        )
        forbidden = ("[net] v0.5 G-F networking self-test: PASS",
                     "[net] RTL8139 up:")
    else:
        wanted = (
            ("[net] PCI discovered 1022:2000 AMD Am79C970A PCnet" if pcnet
             else "[net] PCI discovered 10EC:8139 RTL8139"),
            "[net] TX ARP request: who-has 10.0.2.2 tell 10.0.2.15",
            "[net] RX ARP reply: 10.0.2.2 is-at ",
            "[net] TX ICMP echo request: ping 10.0.2.2",
            "[net] RX ICMP echo reply: 10.0.2.2 id=0xb0dd seq=1 (32-byte payload echoed intact)",
            "[net] v0.5 G-F networking self-test: PASS",
        )
        forbidden = ("[net] no RTL8139", "self-test (init failure)", "self-test (no ARP reply)",
                     "self-test (no ICMP reply)")
    missing = [m for m in wanted if m not in serial]
    bad = [m for m in forbidden if m in serial]
    if missing:
        raise RuntimeError("serial missing expected marker(s): %s" % ", ".join(missing))
    if bad:
        raise RuntimeError("serial contains failure/unavailable marker(s): %s" % ", ".join(bad))
    mac = re.search(r"\[net\] (?:RTL8139|PCnet) up: MAC=([0-9a-f]{2}(?::[0-9a-f]{2}){5})", serial)
    if not unavailable and not mac:
        raise RuntimeError("network backend MAC was not printed in canonical form")
    return mac.group(1) if mac else None


def run_qemu(unavailable):
    require_tool("qemu-system-x86_64")
    if not ISO.is_file():
        raise RuntimeError("ISO not found: %s (run `make iso` first)" % ISO)
    OUT.mkdir(parents=True, exist_ok=True)
    tag = "qemu-unavailable" if unavailable else "qemu"
    serial_path = OUT / (tag + ".serial.log")
    pcap_path = OUT / (tag + ".pcap")
    for path in (serial_path, pcap_path):
        try:
            path.unlink()
        except FileNotFoundError:
            pass
    cmd = ["qemu-system-x86_64", "-cdrom", str(ISO), "-serial", "file:" + str(serial_path),
           "-accel", "tcg", "-display", "none", "-no-reboot", "-no-shutdown", "-m", "256M"]
    if not unavailable:
        cmd += ["-netdev", "user,id=n0", "-device", "rtl8139,netdev=n0",
                "-object", "filter-dump,id=dump0,netdev=n0,file=" + str(pcap_path)]
    proc = subprocess.Popen(cmd, cwd=str(ROOT), stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    try:
        deadline = time.time() + 45
        while time.time() < deadline:
            if serial_path.exists() and "[kbd] READY" in read(serial_path):
                break
            if proc.poll() is not None:
                raise RuntimeError("QEMU exited early with status %s" % proc.returncode)
            time.sleep(.2)
        else:
            raise RuntimeError("QEMU timed out before [kbd] READY")
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
    serial = read(serial_path)
    mac = markers(serial, unavailable)
    if not unavailable:
        if not pcap_path.is_file() or pcap_path.stat().st_size < 24:
            raise RuntimeError("QEMU produced no usable independent pcap: %s" % pcap_path)
        protocols = pcap_protocols(pcap_path)
        required = {"arp-request", "arp-reply", "icmp-request", "icmp-reply"}
        if not required.issubset(protocols):
            raise RuntimeError("QEMU pcap lacks independent ARP/ICMP evidence: %s"
                               % ", ".join(sorted(protocols)))
        print("PASS: QEMU PCI/RTL8139/Ethernet/ARP/ICMP verified; serial=%s pcap=%s"
              % (serial_path, pcap_path))
    else:
        print("PASS: QEMU no-NIC expected-unavailable behavior verified; serial=%s" % serial_path)
    if mac:
        print("      guest MAC=%s" % mac)


def run_vbox():
    vbox = vbox_manage()
    if vbox is None:
        raise RuntimeError("VBoxManage or VBoxManage.exe is not installed/on PATH")
    if not ISO.is_file():
        raise RuntimeError("ISO not found: %s (run `make iso` first)" % ISO)
    OUT.mkdir(parents=True, exist_ok=True)
    name = "buddy-os-phase7-network"
    serial_path = OUT / "virtualbox.serial.log"
    pcap_path = OUT / "virtualbox.pcap"
    for path in (serial_path, pcap_path):
        try:
            path.unlink()
        except FileNotFoundError:
            pass
    exists = subprocess.run([vbox, "showvminfo", name], stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL).returncode == 0
    if not exists:
        subprocess.run([vbox, "createvm", "--name", name, "--ostype", "Other_64",
                        "--register"], check=True)
        subprocess.run([vbox, "modifyvm", name, "--memory", "256", "--cpus", "1",
                        "--firmware", "bios", "--nic1", "nat", "--nictype1", NIC,
                        "--nictrace1", "on", "--nictracefile1", vbox_path(pcap_path, vbox),
                        "--uart1", "0x3F8", "4", "--uartmode1", "file", vbox_path(serial_path, vbox)],
                       check=True)
        subprocess.run([vbox, "storagectl", name, "--name", "IDE", "--add", "ide"],
                       check=True)
    else:
        subprocess.run([vbox, "modifyvm", name, "--nic1", "nat", "--nictype1", NIC,
                        "--nictrace1", "on", "--nictracefile1", vbox_path(pcap_path, vbox),
                        "--uart1", "0x3F8", "4", "--uartmode1", "file", vbox_path(serial_path, vbox)],
                       check=True)
    subprocess.run([vbox, "storageattach", name, "--storagectl", "IDE", "--port", "0",
                    "--device", "0", "--type", "dvddrive", "--medium", vbox_path(ISO, vbox)],
                   check=True)
    subprocess.run([vbox, "startvm", name, "--type", "headless"], check=True)
    try:
        deadline = time.time() + 60
        while time.time() < deadline:
            if serial_path.exists() and "[kbd] READY" in read(serial_path):
                break
            time.sleep(.5)
        else:
            raise RuntimeError("VirtualBox timed out before [kbd] READY")
        serial = read(serial_path)
        markers(serial, unavailable=False, pcnet=True)
        if "[net] PCI discovered 1022:2000 AMD Am79C970A PCnet" not in serial:
            raise RuntimeError("VirtualBox run did not discover the PCnet PCI device")
        info = subprocess.check_output([vbox, "showvminfo", name, "--machinereadable"],
                                       text=True, errors="replace")
        if 'nictype1="Am79C970A"' not in info:
            raise RuntimeError("VirtualBox NIC is not Am79C970A (RTL8139-compatible)")
        if not pcap_path.is_file() or not {"arp-request", "arp-reply", "icmp-request", "icmp-reply"}.issubset(
                pcap_protocols(pcap_path)):
            raise RuntimeError("VirtualBox capture lacks independent ARP/ICMP evidence")
        print("PASS: VirtualBox headless PCnet ARP/ICMP and serial gate verified; serial=%s"
              % serial_path)
    finally:
        subprocess.run([vbox, "controlvm", name, "poweroff"],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--target", choices=("qemu", "vbox"), required=True)
    parser.add_argument("--unavailable", action="store_true",
                        help="QEMU only: deliberately omit the NIC and require explicit SKIP")
    args = parser.parse_args()
    if args.unavailable and args.target != "qemu":
        return die("--unavailable is only valid with --target qemu")
    try:
        run_qemu(args.unavailable) if args.target == "qemu" else run_vbox()
        return 0
    except (OSError, RuntimeError, subprocess.CalledProcessError) as exc:
        return die(str(exc))


if __name__ == "__main__":
    sys.exit(main())
