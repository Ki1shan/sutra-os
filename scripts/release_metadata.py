#!/usr/bin/env python3
"""Write deterministic, auditable metadata for a release build."""
import hashlib
import json
import os
import pathlib
import subprocess
import sys


ROOT = pathlib.Path(__file__).resolve().parents[1]
MANIFEST = ROOT / "toolchain" / "manifest.json"


def run(*args):
    try:
        return subprocess.check_output(args, cwd=ROOT, text=True,
                                       stderr=subprocess.DEVNULL).strip()
    except (OSError, subprocess.CalledProcessError):
        return "unavailable"


def main():
    out = ROOT / "build" / "build-metadata.json"
    manifest_bytes = MANIFEST.read_bytes()
    data = {
        "schema": 1,
        "source_date_epoch": int(os.environ.get("SOURCE_DATE_EPOCH", "0")),
        "git_commit": run("git", "rev-parse", "HEAD"),
        "target_toolchain": os.environ.get("TARGET_TOOLCHAIN", "host"),
        "target_triple": os.environ.get("TARGET_TRIPLE", "x86_64-elf"),
        "manifest_sha256": hashlib.sha256(manifest_bytes).hexdigest(),
        "compiler": os.environ.get("TARGET_CC", "x86_64-elf-gcc"),
        "compiler_version": run(os.environ.get("TARGET_CC", "x86_64-elf-gcc"),
                                "--version").splitlines()[0],
    }
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps(data, sort_keys=True, indent=2) + "\n",
                   encoding="utf-8")
    print(out)


if __name__ == "__main__":
    sys.exit(main())
