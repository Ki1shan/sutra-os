#!/usr/bin/env python3
"""Check pinned VM tools and, for release, the exact cross compiler."""
import argparse
import json
import pathlib
import shutil
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1]
MANIFEST = ROOT / "toolchain" / "manifest.json"


def first_line(command):
    try:
        result = subprocess.run(command, check=True, capture_output=True, text=True)
    except (OSError, subprocess.CalledProcessError, RuntimeError) as exc:
        raise RuntimeError(f"{command[0]} unavailable: {exc}") from exc
    output = (result.stdout or result.stderr).splitlines()
    if not output:
        raise RuntimeError(f"{command[0]} returned no version output")
    return output[0].strip()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--release", action="store_true",
                        help="also require the exact x86_64-elf cross toolchain")
    parser.add_argument("--target", choices=("qemu", "virtualbox"),
                        help="also check the launcher for this VM target")
    args = parser.parse_args()
    with MANIFEST.open(encoding="utf-8") as stream:
        manifest = json.load(stream)
    expected_vm = manifest["vm_tools"]
    commands = {
        "gcc": ["gcc", "--version"],
        "nasm": ["nasm", "--version"],
        "qemu-system-x86_64": ["qemu-system-x86_64", "--version"],
        "mformat": ["mformat", "--version"],
        # On Windows the supported interpreter is commonly exposed as `python`
        # rather than `python3`; this checker is itself already running under
        # the interpreter we should report.
        "python3": [sys.executable, "--version"],
        "mcopy": ["mcopy", "--version"],
        "mdir": ["mdir", "--version"],
    }
    if args.target == "virtualbox":
        vbox = "VBoxManage.exe" if shutil.which("VBoxManage.exe") else "VBoxManage"
        commands["VBoxManage"] = [vbox, "--version"]
    failures = []
    for name, command in commands.items():
        try:
            actual = first_line(command)
        except RuntimeError as exc:
            failures.append(str(exc))
            continue
        expected = expected_vm.get(name)
        if expected is None:
            print(f"INFO: {name} {actual} (unversioned in manifest)")
            continue
        if actual != expected:
            failures.append(f"{name}: expected {expected!r}, got {actual!r}")
        else:
            print(f"PASS: {name} {actual}")
    if args.release:
        target = manifest["target"]
        for name in ("gcc", "ld", "objcopy"):
            command = target[name]
            try:
                actual = first_line([command, "--version"])
                machine = target["triple"]
                if name == "gcc":
                    machine = subprocess.run([command, "-dumpmachine"],
                                             check=True, capture_output=True,
                                             text=True).stdout.strip()
            except (OSError, subprocess.CalledProcessError, RuntimeError) as exc:
                failures.append(f"{command} unavailable: {exc}")
                continue
            if machine != target["triple"]:
                failures.append(f"{command}: expected target {target['triple']!r}, "
                                f"got {machine!r}")
            if name == "gcc":
                pinned = manifest["cross_versions"]["gcc"]
            elif name == "objcopy":
                pinned = manifest["cross_versions"]["binutils"]
            else:
                pinned = None
            if pinned is not None and pinned not in actual:
                failures.append(f"{command}: expected pinned version {pinned!r}, "
                                f"got {actual!r}")
            else:
                print(f"PASS: {command} {actual}")
        if not failures:
            print(f"TARGET {target['triple']} CROSS TOOLCHAIN: PASS")
    if failures:
        for failure in failures:
            print(f"FAIL: {failure}")
        return 1
    print("VM RELEASE TOOLCHAIN: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())