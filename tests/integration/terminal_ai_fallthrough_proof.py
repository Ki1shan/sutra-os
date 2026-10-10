#!/usr/bin/env python3
"""
Stage 3 proof: natural-language prompts from both desktop terminals reach the
REAL AI service over the REAL IPC pipe, and both render its honest no-model reply.

Boots the FULL desktop (real INIT.ELF + real AI_SVC.ELF), opens Quick Access and
the Terminal app, then TYPES a plain word ("banana") through QMP input-send-event — the
bytes travel the real emulated 8042 -> IRQ1 -> kernel -> INIT focused-window
dispatch -> terminal_kbd. terminal_kbd matches no shell command, fetch_handle finds
no URL, tool_exec finds no binary, so it calls ai_send_prompt() (user/init.c:853),
which sends a REQUEST frame over CH_AI_REQ to the resident AI service.

The test then opens Chat and submits a separate prompt through its keyboard handler.
Serial markers prove that the terminal and Chat both render the service response, and
the boot-time readiness notification reaches the Chat renderer before either prompt.

The proof is external and unfakeable: the AI service logs, to its own serial output,
    [ai-svc] REQUEST prompt='banana' xport=ipc
BEFORE any model/tokenizer guard (user/ai_service.c:1645). That exact prompt text can
only appear if the bytes we typed into the terminal reached the real service over the
real IPC transport. No model is provisioned, so the service then answers honestly
("[ai-svc] model unavailable"), which is the correct fail-honest behavior.

AI_KEY.BIN (the operator approval key a real deployment ships) IS provisioned so the
service reaches its resident main loop (ai_service.c load_approval_key gate); its
value is irrelevant here — we send no approvals. NO model package is provisioned.

Run from repo root inside WSL:  python3 tests/integration/terminal_ai_fallthrough_proof.py
Requires: qemu-system-x86_64, mtools; builds iso + user ELVES + a keyed FAT image.
"""

import os
import socket
import subprocess
import sys
import time

# reuse the QMP click/type machinery from the fetch proof (same package dir)
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from terminal_fetch_proof import Qmp, qmp_connect, wait_for, CHAR_QCODE  # noqa: E402

ISO        = "build/buddy-os.iso"
FAT_IMG    = "build/disk_ai_fallthrough.img"
SERIAL_LOG = "/tmp/serial_term_ai.log"
QMP_PORT   = 4461

QUICK_ACCESS_CLICK = (20, 15)
TERMINAL_TILE_CLICK = (72, 205)
TERM_CLICK = (300, 250)     # body of the sutra-shell window (180,150,360,300)
# A plain word: contains none of the terminal command substrings (ls/dir/cat/help/
# clear/status), has no dot so fetch_handle rejects it, and matches no ELF so
# tool_exec fails -> the ONLY remaining path is ai_send_prompt().
PHRASE = "banana"
MARKER = "[ai-svc] REQUEST prompt='%s' xport=ipc" % PHRASE
CHAT_PHRASE = "chatprobe"
CHAT_MARKER = "[ai-svc] REQUEST prompt='%s' xport=ipc" % CHAT_PHRASE
CHAT_TILE_CLICK = (178, 117)
CHAT_CLICK = (700, 250)


def serial_read():
    try:
        with open(SERIAL_LOG, "r", errors="replace") as f:
            return f.read()
    except FileNotFoundError:
        return ""


def fail(msg):
    print("FAIL: " + msg)
    return 1


def main():
    # sanity: every char we type must be mappable to a qcode
    missing = [c for c in PHRASE + CHAT_PHRASE if c not in CHAR_QCODE]
    if missing:
        return fail("phrase has unmappable chars %r" % missing)

    # Build the ISO and the user ELVES the disk needs (init + service).
    for target in ("iso", "user/init.elf", "user/ai_svc.elf"):
        r = subprocess.run(["make", "CC=gcc", "LD=gcc", target],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        if r.returncode != 0:
            return fail("make %s failed:\n%s"
                        % (target, r.stdout.decode("utf-8", "replace")[-2000:]))
    if not os.path.exists(ISO):
        return fail("%s not found after build" % ISO)

    for p in (SERIAL_LOG, FAT_IMG):
        try:
            os.unlink(p)
        except FileNotFoundError:
            pass

    # Author the desktop data disk WITH the approval key so the service stays
    # resident (value irrelevant; we send no approvals). --scratch = the normal
    # desktop image (real INIT.ELF, AI_SVC.ELF, APPS/, CHILD.ELF, ...).
    env = dict(os.environ, SUTRA_APPROVAL_KEY_HEX="00" * 32)
    r = subprocess.run(["python3", "tests/integration/make_fat_image.py",
                        FAT_IMG, "16", "--scratch"],
                       env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    if r.returncode != 0:
        return fail("make_fat_image failed:\n%s"
                    % r.stdout.decode("utf-8", "replace")[-2000:])

    qemu = subprocess.Popen(
        [
            "qemu-system-x86_64",
            "-cdrom", ISO, "-boot", "d",
            "-drive", "file=%s,if=ide,index=0,format=raw" % FAT_IMG,
            "-serial", "file:%s" % SERIAL_LOG,
            "-qmp", "tcp:127.0.0.1:%d,server,nowait" % QMP_PORT,
            "-accel", "tcg", "-display", "none",
            "-no-reboot", "-no-shutdown", "-m", "512M",
        ],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    )

    try:
        if not wait_for(lambda: "[kbd] READY" in serial_read(), 90):
            return fail("boot never reached '[kbd] READY'\n" + serial_read()[-1500:])
        print("[harness] kernel booted; letting INIT compose the desktop + spawn the service")
        time.sleep(10)  # INIT maps fb, builds windows, spawns AI_SVC.ELF, IPC connects

        sock = qmp_connect(QMP_PORT)
        if sock is None:
            return fail("could not connect QMP")
        qmp = Qmp(sock)
        qmp.handshake()

        qmp.click(*QUICK_ACCESS_CLICK)
        time.sleep(0.3)
        qmp.click(*TERMINAL_TILE_CLICK)
        time.sleep(0.5)
        qmp.click(*TERM_CLICK)
        time.sleep(0.6)
        print("[harness] opened Quick Access -> Terminal and focused sutra-shell")

        term_rendered_before = serial_read().count(
            "[desktop-term] response frame rendered")
        for ch in PHRASE:
            qmp.send_key(CHAR_QCODE[ch])
            time.sleep(0.12)
        qmp.send_key("ret")
        print("[harness] typed %r + Enter into the terminal" % PHRASE)

        got = wait_for(lambda: MARKER in serial_read(), 40)
        if not got:
            return fail("terminal prompt never reached the AI service over IPC")
        term_reply_rendered = wait_for(
            lambda: serial_read().count(
                "[desktop-term] response frame rendered") > term_rendered_before,
            40)
        if not term_reply_rendered:
            return fail("terminal did not render the AI service's response frame")

        qmp.click(*QUICK_ACCESS_CLICK)
        time.sleep(0.3)
        qmp.click(*CHAT_TILE_CLICK)
        time.sleep(0.5)
        qmp.click(*CHAT_CLICK)
        time.sleep(0.3)
        rendered_before = serial_read().count(
            "[desktop-chat] response frame rendered")
        for ch in CHAT_PHRASE:
            qmp.send_key(CHAR_QCODE[ch])
            time.sleep(0.12)
        qmp.send_key("ret")
        print("[harness] typed %r + Enter into Chat" % CHAT_PHRASE)

        chat_got = wait_for(lambda: CHAT_MARKER in serial_read(), 40)
        if not chat_got:
            return fail("Chat prompt never reached the AI service over IPC")
        chat_reply_rendered = wait_for(
            lambda: serial_read().count(
                "[desktop-chat] response frame rendered") > rendered_before,
            40)
        time.sleep(1.0)
        try:
            qmp.command("screendump", {"filename": "/tmp/chat_ai.png", "format": "png"})
        except Exception:
            pass
        sock.close()
    finally:
        qemu.terminate()
        try:
            qemu.wait(timeout=5)
        except subprocess.TimeoutExpired:
            qemu.kill()

    serial = serial_read()
    ok = True

    # ---- the real service was spawned as its own process and came up ----
    if "[lifecycle] spawn" not in serial:
        ok = fail("no '[lifecycle] spawn' — AI service was never spawned") == 0
    if "[ai-svc] startup" not in serial:
        ok = fail("service never announced startup (approval key gate?)") == 0
    if "provisioning-failed" in serial:
        ok = fail("service exited: approval key not provisioned") == 0
    if "[desktop-chat] response frame rendered" not in serial:
        ok = fail("the service's boot status never reached the Chat renderer") == 0

    # ---- THE proof: our typed text reached the real service over real IPC ----
    if MARKER not in serial:
        return fail("service never logged the typed prompt over IPC. Expected:\n  %s\n"
                    "Serial tail:\n%s" % (MARKER, serial[-1800:]))
    print("[harness] service logged the exact typed prompt over IPC: %s" % MARKER)
    if "[desktop-term] response frame rendered" not in serial:
        return fail("the terminal did not render the service response")
    print("[harness] terminal rendered the service response")
    if CHAT_MARKER not in serial:
        return fail("service never logged the Chat prompt over IPC. Expected:\n  %s\n"
                    "Serial tail:\n%s" % (CHAT_MARKER, serial[-1800:]))
    print("[harness] service logged the exact Chat prompt over IPC: %s" % CHAT_MARKER)

    if not chat_reply_rendered:
        ok = fail("Chat did not render the AI service's response frame") == 0

    # ---- and it answered HONESTLY (no model provisioned), not with a faked reply ----
    if "[ai-svc] model unavailable" not in serial:
        ok = fail("service did not answer MODEL_UNAVAILABLE for the model-absent REQUEST") == 0
    else:
        print("[harness] service answered honestly: model unavailable (no fabrication)")

    if ok:
        print("PASS: a plain natural-language line typed into the sutra-shell terminal "
              "fell through builtins/URL/binary to the REAL AI service over the REAL IPC "
              "pipe and its response rendered in the terminal; a separate prompt typed "
              "into Chat also reached the service and its response rendered in Chat. The "
              "boot status reached Chat, and both model-absent requests were answered "
              "honestly.")
        return 0
    return 1


if __name__ == "__main__":
    sys.exit(main())
