#!/usr/bin/env python3
"""Verify real BF16 model replies through the guest desktop IPC request path."""

import argparse
import hashlib
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
VM_NAME = os.environ.get("SUTRA_MODEL_VM", "sutra-os-model-bios")


def configured_path(name, default):
    path = Path(os.environ.get(name, default))
    return path if path.is_absolute() else ROOT / path


DISK = configured_path("SUTRA_MODEL_DISK", "build/model-disk.img")
VDI = ROOT / "build" / (VM_NAME + ".vdi")
DISK_STAMP = VDI.with_suffix(VDI.suffix + ".sha256")
SERIAL_LOG = configured_path(
    "SUTRA_MODEL_SERIAL", "build/" + VM_NAME + "-serial.log")
PASS_MARKERS = (
    "[qwen] model FULLY RESIDENT in RAM:",
    "[ai-svc] model package present",
    "[ai-svc] tokenizer tables loaded",
    "[chat] CHAT_PROMPT_PASS seq=201",
    "[chat] TERMINAL_PROMPT_PASS seq=202",
    "[chat] CHAT-AND-TERMINAL-IPC-PASS",
)
FAIL_MARKERS = (
    "[chat] CHAT_PROMPT_FAIL",
    "[chat] TERMINAL_PROMPT_FAIL",
    "[chat] CHAT-AND-TERMINAL-IPC-FAIL",
    "[ai-svc] text inference failed:",
    "[ai-svc] final text inference failed:",
)


def vbox_manage():
    configured = shutil.which("VBoxManage") or shutil.which("VBoxManage.exe")
    if configured:
        return configured
    if os.name == "nt":
        install_path = os.environ.get("VBOX_MSI_INSTALL_PATH")
        candidates = [Path(r"C:\Program Files\Oracle\VirtualBox")]
        if install_path:
            candidates.insert(0, Path(install_path))
        for directory in candidates:
            executable = directory / "VBoxManage.exe"
            if executable.is_file():
                return str(executable)
    for path in (
        Path("/mnt/c/Program Files/Oracle/VirtualBox/VBoxManage.exe"),
        Path("/mnt/c/Program Files/VirtualBox/VBoxManage.exe"),
    ):
        if path.is_file():
            return str(path)
    return None


def read_log():
    try:
        return SERIAL_LOG.read_text(errors="replace")
    except FileNotFoundError:
        return ""


def sha256_file(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.digest()


def vm_info(vbox):
    result = subprocess.run(
        [vbox, "showvminfo", VM_NAME, "--machinereadable"],
        cwd=ROOT, capture_output=True, text=True, check=False,
    )
    if result.returncode:
        return None, result.stderr.strip() or result.stdout.strip()
    values = {}
    for line in result.stdout.splitlines():
        if "=" in line:
            key, value = line.split("=", 1)
            values[key] = value.strip().strip('"')
    return values, None


def fail(message):
    print("FAIL: " + message)
    tail = read_log()[-6000:]
    if tail:
        print("Guest serial diagnostics:\n" + tail)
    return 1


def windows_to_wsl_path(path):
    drive, tail = os.path.splitdrive(str(Path(path).resolve()))
    if not drive:
        raise ValueError("expected a Windows drive path for WSL mcopy")
    return "/mnt/%s/%s" % (drive[0].lower(), tail.lstrip("\\/").replace("\\", "/"))


def copy_probe_init(probe_copy):
    mcopy = shutil.which("mcopy")
    if mcopy:
        command = [mcopy, "-o", "-i", str(DISK), "::/INIT.ELF", str(probe_copy)]
    elif os.name == "nt" and shutil.which("wsl.exe"):
        command = [
            "wsl.exe", "-d", os.environ.get("SUTRA_WSL_DISTRO", "Ubuntu"),
            "--", "mcopy", "-o", "-i", windows_to_wsl_path(DISK),
            "::/INIT.ELF", windows_to_wsl_path(probe_copy),
        ]
    else:
        return None
    return subprocess.run(
        command, cwd=ROOT, capture_output=True, text=True, check=False)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--timeout", type=float, default=1200,
                        help="maximum seconds to wait for both short model replies")
    args = parser.parse_args()
    if args.timeout <= 0:
        parser.error("--timeout must be positive")

    vbox = vbox_manage()
    if not vbox:
        print("UNAVAILABLE: VBoxManage is not installed or not on PATH",
              file=sys.stderr)
        return 2
    if not DISK.is_file() or not VDI.is_file() or not DISK_STAMP.is_file():
        print("UNAVAILABLE: prepare the VirtualBox BIOS model image first",
              file=sys.stderr)
        return 2

    validator = ROOT / "scripts" / "validate_model_package.py"
    checked = subprocess.run(
        [sys.executable, str(validator), str(ROOT / "ai" / "model")],
        cwd=ROOT, capture_output=True, text=True, check=False,
    )
    if checked.returncode:
        print("FAIL: production model package validation failed\n" +
              checked.stdout + checked.stderr)
        return 1

    expected_disk_hash = sha256_file(DISK).hex()
    if DISK_STAMP.read_text(errors="replace").strip() != expected_disk_hash:
        print("UNAVAILABLE: VirtualBox model disk is stale; prepare the image again",
              file=sys.stderr)
        return 2

    info, error = vm_info(vbox)
    if error:
        print("UNAVAILABLE: " + error, file=sys.stderr)
        return 2
    if info.get("memory") != "4096" or info.get("firmware", "").lower() != "bios":
        print("UNAVAILABLE: expected a 4096 MiB VirtualBox BIOS profile",
              file=sys.stderr)
        return 2
    if info.get("VMState", "").lower() not in ("poweroff", "aborted"):
        print("UNAVAILABLE: refusing to disturb VM in state " +
              info.get("VMState", "unknown"), file=sys.stderr)
        return 2

    probe_copy = ROOT / "build" / "production-chat-probe-init.elf"
    try:
        copied = copy_probe_init(probe_copy)
        if copied is None:
            print("UNAVAILABLE: mcopy or Windows WSL is required to verify the probe INIT.ELF",
                  file=sys.stderr)
            return 2
        if copied.returncode or not probe_copy.is_file():
            print("UNAVAILABLE: model disk does not contain the IPC acceptance INIT.ELF",
                  file=sys.stderr)
            return 2
        probe_hash = sha256_file(probe_copy)
        source_hash = sha256_file(ROOT / "user" / "ai_chat_probe.elf")
        if probe_hash != source_hash:
            print("UNAVAILABLE: model disk INIT.ELF is not the current chat probe",
                  file=sys.stderr)
            return 2
    finally:
        probe_copy.unlink(missing_ok=True)

    SERIAL_LOG.unlink(missing_ok=True)
    started_vm = False
    start = time.monotonic()
    try:
        launched = subprocess.run(
            [vbox, "startvm", VM_NAME, "--type", "headless"],
            cwd=ROOT, capture_output=True, text=True, check=False,
        )
        if launched.returncode:
            print("UNAVAILABLE: VirtualBox could not start the test VM\n" +
                  launched.stdout + launched.stderr)
            return 2
        started_vm = True
        print("Started VirtualBox BIOS production chat probe; waiting up to %.0fs"
              % args.timeout)
        while time.monotonic() - start < args.timeout:
            text = read_log()
            failure = next((marker for marker in FAIL_MARKERS if marker in text), None)
            if failure:
                return fail("guest reported " + failure)
            if all(marker in text for marker in PASS_MARKERS):
                elapsed = time.monotonic() - start
                print(text[text.find("[chat] CHAT >>>"):])
                print("PRODUCTION CHAT AND TERMINAL IPC ACCEPTANCE PASS "
                      "(%.1f seconds)" % elapsed)
                return 0
            time.sleep(1)
        return fail("timed out before both meaningful model replies completed")
    finally:
        if started_vm:
            subprocess.run(
                [vbox, "controlvm", VM_NAME, "poweroff"],
                cwd=ROOT, stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL, check=False,
            )


if __name__ == "__main__":
    raise SystemExit(main())
