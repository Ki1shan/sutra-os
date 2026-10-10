#!/usr/bin/env python3
"""QEMU acceptance test for the bounded Phase 3 guest inference fixture."""
import os
import subprocess
import time

LOG = "build/qwen_fixture.serial.log"
IMG = "build/qwen_fixture.img"

def main():
    try:
        os.unlink(LOG)
    except FileNotFoundError:
        pass
    q = subprocess.Popen(["qemu-system-x86_64", "-cdrom", "build/buddy-os.iso",
                          "-boot", "d", "-drive", f"file={IMG},if=ide,index=0,format=raw",
                          "-serial", f"file:{LOG}", "-accel", "tcg", "-display", "none",
                          "-no-reboot", "-no-shutdown", "-m", "256M"])
    try:
        deadline = time.time() + 30
        while time.time() < deadline:
            if os.path.exists(LOG):
                serial = open(LOG, errors="replace").read()
                if "token=1 logits=1,2" in serial and "INFERENCE PASS" in serial:
                    print("QWEN FIXTURE INFERENCE PASS")
                    return 0
            time.sleep(.1)
        data = open(LOG, errors="replace").read() if os.path.exists(LOG) else ""
        print("FAIL: guest inference marker missing\n" + data[-1500:])
        return 1
    finally:
        q.terminate()
        q.wait(timeout=5)

if __name__ == "__main__":
    raise SystemExit(main())
