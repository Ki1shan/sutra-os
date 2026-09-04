#!/usr/bin/env python3
"""
tests/integration/v0.8_observe_test.py — Phase 6 (Observation / Vision / Context) QEMU exit criterion.

Proves, in real QEMU with a real ring-3 process, that the SUTRA Observation +
Vision + Context stack runs against the REAL framebuffer and REAL kernel events
— not a synthetic fake_fb and not mocked context strings:

    "SUTRA Vision, given the REAL framebuffer the kernel reports (sys_get_fb_info)
     and maps (sys_mmap_fb), detects a change the observer actually draws into that
     framebuffer, with the bounding box matching exactly; the Context engine, fed
     the REAL observation ring, reports real counts and an activity string DERIVED
     from real event data (the actual pid / actual rect geometry)."

Setup mirrors v0.8_cap_test.py's override pattern:
  - author a scratch FAT16 image, then override INIT.ELF <- user/sutra_observer.elf
    and CHILD.ELF <- user/child.elf (a real process that writes + exits, generating
    real PROCESS_CREATE / SYSCALL / PROCESS_EXIT observation events);
  - boot the committed ISO headless.

The unfakeable proof is the vision bounding box: the observer draws a 40x30 rect at
(100,50) INTO the real mapped framebuffer and Vision returns exactly x=100 y=50 w=40
h=30 — only possible if Vision is diffing the real screen memory at the real reported
stride. A fake_fb (the old 100x100 zeroed array) cannot produce this, and the context
activity string "rect 40x30@100,50" / "proc <pid> exited" is derived from real data,
not a canned "Screen changed" / "Started process" label.
"""

import os
import re
import subprocess
import sys
import time

ISO        = 'build/buddy-os.iso'
SERIAL_LOG = '/tmp/serial_v08_observe.log'
FAT_IMG    = '/tmp/fat_v08_observe.img'
INIT_ELF   = 'user/sutra_observer.elf'   # -> INIT.ELF  (the SUTRA observer)
CHILD_ELF  = 'user/child.elf'            # -> CHILD.ELF (real event generator)

# The probe rect the observer draws into the real framebuffer (must match sutra_observer.c).
RX, RY, RW, RH = 100, 50, 40, 30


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
        reached = wait_for(lambda: serial_contains('[sutra] OBSERVE OK')
                                    or serial_contains('[sutra] OBSERVE FAIL'), 90)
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
        return fail('observer never printed a final OBSERVE verdict '
                    '(boot hang / crash before completion). Serial tail:\n' + tail)

    ok = True

    # ---- kernel integrity: no UNHANDLED cpu exception anywhere in the run ----
    if 'unhandled CPU exception' in serial:
        ok = fail('kernel took an UNHANDLED CPU exception — see [FAULT] block in serial') == 0

    if '[sutra] observer up' not in serial:
        return fail('observer never started')

    # ---- REAL framebuffer geometry: self-consistent packed 32bpp, big enough for the probe ----
    m_fb = re.search(r'\[sutra\] fb w=(\d+) h=(\d+) pitch=(\d+) bpp=(\d+)', serial)
    if not m_fb:
        return fail('no "[sutra] fb ..." geometry line — sys_get_fb_info did not return real info')
    fw, fh, fpitch, fbpp = (int(m_fb.group(i)) for i in range(1, 5))
    if fbpp != 32:
        ok = fail('framebuffer bpp=%d, expected the real 32bpp the kernel enforces' % fbpp) == 0
    if fw <= 0 or fh <= 0:
        ok = fail('framebuffer has non-positive dimensions w=%d h=%d' % (fw, fh)) == 0
    if fpitch != fw * 4:
        ok = fail('framebuffer pitch=%d != width*4 (%d) — get_fb_info ABI is wrong '
                  '(the old 32-into-16-byte bug?)' % (fpitch, fw * 4)) == 0
    if fw < RX + RW or fh < RY + RH:
        ok = fail('framebuffer %dx%d too small for the %d,%d probe' % (fw, fh, RX + RW, RY + RH)) == 0

    # ---- THE unfakeable proof: Vision detected the exact rect drawn into the real fb ----
    m_v = re.search(r'\[sutra\] vision n=(\d+) rect x=(-?\d+) y=(-?\d+) w=(-?\d+) h=(-?\d+)', serial)
    if not m_v:
        return fail('no "[sutra] vision ..." line — Vision never ran on the real framebuffer')
    vn, vx, vy, vw, vh = (int(m_v.group(i)) for i in range(1, 6))
    if not (vn == 1 and vx == RX and vy == RY and vw == RW and vh == RH):
        ok = fail('Vision bounding box wrong: got n=%d rect (%d,%d,%d,%d), expected '
                  'n=1 rect (%d,%d,%d,%d) — Vision is NOT reading the real drawn pixels'
                  % (vn, vx, vy, vw, vh, RX, RY, RW, RH)) == 0

    # ---- Context derived the rect geometry from real data (not the old "Screen changed" mock) ----
    want_rect_activity = "[sutra] ctx vision activity='rect %dx%d@%d,%d'" % (RW, RH, RX, RY)
    if want_rect_activity not in serial:
        ok = fail('Context vision activity was not derived from the real rect geometry '
                  '(expected %s)' % want_rect_activity) == 0

    # ---- no-change case on the real fb returns 0 ----
    if '[sutra] vision nochange n=0' not in serial:
        ok = fail('Vision no-change case did not return 0 on the real framebuffer') == 0

    # ---- the child was really spawned as a separate process, and reaped zero-leak ----
    m_spawn = re.search(r'\[lifecycle\] spawn pid=(\d+) free_before=(\d+)', serial)
    if not m_spawn:
        return fail('no "[lifecycle] spawn" marker — the child was never spawned')
    cpid = int(m_spawn.group(1))
    spawn_free = int(m_spawn.group(2))

    if ('[sutra] spawned child pid=%d' % cpid) not in serial:
        ok = fail('observer did not report spawning child pid=%d' % cpid) == 0

    m_reap = re.search(r'\[lifecycle\] reap pid=(\d+) free_after=(\d+)', serial)
    if not m_reap:
        ok = fail('no "[lifecycle] reap" marker — the child was never reaped') == 0
    elif int(m_reap.group(1)) != cpid:
        ok = fail('reap pid %s != spawned child pid %d' % (m_reap.group(1), cpid)) == 0
    elif int(m_reap.group(2)) != spawn_free:
        ok = fail('PMM free pages drifted across the child lifecycle: '
                  'free_before=%d free_after=%d (physical-page leak)'
                  % (spawn_free, int(m_reap.group(2)))) == 0

    # ---- REAL Context summary: real syscall events observed + activity derived from the real exit pid ----
    m_ctx = re.search(r"\[sutra\] ctx syscalls=(\d+) file_opens=(\d+) active_pid=(-?\d+) activity='([^']*)'",
                      serial)
    if not m_ctx:
        return fail('no final "[sutra] ctx ..." summary line')
    c_sys = int(m_ctx.group(1))
    c_active = int(m_ctx.group(3))
    c_activity = m_ctx.group(4)
    if c_sys <= 0:
        ok = fail('Context recorded 0 syscall events — the real observation ring was not drained') == 0
    want_exit_activity = 'proc %d exited' % cpid
    if c_activity != want_exit_activity:
        ok = fail("Context activity=%r, expected %r (derived from the real PROCESS_EXIT pid, "
                  "not a canned label)" % (c_activity, want_exit_activity)) == 0
    # activity == "proc N exited" is produced in the same branch that resets active_pid to -1,
    # so it transitively proves the real-pid exit path ran; active_pid is reported for the record.

    # ---- end-to-end verdict ----
    if '[sutra] OBSERVE OK' not in serial:
        ok = fail('observer did not print the final OBSERVE OK verdict') == 0
    if '[sutra] OBSERVE FAIL' in serial:
        ok = fail('observer printed OBSERVE FAIL') == 0

    if ok:
        print('  real framebuffer: %dx%d pitch=%d bpp=%d (self-consistent packed 32bpp).' %
              (fw, fh, fpitch, fbpp))
        print('  Vision on the REAL fb: drew a %dx%d rect at (%d,%d) and detected exactly that '
              'bounding box; no-change case returned 0.' % (RW, RH, RX, RY))
        print('  Context from the REAL event ring: %d syscall events observed; activity string '
              'derived from real data ("rect %dx%d@%d,%d" then "proc %d exited"); child reaped '
              'zero-leak (free=%d), active_pid=%d.' %
              (c_sys, RW, RH, RX, RY, cpid, spawn_free, c_active))
        print('PASS: Phase 6 Observation/Vision/Context verified real end-to-end in QEMU')
        return 0
    return 1


if __name__ == '__main__':
    sys.exit(main())
