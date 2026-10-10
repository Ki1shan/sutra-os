#!/usr/bin/env python3
"""Prove production-model replies render in Chat and the standard terminal."""

import argparse
import shutil
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
ISO = ROOT / "build" / "buddy-os.iso"
DISK = ROOT / "build" / "model-disk.img"
SERIAL_LOG = ROOT / "build" / "production-chat.serial.log"
CHAT_LOG = ROOT / "build" / "production-chat.log"
CHAT_SCREEN = ROOT / "build" / "production-chat.png"
TERMINAL_SCREEN = ROOT / "build" / "production-terminal.png"
QMP_PORT = 4462

CHAT_PROMPT = "what is two plus two answer with one word"
TERMINAL_PROMPT = "say four in one word"
CHAT_REQUEST = "[ai-svc] REQUEST prompt='%s' xport=ipc" % CHAT_PROMPT
TERMINAL_REQUEST = "[ai-svc] REQUEST prompt='%s' xport=ipc" % TERMINAL_PROMPT
READY = (
    "[kbd] READY",
    "[ai-svc] model package present",
    "[ai-svc] tokenizer tables loaded (/TOKENIZR.BIN)",
)

sys.path.insert(0, str(Path(__file__).resolve().parent))
from terminal_fetch_proof import (  # noqa: E402
    CHAR_QCODE,
    Qmp,
    qmp_connect,
    wait_for,
)


def serial_read():
    try:
        return SERIAL_LOG.read_text(errors="replace")
    except FileNotFoundError:
        return ""


def fail(message):
    print("FAIL: " + message)
    tail = serial_read()[-4000:]
    if tail:
        print("Guest serial diagnostics:\n" + tail)
    return 1


def inference_failed():
    text = serial_read()
    return any(marker in text for marker in (
        "[ai-svc] text inference failed:",
        "[ai-svc] final text inference failed:",
        "[ai-svc] REQUEST inference streamed, final err=",
    ))


def type_line(qmp, text):
    missing = [char for char in text if char != " " and char not in CHAR_QCODE]
    if missing:
        raise ValueError("prompt contains unmappable QMP characters: %r" % missing)
    for char in text:
        qmp.send_key("spc" if char == " " else CHAR_QCODE[char])
        time.sleep(0.1)
    qmp.send_key("ret")


def capture(qmp, path):
    try:
        qmp.command("screendump", {"filename": str(path), "format": "png"})
    except Exception as exc:
        print("WARNING: could not capture %s: %s" % (path.name, exc))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--timeout", type=float, default=3600,
                        help="maximum seconds to wait for each real model reply")
    parser.add_argument("--ram-mb", type=int, default=4096,
                        help="QEMU guest RAM in MiB (4096 selects the resident model build)")
    args = parser.parse_args()
    if args.timeout <= 0:
        parser.error("--timeout must be positive")
    if args.ram_mb < 2048:
        parser.error("--ram-mb must be at least 2048")
    for prompt in (CHAT_PROMPT, TERMINAL_PROMPT):
        missing = [char for char in prompt
                   if char != " " and char not in CHAR_QCODE]
        if missing:
            return fail("prompt contains unmappable QMP characters: %r" % missing)
    if not ISO.is_file() or not DISK.is_file():
        return fail("build the ISO and production model disk before running this proof")

    for path in (SERIAL_LOG, CHAT_SCREEN, TERMINAL_SCREEN, CHAT_LOG):
        path.unlink(missing_ok=True)

    qemu = subprocess.Popen(
        [
            "qemu-system-x86_64",
            "-cdrom", str(ISO), "-boot", "d",
            "-drive", "file=%s,if=ide,index=0,format=raw" % DISK,
            "-serial", "file:%s" % SERIAL_LOG,
            "-qmp", "tcp:127.0.0.1:%d,server,nowait" % QMP_PORT,
            "-accel", "tcg", "-display", "none",
            "-no-reboot", "-no-shutdown", "-m", "%dM" % args.ram_mb,
        ],
        cwd=ROOT,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )

    try:
        if not wait_for(lambda: all(marker in serial_read() for marker in READY),
                        180):
            return fail("production model/tokenizer did not become ready:\n" +
                        serial_read()[-2000:])
        sock = qmp_connect(QMP_PORT)
        if sock is None:
            return fail("could not connect to QEMU QMP")
        qmp = Qmp(sock)
        qmp.handshake()

        qmp.click(20, 15)
        time.sleep(0.3)
        qmp.click(178, 117)
        time.sleep(0.5)
        qmp.click(700, 250)
        time.sleep(0.3)
        chat_rendered_before = serial_read().count(
            "[desktop-chat] response frame rendered")
        type_line(qmp, CHAT_PROMPT)
        print("[harness] submitted a real-model prompt through Chat")
        if not wait_for(lambda: CHAT_REQUEST in serial_read(), 30):
            sock.close()
            return fail("Chat prompt did not reach the resident service over IPC")
        if not wait_for(
                lambda: (serial_read().count(
                    "[desktop-chat] response frame rendered") >
                    chat_rendered_before or inference_failed()),
                args.timeout):
            sock.close()
            return fail("Chat did not render a non-empty production-model reply")
        if inference_failed():
            capture(qmp, CHAT_SCREEN)
            sock.close()
            return fail("Chat model inference returned an explicit error")
        capture(qmp, CHAT_SCREEN)
        print("[harness] Chat rendered a non-empty production-model reply")

        qmp.click(20, 15)
        time.sleep(0.3)
        qmp.click(72, 205)
        time.sleep(0.5)
        qmp.click(300, 250)
        time.sleep(0.3)
        terminal_rendered_before = serial_read().count(
            "[desktop-term] response frame rendered")
        type_line(qmp, TERMINAL_PROMPT)
        print("[harness] submitted a real-model prompt through the standard terminal")
        if not wait_for(lambda: TERMINAL_REQUEST in serial_read(), 30):
            sock.close()
            return fail("terminal prompt did not reach the resident service over IPC")
        if not wait_for(
                lambda: (serial_read().count(
                    "[desktop-term] response frame rendered") >
                    terminal_rendered_before or inference_failed()),
                args.timeout):
            sock.close()
            return fail("terminal did not render a non-empty production-model reply")
        if inference_failed():
            capture(qmp, TERMINAL_SCREEN)
            sock.close()
            return fail("terminal model inference returned an explicit error")
        capture(qmp, TERMINAL_SCREEN)
        sock.close()
        print("[harness] terminal rendered a non-empty production-model reply")
    finally:
        qemu.terminate()
        try:
            qemu.wait(timeout=5)
        except subprocess.TimeoutExpired:
            qemu.kill()
            qemu.wait()

    mcopy = shutil.which("mcopy")
    if mcopy:
        result = subprocess.run(
            [mcopy, "-i", str(DISK), "::/CHAT.LOG", str(CHAT_LOG)],
            cwd=ROOT, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            check=False,
        )
        if result.returncode == 0:
            transcript = CHAT_LOG.read_text(errors="replace")
            print("Persisted Chat transcript tail:")
            print(transcript[-1200:])
        else:
            print("WARNING: Chat transcript could not be extracted from the model disk")
    else:
        print("WARNING: mcopy unavailable; Chat transcript was not extracted")

    print("PASS: production model replies reached and rendered in both desktop terminals")
    print("Screenshots: %s, %s" % (CHAT_SCREEN, TERMINAL_SCREEN))
    return 0

if __name__ == "__main__":
    raise SystemExit(main())
