#!/usr/bin/env python3
"""
tests/integration/v0.8_cap_test.py — Phase 5 (capability/policy/audit) QEMU exit criterion.

Proves, in real QEMU with real ring-3 processes, that the kernel capability layer
is REAL, NON-BYPASSABLE, and AUDITED — not a userspace-library courtesy check:

    "A ring-3 process may perform a syscall ONLY if it holds the required
     capability. The check happens at the kernel syscall chokepoint (which a raw
     `int 0x80` cannot bypass), a denied syscall returns -EPERM, and every denial
     is recorded in an always-on [audit] log. A capability the process DOES hold
     still works."

Setup mirrors v0.8_ipc_test.py's override pattern:
  - author a scratch FAT16 image, then override INIT.ELF <- user/cap_init.elf
    (spawned by the kernel with CAP_ALL) and CHILD.ELF <- user/cap_child.elf
    (a BASELINE process: policy_caps_for_path & parent -> CONSOLE|IPC|OBS|FS_READ);
  - boot the committed ISO headless.

Runtime story the serial log must tell:
  1. INIT (CAP_ALL) spawns the baseline child      -> "[lifecycle] spawn pid=N ..."
  2. child's HELD capability works (CAP_CONSOLE)    -> "[cap-child] up (baseline caps) ..."
  3. child's MISSING capability is DENIED (CAP_FB)  -> kernel "[audit] deny pid=N sys=4 ..."
                                                       + "[cap-child] sys_mmap_fb was DENIED ..."
  4. child encodes the verdict and exits 88, reaped -> "status=88", zero page leak
  5. INIT's end-to-end verdict                      -> "[cap-init] CAP-ENFORCE OK"

The [audit] deny record naming the child's pid and syscall 4 (SYS_MMAP_FB) is the
unfakeable proof the KERNEL made the decision; a wrongly-ALLOWED mmap would print
the "BUG: ... was ALLOWED" line and no audit record, failing the test.
"""

import os
import re
import subprocess
import sys
import time

ISO        = 'build/buddy-os.iso'
SERIAL_LOG = '/tmp/serial_v08_cap.log'
FAT_IMG    = '/tmp/fat_v08_cap.img'
INIT_ELF   = 'user/cap_init.elf'    # -> INIT.ELF  (CAP_ALL, kernel-granted)
CHILD_ELF  = 'user/cap_child.elf'   # -> CHILD.ELF (baseline caps via policy)

SYS_MMAP_FB = 4                     # the syscall the baseline child is denied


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
    return hay.find(needle)


def main():
    if not os.path.exists(ISO):
        return fail('ISO not found (%s) — build it first: make iso' % ISO)
    for elf in (INIT_ELF, CHILD_ELF):
        if not os.path.exists(elf):
            return fail('%s not found — build it first: make %s' % (elf, elf))

    for p in (SERIAL_LOG, FAT_IMG):
        _rm(p)

    subprocess.run(['python3', 'tests/integration/make_fat_image.py', FAT_IMG, '16', '--scratch'],
                   check=True)
    subprocess.run(['mcopy', '-i', FAT_IMG, '-o', INIT_ELF,  '::/INIT.ELF'],  check=True)
    subprocess.run(['mcopy', '-i', FAT_IMG, '-o', CHILD_ELF, '::/CHILD.ELF'], check=True)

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
        reached = wait_for(lambda: serial_contains('CAP-ENFORCE OK')
                                    or serial_contains('CAP-ENFORCE FAIL'), 90)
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
        return fail('INIT never printed a final CAP-ENFORCE verdict '
                    '(boot hang / crash before completion). Serial tail:\n' + tail)

    ok = True

    # ---- kernel integrity: no UNHANDLED cpu exception anywhere in the run ----
    if 'unhandled CPU exception' in serial:
        ok = fail('kernel took an UNHANDLED CPU exception — see [FAULT] block in serial') == 0

    # ---- the baseline child was really spawned as a separate process ----
    m_spawn = re.search(r'\[lifecycle\] spawn pid=(\d+) free_before=(\d+)', serial)
    if not m_spawn:
        return fail('no "[lifecycle] spawn" marker — child was never spawned')
    cpid = int(m_spawn.group(1))
    spawn_free = int(m_spawn.group(2))

    # ---- HELD capability worked: the child's console write appeared ----
    if '[cap-child] up (baseline caps)' not in serial:
        ok = fail('child never produced its console output — a HELD capability '
                  '(CAP_CONSOLE) was wrongly denied') == 0

    # ---- THE audit record: the KERNEL denied the missing-capability syscall ----
    # Format (syscall.c): "[audit] deny pid=<d> sys=<d> need=0x.. have=0x..".
    m_audit = re.search(r'\[audit\] deny pid=(\d+) sys=(\d+) need=(0x[0-9a-fA-F]+) have=(0x[0-9a-fA-F]+)', serial)
    if not m_audit:
        return fail('no "[audit] deny" record — the kernel did not audit the denial '
                    '(capability enforcement/audit not exercised)')
    if int(m_audit.group(1)) != cpid:
        ok = fail('audit deny names pid=%s, expected the child pid=%d'
                  % (m_audit.group(1), cpid)) == 0
    if int(m_audit.group(2)) != SYS_MMAP_FB:
        ok = fail('audit deny names sys=%s, expected sys=%d (SYS_MMAP_FB)'
                  % (m_audit.group(2), SYS_MMAP_FB)) == 0
    # need must be non-zero (a real required capability) and the child must NOT have held it.
    need = int(m_audit.group(3), 16)
    have = int(m_audit.group(4), 16)
    if need == 0:
        ok = fail('audit deny recorded need=0 (a syscall requiring nothing cannot be denied)') == 0
    if (have & need) == need:
        ok = fail('audit deny is inconsistent: have=0x%x already satisfies need=0x%x '
                  '(the syscall should not have been denied)' % (have, need)) == 0

    # ---- the child OBSERVED the -EPERM and did NOT get the framebuffer ----
    if '[cap-child] sys_mmap_fb was DENIED' not in serial:
        ok = fail('child did not observe the denial return value') == 0
    if 'was ALLOWED without CAP_FB' in serial:
        ok = fail('child reported sys_mmap_fb was ALLOWED — enforcement FAILED '
                  '(a capability-less process mapped the framebuffer)') == 0

    # ---- ordering: the child must announce (write) BEFORE the denial is audited ----
    i_up    = idx(serial, '[cap-child] up (baseline caps)')
    i_audit = idx(serial, '[audit] deny pid=%d sys=%d' % (cpid, SYS_MMAP_FB))
    if i_up >= 0 and i_audit >= 0 and not (i_up < i_audit):
        ok = fail('ordering violation: audit deny (@%d) precedes the child startup '
                  'write (@%d)' % (i_audit, i_up)) == 0

    # ---- the child exited with its verdict code and was reaped with zero leak ----
    if ('[cap-init] child reaped pid=%d status=88' % cpid) not in serial:
        ok = fail('INIT did not reap the child with the expected verdict status 88 '
                  '(pid=%d) — the child did not confirm held-OK + missing-denied' % cpid) == 0

    m_reap = re.search(r'\[lifecycle\] reap pid=(\d+) free_after=(\d+)', serial)
    if not m_reap:
        ok = fail('no "[lifecycle] reap" marker — the child was never reaped') == 0
    elif int(m_reap.group(1)) != cpid:
        ok = fail('reap pid %s != spawned child pid %d' % (m_reap.group(1), cpid)) == 0
    elif int(m_reap.group(2)) != spawn_free:
        ok = fail('PMM free pages drifted across the child lifecycle: '
                  'free_before=%d free_after=%d (physical-page leak)'
                  % (spawn_free, int(m_reap.group(2)))) == 0

    # ---- end-to-end verdict from INIT ----
    if '[cap-init] CAP-ENFORCE OK' not in serial:
        ok = fail('INIT did not print the final CAP-ENFORCE OK verdict') == 0
    if '[cap-init] CAP-ENFORCE FAIL' in serial:
        ok = fail('INIT printed CAP-ENFORCE FAIL') == 0

    if ok:
        print('  child pid=%d (baseline caps): held CAP_CONSOLE write succeeded; '
              'sys_mmap_fb DENIED -EPERM (lacked CAP_FB); kernel audited '
              '"[audit] deny pid=%d sys=%d need=0x%x have=0x%x"; exited 88, reaped '
              'with zero page leak (free=%d).'
              % (cpid, cpid, SYS_MMAP_FB, need, have, spawn_free))
        print('  INIT (CAP_ALL) spawned and reaped it via its own held CAP_PROC — '
              'the check is per-process authority, not a blanket block.')
        print('PASS: Phase 5 capability enforcement + audit verified end-to-end in QEMU')
        return 0
    return 1


if __name__ == '__main__':
    sys.exit(main())
