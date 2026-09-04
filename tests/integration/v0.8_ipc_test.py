#!/usr/bin/env python3
"""
tests/integration/v0.8_ipc_test.py — Phase 3 (Scheduler/IPC) QEMU exit criterion.

Proves, in real QEMU with real ring-3 processes in SEPARATE address spaces:

    "A real ring-3 process blocks on IPC and later resumes correctly after
     another process delivers the message, with no stale/corrupted execution
     context and no kernel corruption."

Setup (mirrors v0.8_lifecycle_test.py's override pattern):
  - author a scratch FAT16 image, then override INIT.ELF <- user/ipc_init.elf
    (the ring-3 SENDER) and CHILD.ELF <- user/ipc_recv.elf (the ring-3 RECEIVER);
  - boot the committed ISO against it under `-accel tcg -display none`.

Runtime story the serial log must tell, IN ORDER (this ordering is the proof —
none of it is fakeable by a program that did not actually block and resume):

  1. INIT spawns the receiver           -> "[lifecycle] spawn pid=N ..."
  2. receiver runs, calls ipc_recv      -> "[ipc-recv] ring3 receiver up ..."
  3. receiver BLOCKS on the empty chan  -> "[lifecycle] ipc-recv-block pid=N ch=0"
  4. only THEN does INIT send            -> "[ipc-init] delivering message on channel 0"
  5. receiver is RESUMED by the delivery-> "[lifecycle] ipc-recv-wake pid=N ch=0"
  6. resumed context is intact           -> "[ipc-recv] MATCH: message intact ..."
  7. receiver exits 77, INIT reaps it    -> "[lifecycle] reap pid=N ..."/"status=77"
  8. end-to-end verdict from INIT        -> "[ipc-init] IPC-BLOCK-RESUME OK"

The block marker MUST precede the send (else the receiver never actually blocked
-- it would have found the message already queued), the wake MUST follow the
send, and no UNHANDLED cpu exception may appear (a corrupted resume context would
fault into idt.c's "[FAULT] ===== unhandled CPU exception ====="). The same
spawn/reap PMM free-page counts also re-confirm the reaped receiver leaked zero
physical pages.
"""

import os
import re
import subprocess
import sys
import time

ISO        = 'build/buddy-os.iso'
SERIAL_LOG = '/tmp/serial_v08_ipc.log'
FAT_IMG    = '/tmp/fat_v08_ipc.img'
SENDER_ELF   = 'user/ipc_init.elf'   # -> INIT.ELF
RECEIVER_ELF = 'user/ipc_recv.elf'   # -> CHILD.ELF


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


def idx(hay, needle):
    """First byte offset of needle in hay, or -1 if absent."""
    return hay.find(needle)


def main():
    if not os.path.exists(ISO):
        return fail('ISO not found (%s) — build it first: make iso' % ISO)
    for elf in (SENDER_ELF, RECEIVER_ELF):
        if not os.path.exists(elf):
            return fail('%s not found — build it first: make %s' % (elf, elf))

    for p in (SERIAL_LOG, FAT_IMG):
        _rm(p)

    subprocess.run(['python3', 'tests/integration/make_fat_image.py', FAT_IMG, '16', '--scratch'],
                   check=True)

    # OVERRIDE the payloads: the ring-3 sender becomes INIT, the receiver CHILD.
    subprocess.run(['mcopy', '-i', FAT_IMG, '-o', SENDER_ELF,   '::/INIT.ELF'],  check=True)
    subprocess.run(['mcopy', '-i', FAT_IMG, '-o', RECEIVER_ELF, '::/CHILD.ELF'], check=True)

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
        # INIT prints exactly one of these as its very last line.
        reached = wait_for(lambda: serial_contains('IPC-BLOCK-RESUME OK')
                                    or serial_contains('IPC-BLOCK-RESUME FAIL'), 90)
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
        tail = serial[-1500:] if serial else '(serial log empty)'
        return fail('INIT never printed a final IPC-BLOCK-RESUME verdict '
                    '(boot hang / crash before completion). Serial tail:\n' + tail)

    ok = True

    # ---- kernel integrity: no UNHANDLED cpu exception anywhere in the run ----
    if 'unhandled CPU exception' in serial:
        ok = fail('kernel took an UNHANDLED CPU exception (context corruption / '
                  'kernel corruption) — see [FAULT] block in serial') == 0

    # ---- the receiver was really spawned as a separate process ----
    m_spawn = re.search(r'\[lifecycle\] spawn pid=(\d+) free_before=(\d+)', serial)
    if not m_spawn:
        return fail('no "[lifecycle] spawn" marker — receiver was never spawned')
    rpid = int(m_spawn.group(1))
    spawn_free = int(m_spawn.group(2))

    if '[ipc-recv] ring3 receiver up' not in serial:
        ok = fail('receiver never announced it started') == 0

    # ---- THE block marker: a ring-3 process genuinely blocked on IPC ----
    m_block = re.search(r'\[lifecycle\] ipc-recv-block pid=(\d+) ch=(\d+)', serial)
    if not m_block:
        return fail('no "ipc-recv-block" marker — the receiver never actually '
                    'blocked on ipc_recv (exit criterion NOT exercised)')
    if int(m_block.group(1)) != rpid or int(m_block.group(2)) != 0:
        ok = fail('block marker pid/ch mismatch: got pid=%s ch=%s, expected pid=%d ch=0'
                  % (m_block.group(1), m_block.group(2), rpid)) == 0

    # ---- THE wake marker: it later resumed after delivery ----
    m_wake = re.search(r'\[lifecycle\] ipc-recv-wake pid=(\d+) ch=(\d+)', serial)
    if not m_wake:
        return fail('no "ipc-recv-wake" marker — the blocked receiver never resumed')
    if int(m_wake.group(1)) != rpid or int(m_wake.group(2)) != 0:
        ok = fail('wake marker pid/ch mismatch: got pid=%s ch=%s, expected pid=%d ch=0'
                  % (m_wake.group(1), m_wake.group(2), rpid)) == 0

    # ---- ORDERING is the unfakeable core: block < send < wake < verified ----
    i_block = idx(serial, 'ipc-recv-block')
    i_send  = idx(serial, '[ipc-init] delivering message on channel 0')
    i_wake  = idx(serial, 'ipc-recv-wake')
    i_match = idx(serial, '[ipc-recv] MATCH: message intact')

    if not (i_block >= 0 and i_send >= 0 and i_wake >= 0 and i_match >= 0):
        ok = fail('missing one of block/send/wake/match markers for ordering check '
                  '(block=%d send=%d wake=%d match=%d)' % (i_block, i_send, i_wake, i_match)) == 0
    else:
        if not (i_block < i_send):
            ok = fail('ordering violation: receiver did NOT block before the sender '
                      'sent (block@%d, send@%d) — the block was not genuinely exercised'
                      % (i_block, i_send)) == 0
        if not (i_send < i_wake):
            ok = fail('ordering violation: wake did not follow the send '
                      '(send@%d, wake@%d)' % (i_send, i_wake)) == 0
        if not (i_wake < i_match):
            ok = fail('ordering violation: message verified before the wake '
                      '(wake@%d, match@%d)' % (i_wake, i_match)) == 0

    # ---- payload integrity across the block/resume ----
    if '[ipc-recv] MATCH: message intact after block/resume' not in serial:
        ok = fail('receiver did not report MATCH — message corrupted or wrong length') == 0
    if 'MISMATCH' in serial:
        ok = fail('receiver reported MISMATCH — corrupted/stale resumed context') == 0
    if '[ipc-init] ipc_send returned 14' not in serial:
        ok = fail('sender did not report ipc_send == 14 bytes') == 0

    # ---- the receiver exited with its distinctive verified code and was reaped ----
    if ('[ipc-init] receiver reaped pid=%d status=77' % rpid) not in serial:
        ok = fail('sender did not reap the receiver with the expected verified '
                  'status 77 (pid=%d)' % rpid) == 0

    m_reap = re.search(r'\[lifecycle\] reap pid=(\d+) free_after=(\d+)', serial)
    if not m_reap:
        ok = fail('no "[lifecycle] reap" marker — the receiver was never reaped') == 0
    else:
        if int(m_reap.group(1)) != rpid:
            ok = fail('reap pid %s != spawned receiver pid %d' % (m_reap.group(1), rpid)) == 0
        reap_free = int(m_reap.group(2))
        # Zero-leak: reaping the receiver returns PMM to exactly the pre-spawn baseline.
        if reap_free != spawn_free:
            ok = fail('PMM free pages drifted across the receiver lifecycle: '
                      'free_before=%d free_after=%d (physical-page leak)'
                      % (spawn_free, reap_free)) == 0

    # ---- the end-to-end verdict from INIT ----
    if '[ipc-init] IPC-BLOCK-RESUME OK' not in serial:
        ok = fail('sender did not print the final IPC-BLOCK-RESUME OK verdict') == 0
    if '[ipc-init] IPC-BLOCK-RESUME FAIL' in serial:
        ok = fail('sender printed IPC-BLOCK-RESUME FAIL') == 0

    if ok:
        print('  receiver pid=%d: blocked on ipc_recv (empty), scheduled away, '
              'resumed after cross-process delivery, verified 14-byte payload '
              'intact, exited 77, reaped with zero page leak (free=%d).'
              % (rpid, spawn_free))
        print('PASS: Phase 3 IPC block/resume exit criterion verified end-to-end in QEMU')
        return 0
    return 1


if __name__ == '__main__':
    sys.exit(main())
