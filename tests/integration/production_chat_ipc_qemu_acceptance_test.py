#!/usr/bin/env python3
"""QEMU acceptance: real model replies through the guest desktop IPC path.

This is the natural-language-shell gate for QEMU. The VirtualBox flavor is
production_chat_ipc_acceptance_test.py; this driver boots the SAME guest
chat probe (user/ai_chat_probe.elf, placed as /INIT.ELF on the model disk)
against the REAL full-resident model under QEMU, where a prompt then travels:

    free text -> IPC CH_AI_REQ -> AST REQUEST -> ai_service
              -> on-guest tokenizer -> 28-layer transformer -> sampled tokens
              -> detokenize -> streamed RESULT frames -> reassembled reply

and the guest prints CHAT-AND-TERMINAL-IPC-PASS on COM1 when both the chat
panel prompt and the terminal prompt round-tripped with the expected
semantics ("four"). Nothing is faked: whatever the model emits is the
evidence, and the probe compares it against the expected word.

Run from WSL:
    python3 tests/integration/production_chat_ipc_qemu_acceptance_test.py \
        --prepare --timeout 3600
"""

import argparse
import hashlib
import os
import re
import secrets
import shutil
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DISK = ROOT / "build" / "model-disk.img"
ISO = ROOT / "build" / "buddy-os.iso"
LOG = ROOT / "build" / "production-chat-qemu.serial.log"
PROBE = ROOT / "user" / "ai_chat_probe.elf"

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


def sha256_file(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1048576), b""):
            digest.update(block)
    return digest.hexdigest()


def searchable_log_text(text):
    # The guest's print path can insert spaces in long numbers; keep the
    # seq= markers findable regardless.
    return re.sub(r"(?<=seq=)\s+(?=\d)", "", text)


def preflight(args):
    for tool in ("qemu-system-x86_64", "mdir", "mcopy", "mformat"):
        if not shutil.which(tool):
            return "required tool missing from PATH: %s" % tool
    if not PROBE.is_file():
        return "chat probe not built: %s (run make all)" % PROBE
    for name in ("model.safetensors", "MODEL_MANIFEST.json", "config.json",
                 "tokenizer.json"):
        if not (ROOT / "ai" / "model" / name).is_file():
            return "model package missing ai/model/%s" % name
    return None


def prepare(args):
    """Build the ISO and provision the model disk with the chat probe as INIT."""
    os.environ.setdefault("SUTRA_APPROVAL_KEY_HEX", secrets.token_hex(32))
    os.environ["SUTRA_MODEL_INIT_ELF"] = "user/ai_chat_probe.elf"
    # REQUIRED: without this run_model.sh defaults the QEMU profile to
    # SUTRA_MODEL_RAM_MB=2048 and builds the CHUNKED binary (weights
    # re-streamed from disk per token, ~55+ s/token). The chat gate is only
    # meaningful against the full-resident build — same rule as the native
    # inference acceptance.
    os.environ["SUTRA_MODEL_RAM_MB"] = str(args.ram_mb)
    # Same rule as the inference acceptance: the resident-sensitive objects
    # must be rebuilt so the full-resident flag actually takes effect.
    for stale in ("user/ai_svc.elf", "user/qwen_infer.elf", "user/ai_dump.elf"):
        Path(stale).unlink(missing_ok=True)
    launcher = ROOT / "scripts" / "run_model.sh"
    result = subprocess.run(["bash", str(launcher), "qemu", "--prepare-only"],
                            cwd=ROOT)
    if result.returncode:
        return "model image preparation failed"
    if not DISK.is_file() or not ISO.is_file():
        return "preparation did not produce the ISO and model disk"
    return None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--prepare", action="store_true",
                        help="rebuild ISO/model disk with the chat probe as INIT")
    parser.add_argument("--timeout", type=float, default=3600,
                        help="maximum seconds to wait for both model replies")
    parser.add_argument("--stall-timeout", type=float, default=900,
                        help="fail when the serial log makes no progress "
                             "for this many seconds")
    parser.add_argument("--ram-mb", type=int, default=4096)
    args = parser.parse_args()
    if args.timeout <= 0 or args.stall_timeout <= 0:
        parser.error("--timeout and --stall-timeout must be positive")
    if args.ram_mb < 4096:
        parser.error("the chat/full-resident profile needs at least 4096 MiB")

    problem = preflight(args)
    if problem:
        print("UNAVAILABLE: " + problem, file=sys.stderr)
        return 2

    if args.prepare:
        print("Preparing model disk with chat probe as /INIT.ELF "
              "(this takes several minutes)...")
        problem = prepare(args)
        if problem:
            print("UNAVAILABLE: " + problem, file=sys.stderr)
            return 2
        print("Prepared %s and %s" % (DISK, ISO))
        print("ISO sha256=%s" % sha256_file(ISO))
        print("model-disk sha256=%s" % sha256_file(DISK))
    elif not DISK.is_file() or not ISO.is_file():
        print("UNAVAILABLE: run with --prepare first (no ISO/model disk)",
              file=sys.stderr)
        return 2

    log_dir = LOG.parent
    log_dir.mkdir(parents=True, exist_ok=True)
    LOG.unlink(missing_ok=True)

    command = [
        "qemu-system-x86_64", "-cdrom", str(ISO), "-boot", "d",
        "-drive", "file=%s,if=ide,index=0,format=raw" % DISK,
        "-serial", "file:%s" % LOG, "-display", "none", "-no-reboot",
        "-no-shutdown", "-m", "%dM" % args.ram_mb,
        "-chardev", "socket,id=aibr,host=127.0.0.1,port=45579,server=on,wait=off",
        "-serial", "chardev:aibr",
    ]
    print("Launching QEMU chat probe (COM1 log: %s)" % LOG)
    try:
        proc = subprocess.Popen(command, cwd=ROOT,
                                stdout=subprocess.DEVNULL,
                                stderr=subprocess.DEVNULL)
    except OSError as exc:
        print("UNAVAILABLE: QEMU launch failed: %s" % exc, file=sys.stderr)
        return 2

    start = time.monotonic()
    last_progress = start
    last_log_length = 0
    chat_at = None
    terminal_at = None
    verdict = None
    try:
        while time.monotonic() - start < args.timeout:
            time.sleep(2.0)
            try:
                text = LOG.read_text(errors="replace")
            except FileNotFoundError:
                continue
            now = time.monotonic()
            if len(text) > last_log_length:
                last_log_length = len(text)
                last_progress = now
            elif now - last_progress >= args.stall_timeout:
                verdict = ("FAIL: guest serial log made no progress for %.0f "
                           "seconds" % args.stall_timeout)
                break
            searchable = searchable_log_text(text)
            failure = next((m for m in FAIL_MARKERS if m in text), None)
            if failure:
                verdict = "FAIL: guest reported " + failure
                break
            if chat_at is None and "[chat] CHAT_PROMPT_PASS seq=201" in searchable:
                chat_at = now - start
                print("PASS: chat panel prompt replied with expected "
                      "semantics at %.0fs" % chat_at)
            if (terminal_at is None and
                    "[chat] TERMINAL_PROMPT_PASS seq=202" in searchable):
                terminal_at = now - start
                print("PASS: terminal prompt replied with expected "
                      "semantics at %.0fs" % terminal_at)
            if ("[chat] CHAT-AND-TERMINAL-IPC-PASS" in searchable and
                    chat_at is not None and terminal_at is not None):
                verdict = ("PASS: production chat IPC acceptance (QEMU) — "
                           "both prompts answered by the real 28-layer model "
                           "through the desktop IPC path")
                break
        else:
            verdict = ("FAIL: timed out after %.0fs waiting for "
                       "CHAT-AND-TERMINAL-IPC-PASS" % args.timeout)
    finally:
        # The guest boots with -no-shutdown; the probe exits but QEMU stays.
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill()

    print(verdict)
    if "FAIL" in verdict or "UNAVAILABLE" in verdict:
        print("Serial artifact: %s (sha256=%s)"
              % (LOG, sha256_file(LOG) if LOG.is_file() else "missing"))
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
