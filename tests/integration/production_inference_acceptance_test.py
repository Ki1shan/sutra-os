#!/usr/bin/env python3
"""Proof gate for native (non-fixture) inference in a VM.

The request is sent through the real SUTA transport envelope and the guest
response is decoded independently.  A package probe or a fixture marker is
not a generation pass: a pass needs a DONE response from qwen_runtime and,
unless the model selects EOS immediately, a TOKEN response as well.
"""

import argparse
import hashlib
import os
import re
import secrets
import shutil
import socket
import struct
import subprocess
import sys
import time
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]
DEFAULT_ISO = ROOT / "build" / "buddy-os.iso"
DEFAULT_DISK = ROOT / "build" / "model-disk.img"
LOG = ROOT / "build" / "production-inference.serial.log"
REQUIRED = (
    "[ai-svc] startup",
    "[ai-svc] model package present",
    "[qwen] LOAD SELF-TEST OK",
)
FIXTURE_MARKERS = ("FIXTURE INFERENCE", "QWENFIX.BF1", "LOCAL TEST MODE",
                   "LOCAL-FIXTURE-V1")
PROOF_FAILURE_MARKERS = (
    "[ai-svc] model package unavailable",
    "[qwen] RESIDENT MODEL LOAD FAIL",
    "[qwen] resident model missing tensor",
)
AIF_MAGIC = b"SUTA"
SUTN_MAGIC = b"SUTN"
AI_SCHEMA_VERSION = 1
AI_KIND_REQUEST = 3
AI_NATIVE_REQUEST = 1
AI_NATIVE_CANCEL = 2
AI_NATIVE_TOKEN = 3
AI_NATIVE_DONE = 4
AI_NATIVE_ERROR = 5
AI_NATIVE_STATUS_OK = 0
AI_NATIVE_STATUS_CANCELLED = 3
AI_NATIVE_STATUS_TIMEOUT = 4
AI_NATIVE_STATUS_OOM = 5
AI_NATIVE_STATUS_STAGE_FULL_LAYERS = 12
NATIVE_TIMEOUT_MS = 3600000
READY_MARKERS = REQUIRED + ("[ai-svc] HELLO sent, tools=",)
LOGITS_MARKER = "[ai-svc] NATIVE LOGITS rows="
FULL_LOGITS_MARKER = "[ai-svc] NATIVE FULL LOGITS rows=151936"


def service_ready(text):
    if not all(marker in text for marker in READY_MARKERS):
        return False
    hello = re.search(r"\[ai-svc\] HELLO sent, tools=(\d+)", text)
    published = re.search(r"\[ai-svc\] published (\d+) of (\d+) tools", text)
    return bool(
        hello and published and int(hello.group(1)) > 0 and
        hello.group(1) == published.group(1) == published.group(2)
    )


def sha256_file(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def unavailable(message):
    print("UNAVAILABLE: " + message, file=sys.stderr)
    return 2


def aif_crc32(data):
    # zlib is intentionally avoided here: this gate only needs the standard
    # library and the polynomial is the same one used by ai_ast.c.
    crc = 0xffffffff
    for byte in data:
        crc ^= byte
        for _ in range(8):
            crc = (crc >> 1) ^ (0xedb88320 if crc & 1 else 0)
    return (~crc) & 0xffffffff


def native_packet(request_id, token_id=0, max_new_tokens=1,
                  timeout_ms=NATIVE_TIMEOUT_MS):
    payload = struct.pack("<B H I I H I", 1, 1, max_new_tokens,
                          timeout_ms, 1, token_id)
    return (SUTN_MAGIC + bytes((1, AI_NATIVE_REQUEST)) +
            struct.pack("<I H H H", request_id, len(payload), 0, 0) + payload)


def native_cancel(request_id):
    return (SUTN_MAGIC + bytes((1, AI_NATIVE_CANCEL)) +
            struct.pack("<I H H H", request_id, 0, 0, 0))


def transport_frame(body, kind=AI_KIND_REQUEST):
    header = struct.pack("<HHIII", AI_SCHEMA_VERSION, kind, 1, len(body),
                         aif_crc32(body))
    return AIF_MAGIC + header + body


def parse_native(packet):
    if len(packet) < 28 or packet[:4] != SUTN_MAGIC or packet[4] != 1:
        raise ValueError("malformed native response header")
    payload = struct.unpack_from("<H", packet, 10)[0]
    if len(packet) != 16 + payload or payload < 12:
        raise ValueError("malformed native response length")
    detail_len = struct.unpack_from("<H", packet, 26)[0]
    if detail_len + 12 != payload:
        raise ValueError("malformed native response detail")
    detail = packet[28:28 + detail_len].decode("ascii")
    return {
        "kind": packet[5],
        "request_id": struct.unpack_from("<I", packet, 6)[0],
        "status": packet[16],
        "token_id": struct.unpack_from("<I", packet, 18)[0],
        "emitted": struct.unpack_from("<I", packet, 22)[0],
        "detail": detail,
    }


class NativeSocket:
    """Extract raw SUTN responses while ignoring startup SUTA frames."""

    def __init__(self, sock):
        self.sock = sock
        self.buffer = bytearray()
        self.closed = False

    def read_responses(self, timeout=0.2):
        if self.closed:
            return []
        self.sock.settimeout(timeout)
        try:
            chunk = self.sock.recv(8192)
            if not chunk:
                self.closed = True
                return []
            self.buffer.extend(chunk)
        except (socket.timeout, BlockingIOError):
            return []
        except OSError:
            self.closed = True
            return []
        responses = []
        while True:
            if self.buffer[:4] == AIF_MAGIC:
                if len(self.buffer) < 20:
                    break
                body_len = struct.unpack_from("<I", self.buffer, 12)[0]
                total = 20 + body_len
                if body_len > 4076 or len(self.buffer) < total:
                    break
                del self.buffer[:total]
                continue
            if self.buffer[:4] != SUTN_MAGIC:
                markers = ((self.buffer.find(AIF_MAGIC), AIF_MAGIC),
                           (self.buffer.find(SUTN_MAGIC), SUTN_MAGIC))
                available = [(index, marker) for index, marker in markers
                             if index >= 0]
                if not available:
                    keep = 0
                    for marker in (AIF_MAGIC, SUTN_MAGIC):
                        for size in range(min(len(self.buffer), len(marker) - 1),
                                          0, -1):
                            if self.buffer[-size:] == marker[:size]:
                                keep = max(keep, size)
                                break
                    if keep:
                        del self.buffer[:-keep]
                    else:
                        self.buffer.clear()
                    break
                index, marker = min(available, key=lambda candidate: candidate[0])
                del self.buffer[:index]
                if marker == AIF_MAGIC:
                    continue
            if len(self.buffer) < 16:
                break
            payload = struct.unpack_from("<H", self.buffer, 10)[0]
            total = 16 + payload
            if payload > 2048 or len(self.buffer) < total:
                break
            raw = bytes(self.buffer[:total])
            del self.buffer[:total]
            responses.append(parse_native(raw))
        return responses


def check_disk_entries(disk):
    mdir = shutil.which("mdir")
    if not mdir:
        return "mdir is required to inspect production disk artifacts"
    for name in ("MODEL.BF1", "MODEL.IDX", "AI_SVC.ELF", "AI_KEY.BIN"):
        result = subprocess.run([mdir, "-i", str(disk), "::/" + name],
                                cwd=ROOT, stdout=subprocess.DEVNULL,
                                stderr=subprocess.DEVNULL, check=False)
        if result.returncode:
            return "model disk is missing required guest artifact %s" % name
    for name in ("QWENFIX.BF1", "AI.LOC"):
        result = subprocess.run([mdir, "-i", str(disk), "::/" + name],
                                cwd=ROOT, stdout=subprocess.DEVNULL,
                                stderr=subprocess.DEVNULL, check=False)
        if result.returncode == 0:
            return "production model disk contains fixture artifact %s" % name
    return None


def vbox_manage():
    configured = os.environ.get("VBOXMANAGE")
    if configured:
        return configured
    return (
        shutil.which("VBoxManage") or
        shutil.which("VBoxManage.exe") or
        next((str(path) for path in (
            Path("/mnt/c/Program Files/Oracle/VirtualBox/VBoxManage.exe"),
            Path("/mnt/c/Program Files/VirtualBox/VBoxManage.exe"),
        ) if path.is_file()), None)
    )


def vbox_is_windows(vbox):
    return bool(vbox and str(vbox).lower().endswith((".exe", ".bat", ".cmd")))


def native_hosts(args):
    """Return host addresses that can reach a VirtualBox COM2 tcpserver.

    A Windows VirtualBox process launched from WSL2 may bind its serial server
    in the Windows host namespace rather than the WSL loopback namespace.  Try
    loopback first (the normal Linux and mirrored-networking case), then the
    WSL gateway address.  An explicit --native-host remains authoritative.
    """
    if args.native_host:
        return [args.native_host]
    hosts = ["127.0.0.1"]
    if args.target.startswith("virtualbox") and vbox_is_windows(vbox_manage()):
        gateway_candidates = []
        configured_gateway = os.environ.get("SUTRA_WSL_GATEWAY")
        if configured_gateway:
            gateway_candidates.append(configured_gateway)
        try:
            # WSL2's generated resolv.conf may point at a DNS proxy rather
            # than the Windows host.  The default route is the reliable host
            # address for a Windows VBoxManage TCP serial server.
            for line in Path("/proc/net/route").read_text().splitlines()[1:]:
                fields = line.split()
                if len(fields) >= 3 and fields[1] == "00000000":
                    gateway = struct.pack("<I", int(fields[2], 16))
                    gateway_candidates.append(socket.inet_ntoa(gateway))
                    break
        except (OSError, ValueError):
            pass
        try:
            gateway_candidates.extend(
                line.split()[1] for line in Path("/etc/resolv.conf").read_text().splitlines()
                if line.startswith("nameserver ") and len(line.split()) > 1
            )
        except OSError:
            pass
        for gateway in gateway_candidates:
            if gateway not in hosts:
                hosts.append(gateway)
    return hosts


def preflight(args):
    if not args.iso.is_file():
        return "ISO missing: %s" % args.iso
    if not args.disk.is_file():
        return "model disk missing: %s (run scripts/run_model.sh first)" % args.disk
    if args.ram_mb < 1024:
        return "production RAM profile must be at least 1024 MiB"
    if args.disk.stat().st_size < args.disk_mb * 1024 * 1024:
        return "model disk is smaller than the required %d MiB profile" % args.disk_mb
    package = ROOT / "ai" / "model"
    required_files = ("model.safetensors", "MODEL_MANIFEST.json", "config.json",
                      "tokenizer.json")
    missing = [name for name in required_files if not (package / name).is_file()]
    if missing:
        return "production model package is absent: " + ", ".join(missing)
    validator = ROOT / "scripts" / "validate_model_package.py"
    try:
        checked = subprocess.run(
            [sys.executable, str(validator), str(package)], cwd=ROOT,
            capture_output=True, text=True, check=False)
    except OSError as exc:
        return "model package validator unavailable: %s" % exc
    if checked.returncode:
        diagnostic = (checked.stdout + checked.stderr).strip().splitlines()
        return "production model package hash/manifest check failed: %s" % (
            diagnostic[-1] if diagnostic else "no diagnostic")
    disk_problem = check_disk_entries(args.disk)
    if disk_problem:
        return disk_problem
    if args.target == "qemu" and shutil.which("qemu-system-x86_64") is None:
        return "qemu-system-x86_64 is not installed or not on PATH"
    if args.target.startswith("virtualbox") and \
            vbox_manage() is None:
        return "VBoxManage is not installed or not on PATH"
    if args.target.startswith("virtualbox"):
        vbox = vbox_manage()
        vm = "sutra-os-model-" + ("uefi" if args.target == "virtualbox-uefi" else "bios")
        try:
            info = subprocess.check_output(
                [vbox, "showvminfo", vm, "--machinereadable"],
                cwd=ROOT, stderr=subprocess.STDOUT, text=True)
        except (OSError, subprocess.CalledProcessError):
            return "VirtualBox VM is unavailable: %s (run scripts/run_model.sh first)" % vm
        memory = next((line for line in info.splitlines()
                       if line.startswith("memory=")), "")
        if memory != "memory=%d" % args.ram_mb:
            return "VirtualBox VM RAM profile is %s, expected %d MiB" % (
                memory or "unset", args.ram_mb)
        expected = "efi" if args.target == "virtualbox-uefi" else "bios"
        firmware = next((line.split("=", 1)[1].strip().strip('"').lower()
                         for line in info.splitlines()
                         if line.startswith("firmware=")), "")
        if firmware != expected:
            return "VirtualBox VM firmware does not match %s profile" % args.target
        uart = next((line.split("=", 1)[1].strip().strip('"').lower()
                          for line in info.splitlines()
                          if line.startswith("uartmode2=")), "")
        if not uart.startswith("tcpserver,"):
            return "VirtualBox VM COM2 tcpserver is not configured for native inference"
        try:
            uart_port = int(uart.split(",", 1)[1])
        except (IndexError, ValueError):
            return "VirtualBox VM COM2 tcpserver port is malformed"
        if uart_port != args.native_port:
            return "VirtualBox VM COM2 port is %d, expected %d" % (
                uart_port, args.native_port)
        vdi = ROOT / "build" / ("%s.vdi" %
                                ("sutra-os-model-uefi" if
                                 args.target == "virtualbox-uefi" else
                                 "sutra-os-model-bios"))
        if not vdi.is_file():
            return "VirtualBox model-disk VDI is missing: %s" % vdi
        if vdi.stat().st_mtime < args.disk.stat().st_mtime:
            return "VirtualBox model-disk VDI is older than model-disk.img; rerun launcher"
        stamp = Path(str(vdi) + ".sha256")
        if stamp.is_file():
            recorded = stamp.read_text(errors="replace").strip().split()
            if not recorded or recorded[0] != sha256_file(args.disk):
                return "VirtualBox model-disk VDI hash stamp is stale; rerun launcher"
    return None


def command(args):
    if args.target == "qemu":
        return [
            "qemu-system-x86_64", "-cdrom", str(args.iso), "-boot", "d",
            "-drive", "file=%s,if=ide,index=0,format=raw" % args.disk,
            "-serial", "file:%s" % LOG, "-display", "none", "-no-reboot",
            "-no-shutdown", "-m", "%dM" % args.ram_mb,
            "-chardev", "socket,id=aibr,host=127.0.0.1,port=%d,server=on,wait=off"
            % args.native_port, "-serial", "chardev:aibr",
        ]
    vbox = vbox_manage()
    vm = "sutra-os-model-" + ("uefi" if args.target == "virtualbox-uefi" else "bios")
    return [vbox, "startvm", vm, "--type", "headless"]


def stop_virtualbox(args):
    if args.target.startswith("virtualbox"):
        vbox = vbox_manage()
        vm = "sutra-os-model-" + ("uefi" if args.target == "virtualbox-uefi" else "bios")
        if vbox:
            subprocess.run([vbox, "controlvm", vm, "poweroff"], cwd=ROOT,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                           check=False)


def run(args):
    if args.prepare:
        # The key is deliberately generated for this acceptance image only; it
        # is never compiled into the guest and is not a production credential.
        os.environ.setdefault("SUTRA_APPROVAL_KEY_HEX", secrets.token_hex(32))
        launcher = ROOT / "scripts" / "run_model.sh"
        bash = shutil.which("bash")
        launcher_command = ([bash, str(launcher)] if bash else [str(launcher)])
        result = subprocess.run(
            launcher_command + [args.target.replace("virtualbox-", "vbox-"),
             "--prepare-only"], cwd=ROOT)
        if result.returncode:
            return unavailable("model image preparation failed")
    problem = preflight(args)
    if problem:
        return unavailable(problem)
    if args.target.startswith("virtualbox"):
        # Acceptance owns these named VMs. A stale running instance would retain
        # old firmware/media and could make a restart look like fresh evidence.
        stop_virtualbox(args)
        time.sleep(0.5)
    log = (ROOT / "build" /
           ("sutra-os-model-%s-serial.log" %
            ("uefi" if args.target == "virtualbox-uefi" else "bios"))
           if args.target.startswith("virtualbox") else LOG)
    log.parent.mkdir(parents=True, exist_ok=True)
    log.unlink(missing_ok=True)
    print("ISO sha256=%s" % sha256_file(args.iso))
    print("model-disk sha256=%s" % sha256_file(args.disk))
    try:
        proc = subprocess.Popen(command(args), cwd=ROOT,
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    except OSError as exc:
        return unavailable("%s toolchain/VM launch failed: %s" % (args.target, exc))
    started = time.monotonic()
    native = None
    native_sent = False
    cancel_sent = False
    response_done = None
    response_stage_done = False
    response_tokens = 0
    token_emissions = []
    native_timeout_ms = args.native_timeout_ms
    if native_timeout_ms is None:
        native_timeout_ms = min(
            NATIVE_TIMEOUT_MS,
            max(1000, int(max(args.timeout - 5, 1) * 1000)),
        )
    try:
        while time.monotonic() - started < args.timeout:
            text = log.read_text(errors="replace") if log.exists() else ""
            if any(marker in text for marker in FIXTURE_MARKERS):
                print("FAIL: fixture inference was used; production proof is required")
                return 1
            failure_marker = next(
                (marker for marker in PROOF_FAILURE_MARKERS if marker in text), None)
            if failure_marker:
                print("FAIL: guest reported production readiness failure: %s" %
                      failure_marker)
                return 1
            if native is None and service_ready(text):
                for host in native_hosts(args):
                    try:
                        sock = socket.create_connection((host, args.native_port),
                                                        timeout=1)
                        native = NativeSocket(sock)
                        print("native COM2 connected: %s:%d" %
                              (host, args.native_port))
                        break
                    except OSError:
                        native = None
            if native is not None and not native_sent:
                native.sock.sendall(transport_frame(
                    native_packet(1, token_id=args.token_id,
                                  max_new_tokens=args.max_new_tokens,
                                  timeout_ms=native_timeout_ms)))
                native_sent = True
                print("native request sent: request_id=1 token_id=%d "
                      "max_new_tokens=%d timeout_ms=%d" %
                      (args.token_id, args.max_new_tokens, native_timeout_ms))
            if native is not None:
                for response in native.read_responses():
                    if response["request_id"] != 1:
                        continue
                    if response["kind"] == AI_NATIVE_TOKEN:
                        if response["status"] != AI_NATIVE_STATUS_OK:
                            print("FAIL: native TOKEN status=%d detail=%s" %
                                  (response["status"], response["detail"]))
                            return 1
                        expected_emitted = response_tokens + 1
                        if response["emitted"] != expected_emitted:
                            print("FAIL: native TOKEN emitted=%d, expected %d" %
                                  (response["emitted"], expected_emitted))
                            return 1
                        response_tokens += 1
                        token_emissions.append(response)
                    elif response["kind"] == AI_NATIVE_ERROR:
                        status = response["status"]
                        if cancel_sent and status == AI_NATIVE_STATUS_CANCELLED:
                            print("CANCELLED: guest acknowledged native cancellation")
                            stop_virtualbox(args) if args.target.startswith("virtualbox") else proc.terminate()
                            return 124
                        print("FAIL: native inference error status=%d detail=%s" %
                              (status, response["detail"]))
                        return 1
                    elif response["kind"] == AI_NATIVE_DONE:
                        if response["status"] == AI_NATIVE_STATUS_STAGE_FULL_LAYERS:
                            if response_stage_done or response["emitted"] != 0:
                                print("FAIL: malformed full-layer milestone")
                                return 1
                            response_stage_done = True
                        elif response["status"] == AI_NATIVE_STATUS_OK:
                            if response_done is not None:
                                print("FAIL: duplicate native DONE response")
                                return 1
                            response_done = response
                        else:
                            print("FAIL: native DONE status=%d detail=%s" %
                                  (response["status"], response["detail"]))
                            return 1
                if native.closed and response_done is None:
                    print("FAIL: native COM2 closed before final DONE response")
                    return 1
            if cancel_sent and response_done is not None:
                print("CANCELLED: guest completed after cancellation request")
                stop_virtualbox(args) if args.target.startswith("virtualbox") else proc.terminate()
                return 124
            if all(marker in text for marker in REQUIRED) and response_done is not None:
                pass_match = None
                for line in text.splitlines():
                    if "[ai-svc] NATIVE INFERENCE PASS generated_tokens=" in line:
                        try:
                            pass_match = int(line.rsplit("=", 1)[1])
                        except ValueError:
                            pass_match = -1
                        break
                completed_layers = {
                    int(match.group(1))
                    for match in re.finditer(
                        r"\[qwen\] full layer complete=(\d+)", text)
                }
                expected_layers = set(range(28))
                if completed_layers != expected_layers:
                    print("FAIL: native DONE arrived without all 28 completed layers")
                    return 1
                # The serial trace is the authoritative full-layer evidence.
                # COM2 may lose the optional stage packet while the final
                # response stream remains intact (observed with VirtualBox
                # UEFI); do not turn a complete, independently logged walk
                # into a false negative.
                if LOGITS_MARKER not in text:
                    print("FAIL: native DONE arrived without full-vocabulary logits evidence")
                    return 1
                if response_done["status"] != AI_NATIVE_STATUS_OK:
                    print("FAIL: native DONE status=%d detail=%s" %
                          (response_done["status"], response_done["detail"]))
                    return 1
                serial_tokens = [
                    (int(match.group(1)), int(match.group(2)))
                    for match in re.finditer(
                        r"\[ai-svc\] NATIVE TOKEN id=(\d+) emitted=(\d+)",
                        text)
                ]
                transport_token_loss = False
                if response_done["emitted"] != response_tokens:
                    # VirtualBox's TCP-backed 16550 can lose an intermediate
                    # frame while still delivering the terminal DONE frame.
                    # The guest's COM1 trace is independent of COM2 and proves
                    # that the callback emitted the expected token; retain the
                    # strict transport check for QEMU and for inconsistent logs.
                    if not args.target.startswith("virtualbox") or \
                            len(serial_tokens) != response_done["emitted"] or \
                            any(emitted != index + 1 or token_id < 0
                                for index, (token_id, emitted)
                                in enumerate(serial_tokens)):
                        print("FAIL: native DONE emitted=%d, observed %d TOKEN responses" %
                              (response_done["emitted"], response_tokens))
                        return 1
                    transport_token_loss = True
                    print("WARNING: VirtualBox COM2 lost %d TOKEN frame(s); "
                          "accepted independent serial TOKEN evidence" %
                          (response_done["emitted"] - response_tokens))
                if pass_match != response_done["emitted"]:
                    print("FAIL: serial PASS generated_tokens=%s does not match native DONE=%d" %
                          (pass_match if pass_match is not None else "missing",
                           response_done["emitted"]))
                    return 1
                if FULL_LOGITS_MARKER not in text:
                    print("FAIL: native pass did not prove full vocabulary scan")
                    return 1
                if response_done["emitted"] == 0 and "EOS" not in response_done["detail"]:
                    print("FAIL: zero-token DONE is not explicitly an EOS completion")
                    return 1
                if not transport_token_loss and len(token_emissions) != response_done["emitted"]:
                    print("FAIL: native TOKEN/DONE emission count mismatch")
                    return 1
                if "[ai-svc] NATIVE INFERENCE PASS" in text:
                    print("PRODUCTION NATIVE INFERENCE PASS")
                    return 0
            if args.cancel_after and not cancel_sent and native_sent and \
                    time.monotonic() - started >= args.cancel_after:
                if native is not None:
                    try:
                        native.sock.sendall(transport_frame(native_cancel(1)))
                        cancel_sent = True
                        print("CANCEL requested: request_id=1")
                    except OSError:
                        pass
            if args.cancel_after and not native_sent and \
                    time.monotonic() - started >= args.cancel_after:
                stop_virtualbox(args) if args.target.startswith("virtualbox") else proc.terminate()
                print("CANCELLED: VM stopped at requested cancellation point")
                return 124
            if args.target == "qemu" and proc.poll() is not None:
                return unavailable("QEMU exited before production proof")
            if args.target.startswith("virtualbox") and proc.poll() not in (None, 0):
                return unavailable("VirtualBox startvm failed")
            time.sleep(0.1)
        stop_virtualbox(args) if args.target.startswith("virtualbox") else proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
        text = log.read_text(errors="replace") if log.exists() else ""
        if cancel_sent:
            print("CANCELLED: VM stopped after native cancellation request")
            return 124
        missing = ", ".join(marker for marker in REQUIRED if marker not in text)
        if native is None:
            missing = (missing + "; " if missing else "") + "native COM2 response channel"
        print("FAIL: production inference proof timed out; missing evidence: %s" % missing)
        if log.exists():
            print("Serial artifact: %s (sha256=%s)" % (log, sha256_file(log)))
        return 1
    finally:
        if native is not None:
            native.sock.close()
        if args.target.startswith("virtualbox"):
            stop_virtualbox(args)
        elif proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--target", choices=("qemu", "virtualbox-bios", "virtualbox-uefi"), default="qemu")
    parser.add_argument("--iso", type=Path, default=DEFAULT_ISO)
    parser.add_argument("--disk", type=Path, default=DEFAULT_DISK)
    parser.add_argument("--ram-mb", type=int, default=None,
                        help="guest RAM in MiB (defaults to 2048 for QEMU and "
                             "SUTRA_MODEL_RAM_MB or 4096 for VirtualBox)")
    parser.add_argument("--disk-mb", type=int, default=1536)
    parser.add_argument("--timeout", type=float, default=3600)
    parser.add_argument("--native-timeout-ms", type=int, default=None,
                        help="guest native request deadline (default: proof timeout minus 5 seconds)")
    parser.add_argument("--token-id", type=int, default=0,
                        help="input token ID for the bounded native inference request")
    parser.add_argument("--max-new-tokens", type=int, default=1,
                        help="generated tokens to request from the guest runtime")
    parser.add_argument("--native-port", type=int, default=45573,
                        help="QEMU/VirtualBox COM2 localhost port (must be free)")
    parser.add_argument("--native-host", default=None,
                        help="host for native COM2 (defaults to loopback, then the WSL gateway for Windows VirtualBox)")
    parser.add_argument("--cancel-after", type=float, default=0,
                        help="stop the VM and report cancellation at this many seconds")
    parser.add_argument("--prepare", action="store_true",
                        help="build the ISO and provision the model disk first")
    args = parser.parse_args()
    if args.native_timeout_ms is not None and not 0 < args.native_timeout_ms <= NATIVE_TIMEOUT_MS:
        parser.error("--native-timeout-ms must be between 1 and %d" % NATIVE_TIMEOUT_MS)
    if args.ram_mb is None:
        default_ram = ("4096" if args.target.startswith("virtualbox") else "2048")
        args.ram_mb = int(os.environ.get("SUTRA_MODEL_RAM_MB", default_ram))
    if not 0 <= args.token_id < 151936:
        parser.error("--token-id must be between 0 and 151935")
    if not 1 <= args.max_new_tokens <= 32768:
        parser.error("--max-new-tokens must be between 1 and 32768")
    if args.timeout <= 5:
        parser.error("--timeout must be greater than 5 seconds")
    return run(args)


if __name__ == "__main__":
    raise SystemExit(main())
