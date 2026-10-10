#!/usr/bin/env python3
"""
tests/integration/v0.8_ai_ipc_roundtrip_test.py — v0.8 desktop Pillar 3 exit criterion.

Proves, in real QEMU with real ring-3 processes in SEPARATE address spaces, the
guest-local AI transport the desktop uses to reach the AI service:

    "A ring-3 process encodes a real AST REQUEST, ships it to /AI_SVC.ELF over the
     kernel's 64-byte IPC messages (chunked + reassembled), and the service — with
     no model provisioned — receives it OVER IPC and answers HONESTLY with a
     MODEL_UNAVAILABLE RESULT, never a fabricated action or answer."

This is the model-ABSENT half of the AI story: it exercises the SAME ai_decode →
(REQUEST is never an action) → honest-offline reply path the desktop will hit
until the finalized SUTRA model is provisioned, but end to end over the real IPC
transport rather than COM2. The existing v0.8_ai_service_test.py still proves the
reused security chain over COM2; this proves the transport + honest offline.

Setup (mirrors v0.8_ipc_test.py's override pattern):
  - author a scratch FAT16 image;
  - override INIT.ELF <- user/ai_ipc_init.elf (the ring-3 driver: spawns the
    service, sends a REQUEST over CH_AI_REQ, decodes the reply over CH_AI_RES);
  - override AI_SVC.ELF <- user/ai_svc.elf (the real service, spawned so it runs
    under policy caps, NOT the driver's CAP_ALL);
  - boot the committed ISO at -m 256M (the memory that used to OOM the loader on
    the service's ~591MB .bss — demand-paged BSS is why it now loads).
  AI_KEY.BIN (the operator approval key a real deployment always ships) IS
  provisioned so the service reaches its resident main loop; NO model package is,
  so a REQUEST is answered MODEL_UNAVAILABLE — exactly what a model-absent guest
  must produce.

The serial log must tell this story IN ORDER (the ordering is the proof — a
program that did not actually transport a frame and get one back cannot fake it):
  1. driver spawns the service      -> "[lifecycle] spawn pid=N"
  2. service starts (policy caps)    -> "[ai-svc] startup"
  3. driver sends over IPC           -> "[ai-ipc-init] sent REQUEST over CH_AI_REQ"
  4. service RECEIVES over IPC        -> "[ai-svc] REQUEST prompt='...' xport=ipc"
  5. service answers honestly         -> "[ai-svc] model unavailable"
  6. driver decodes the reply back    -> "[ai-ipc-init] reply kind=5 err=2"
  7. verdict                          -> "[ai-ipc-init] AI-IPC-ROUNDTRIP OK"

and no UNHANDLED cpu exception may appear (a corrupt transport or a loader OOM on
the service's BSS would fault or fail the spawn instead).
"""

import os
import re
import subprocess
import sys
import time

ISO        = 'build/buddy-os.iso'
SERIAL_LOG = '/tmp/serial_v08_ai_ipc_rt.log'
FAT_IMG    = '/tmp/fat_v08_ai_ipc_rt.img'
DRIVER_ELF = 'user/ai_ipc_init.elf'   # -> INIT.ELF (ring-3 driver, CAP_ALL)
SVC_ELF    = 'user/ai_svc.elf'        # -> AI_SVC.ELF (spawned, policy caps)


def _rm(path):
    try:
        os.unlink(path)
    except FileNotFoundError:
        pass


def wait_for(predicate, timeout, interval=0.1):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if predicate():
            return True
        time.sleep(interval)
    return False


def serial_contains(marker):
    try:
        with open(SERIAL_LOG, 'r', errors='replace') as f:
            return marker in f.read()
    except FileNotFoundError:
        return False


def fail(msg):
    print('FAIL: ' + msg)
    return 1


def main():
    # Build everything this test overrides (and the ISO), like the service test does.
    for target in ('iso', DRIVER_ELF, SVC_ELF):
        r = subprocess.run(['make', 'CC=gcc', 'LD=gcc', target],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        if r.returncode != 0:
            return fail('make %s failed:\n%s'
                        % (target, r.stdout.decode('utf-8', 'replace')[-2000:]))
    for path in (ISO, DRIVER_ELF, SVC_ELF):
        if not os.path.exists(path):
            return fail('%s not found after build' % path)

    for p in (SERIAL_LOG, FAT_IMG):
        _rm(p)

    subprocess.run(['python3', 'tests/integration/make_fat_image.py', FAT_IMG, '16',
                    '--scratch'], check=True)
    # Ring-3 driver becomes INIT; the real service becomes AI_SVC.ELF (spawned).
    subprocess.run(['mcopy', '-i', FAT_IMG, '-o', DRIVER_ELF, '::/INIT.ELF'], check=True)
    subprocess.run(['mcopy', '-i', FAT_IMG, '-o', SVC_ELF, '::/AI_SVC.ELF'], check=True)
    # Provision AI_KEY.BIN (32 raw bytes) — the operator approval key a real
    # deployment always ships. It gates the service reaching its resident main loop
    # (it authenticates COM2 approval frames) and is INDEPENDENT of the model: with
    # it present the service stays alive boot->shutdown and can drain CH_AI_REQ. We
    # still provision NO model package, so a REQUEST is still answered MODEL_UNAVAILABLE.
    key_tmp = '/tmp/ai_key_v08_rt.bin'
    with open(key_tmp, 'wb') as f:
        f.write(bytes(range(32)))   # 32 deterministic bytes; value is irrelevant to this test
    subprocess.run(['mcopy', '-i', FAT_IMG, '-o', key_tmp, '::/AI_KEY.BIN'], check=True)

    qemu = subprocess.Popen(
        [
            'qemu-system-x86_64',
            '-cdrom', ISO,
            '-boot', 'd',
            '-drive', f'file={FAT_IMG},if=ide,index=0,format=raw',
            '-serial', f'file:{SERIAL_LOG}',
            '-accel', 'tcg', '-display', 'none',
            '-no-reboot', '-no-shutdown', '-m', '256M',
        ],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )

    try:
        reached = wait_for(lambda: serial_contains('AI-IPC-ROUNDTRIP OK')
                                    or serial_contains('AI-IPC-ROUNDTRIP FAIL'), 120)
        time.sleep(0.5)
    finally:
        qemu.terminate()
        try:
            qemu.wait(timeout=5)
        except subprocess.TimeoutExpired:
            qemu.kill()

    with open(SERIAL_LOG, 'r', errors='replace') as f:
        serial = f.read()

    if not reached:
        tail = serial[-2000:] if serial else '(serial log empty)'
        return fail('driver never printed a final AI-IPC-ROUNDTRIP verdict '
                    '(boot hang / crash / service spawn OOM). Serial tail:\n' + tail)

    ok = True

    # ---- kernel integrity: no UNHANDLED cpu exception (would mean a corrupt
    #      transport frame faulted, or the loader OOM'd on the service's BSS) ----
    if 'unhandled CPU exception' in serial:
        ok = ok and fail('kernel took an UNHANDLED CPU exception — see [FAULT] block') == 0

    # ---- the loader must NOT have OOM'd on the service's ~591MB .bss ----
    if 'OOM alloc frame' in serial or 'ELF LOAD FAIL' in serial:
        ok = ok and fail('ELF loader OOM/LOAD FAIL — demand-paged BSS regressed') == 0

    # ---- the service was really spawned as a separate process ----
    if not re.search(r'\[lifecycle\] spawn pid=\d+', serial):
        return fail('no "[lifecycle] spawn" marker — service was never spawned')
    if '[ai-svc] startup' not in serial:
        ok = ok and fail('service never announced startup') == 0

    # ---- the service received the REQUEST OVER IPC (not COM2) ----
    if 'xport=ipc' not in serial:
        return fail('service never logged an IPC-sourced REQUEST (xport=ipc) — the '
                    'chunk transport did not deliver the frame')

    # ---- it answered honestly, model-absent, with NO action ----
    if '[ai-svc] model unavailable' not in serial:
        ok = ok and fail('service did not answer MODEL_UNAVAILABLE for a model-absent '
                         'REQUEST') == 0

    # ---- ORDERING is the unfakeable core: sent < received-over-ipc < decoded-back ----
    i_sent = serial.find('[ai-ipc-init] sent REQUEST over CH_AI_REQ')
    i_recv = serial.find('xport=ipc')
    i_reply = serial.find('[ai-ipc-init] reply kind=')
    if not (i_sent >= 0 and i_recv >= 0 and i_reply >= 0):
        ok = ok and fail('missing one of sent/recv/reply markers for ordering '
                         '(sent=%d recv=%d reply=%d)' % (i_sent, i_recv, i_reply)) == 0
    elif not (i_sent < i_recv < i_reply):
        ok = ok and fail('ordering violation: expected sent < received-over-ipc < '
                         'decoded-reply, got sent=%d recv=%d reply=%d'
                         % (i_sent, i_recv, i_reply)) == 0

    # ---- the decoded reply is a RESULT (kind 5) carrying AI_E_UNSUPPORTED (2) ----
    m_reply = re.search(r'\[ai-ipc-init\] reply kind=(\d+) err=(-?\d+)', serial)
    if not m_reply:
        return fail('driver never logged a decoded reply line')
    if int(m_reply.group(1)) != 5 or int(m_reply.group(2)) != 2:
        ok = ok and fail('decoded reply wrong: kind=%s err=%s, expected kind=5 err=2'
                         % (m_reply.group(1), m_reply.group(2))) == 0

    if 'AI-IPC-ROUNDTRIP OK' not in serial:
        return fail('driver did not reach the OK verdict')

    if ok:
        print('PASS: v0.8 AI-IPC round-trip — REQUEST over IPC, honest MODEL_UNAVAILABLE back')
        return 0
    return 1


if __name__ == '__main__':
    sys.exit(main())
