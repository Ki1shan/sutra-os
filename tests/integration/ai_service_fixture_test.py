#!/usr/bin/env python3
"""QEMU proof for the AI service's explicit no-COM2 fixture mode.

This checks the userspace service path, not the standalone qwen_infer proof:
the service sees /AI.LOC, runs QWENFIX.BF1, and exits without attempting the
normal COM2 bridge. The markers intentionally say fixture inference; they do
not claim production model inference.
"""

import os
import shutil
import subprocess
import time
from pathlib import Path


LOG = "build/ai_service_fixture.serial.log"
IMG = "build/ai_service_fixture.img"
ROOT = Path(__file__).resolve().parents[2]


def main():
    qemu = shutil.which("qemu-system-x86_64")
    if qemu is None:
        print("UNAVAILABLE: qemu-system-x86_64 is not installed or not on PATH")
        return 2
    for artifact in (ROOT / "build" / "buddy-os.iso", ROOT / IMG):
        if not artifact.is_file():
            print("UNAVAILABLE: fixture artifact is missing: %s" % artifact)
            return 2
    try:
        os.unlink(LOG)
    except FileNotFoundError:
        pass

    q = subprocess.Popen([
        qemu, "-cdrom", "build/buddy-os.iso", "-boot", "d",
        "-drive", f"file={IMG},if=ide,index=0,format=raw",
        "-serial", f"file:{LOG}", "-accel", "tcg", "-display", "none",
        "-no-reboot", "-no-shutdown", "-m", "256M",
    ])
    try:
        deadline = time.time() + 30
        while time.time() < deadline:
            if os.path.exists(LOG):
                serial = open(LOG, encoding="ascii", errors="replace").read()
                if "LOCAL TEST MODE: bounded fixture inference; COM2 disabled" in serial:
                    forbidden = (
                        "HELLO sent",
                        "HELLO never reached the bridge",
                        "no host bridge attached",
                    )
                    if any(marker in serial for marker in forbidden):
                        print("FAIL: local mode attempted the normal COM2 bridge")
                        print(serial[-2000:])
                        return 1
                    if "NATIVE INFERENCE PASS" in serial or "NATIVE TOKEN" in serial:
                        print("FAIL: fixture mode emitted a production native marker")
                        print(serial[-2000:])
                        return 1
                    required = (
                        "[ai-svc] startup (/AI_SVC.ELF, capabilities from policy)",
                        "FIXTURE INFERENCE (not production model inference)",
                        "LOCAL FIXTURE INFERENCE PASS token=1 logits=1,2",
                        "[ai-svc] shutdown reason=fixture-complete status=77",
                        "[ai-init] AI-SERVICE REPORTED OK",
                        "[ai-init] AI-SERVICE SHUTDOWN observed",
                    )
                    if all(marker in serial for marker in required):
                        print("AI SERVICE LOCAL FIXTURE PASS")
                        return 0
                    if "LOCAL FIXTURE INFERENCE FAIL" in serial:
                        break
            time.sleep(0.1)
        data = open(LOG, encoding="ascii", errors="replace").read() if os.path.exists(LOG) else ""
        print("FAIL: local AI-service fixture markers missing\n" + data[-2000:])
        return 1
    finally:
        q.terminate()
        q.wait(timeout=5)


if __name__ == "__main__":
    raise SystemExit(main())
