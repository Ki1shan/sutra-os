#!/usr/bin/env python3
"""
tests/integration/v0.8_smp_test.py — v0.8 REAL SMP scheduling QEMU exit criterion.

Boots the SAME committed ISO the other integration tests use, with FOUR virtual
CPUs (`-smp 4`), and proves that ALL FOUR actually schedule:

    "Every online CPU arms its own LAPIC timer, enters timer_preempt_decide() on
     each tick, and pulls real threads off the ONE shared, lock-protected ready
     queue. Shared kernel state (process table, PMM, VMM, VFS, IPC channels,
     observation ring, per-CPU TSS/CR3) is protected rather than avoided."

This REPLACES the Phase 4 criterion, which asserted the opposite — that each AP
came up and then parked at `cli; hlt` so only the BSP ever scheduled. That was an
honest invariant but it was not SMP: N-1 cores did no work. The markers this test
keys on are therefore also inverted: "AP parked" must now be ABSENT, and every
CPU must report that it is scheduling.

Why the evidence is real and not fakeable:

  - `[smp] cpu scheduling LIVE cpu_index=N lapic_id=M` is emitted from
    sched_post_switch(), i.e. from inside the timer ISR AFTER `mov rsp, rax` has
    already moved that CPU's stack pointer onto the frame of a thread the picker
    chose. A CPU cannot print it without having taken a real interrupt, run the
    shared-queue picker, and switched. It is one-shot per CPU (a 1 kHz x 4-core
    log line would itself perturb the scheduling being measured), so requiring
    exactly one per CPU with DISTINCT cpu_index and DISTINCT lapic_id is a direct
    count of how many cores are doing work.

  - On top of that, the full Phase-3 ring-3 IPC block/resume/reap workload must
    complete cleanly with all 4 cores live: a receiver in its own address space
    genuinely blocks, is woken by a cross-process send, verifies its payload byte
    for byte, exits 77, and is reaped with the PMM free-page count returning to
    its pre-spawn value. Under real concurrent scheduling, any of the hazards the
    v0.8 work closed — a lost wakeup, a thread resumed on two CPUs, an unlocked
    process-table or PMM mutation, a reap racing a still-on-CPU kernel stack —
    surfaces here as a fault, a MISMATCH, a wrong reap, drifted free pages, or a
    hang. A clean pass with 4 schedulers running is the proof.

Setup mirrors v0.8_ipc_test.py: author a scratch FAT16 image, override
INIT.ELF <- user/ipc_init.elf and CHILD.ELF <- user/ipc_recv.elf, boot headless.
"""

import os
import re
import subprocess
import sys
import time

ISO        = 'build/buddy-os.iso'
SERIAL_LOG = '/tmp/serial_v08_smp.log'
FAT_IMG    = '/tmp/fat_v08_smp.img'
SENDER_ELF   = 'user/ipc_init.elf'   # -> INIT.ELF  (ring-3 sender)
RECEIVER_ELF = 'user/ipc_recv.elf'   # -> CHILD.ELF (ring-3 receiver)
NCPU       = 4                        # 1 BSP + 3 APs, ALL scheduling

# Hard faults only. A broad "error|fail" sweep matches the kernel's own
# deliberately-triggered, successfully-serviced selftest lines (on-demand #PF
# servicing, the usermode bit checks) and would report a false positive.
HARD_FAULT_RE = re.compile(
    r'unhandled CPU exception|PANIC|triple fault|double fault|'
    r'general protection fault|privilege escalat|\[FAULT\]', re.IGNORECASE)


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
    for elf in (SENDER_ELF, RECEIVER_ELF):
        if not os.path.exists(elf):
            return fail('%s not found — build it first: make %s' % (elf, elf))

    for p in (SERIAL_LOG, FAT_IMG):
        _rm(p)

    subprocess.run(['python3', 'tests/integration/make_fat_image.py', FAT_IMG, '16', '--scratch'],
                   check=True)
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
            '-smp', str(NCPU),               # <-- the whole point: multiple CPUs
            '-no-reboot', '-no-shutdown', '-m', '256M',
        ],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )

    try:
        # 4 emulated CPUs under TCG boot noticeably slower — allow generous time.
        reached = wait_for(lambda: serial_contains('IPC-BLOCK-RESUME OK')
                                    or serial_contains('IPC-BLOCK-RESUME FAIL'), 180)
        # Let the APs get a few more ticks in after the workload finishes, so a
        # core that only started scheduling late still reports.
        time.sleep(2.0)
    finally:
        qemu.terminate()
        try:
            qemu.wait(timeout=5)
        except subprocess.TimeoutExpired:
            qemu.kill()

    with open(SERIAL_LOG, 'r', errors='replace') as f:
        serial = f.read()

    if not reached:
        tail = serial[-3000:] if serial else '(serial log empty)'
        return fail('kernel never reached a final IPC-BLOCK-RESUME verdict under -smp %d '
                    '(hang / crash — a real SMP race would show here). Serial tail:\n%s'
                    % (NCPU, tail))

    ok = True

    # ==================== kernel integrity on ALL CPUs ====================

    faults = HARD_FAULT_RE.findall(serial)
    if faults:
        lines = [l for l in serial.splitlines() if HARD_FAULT_RE.search(l)]
        ok = fail('hard fault(s) under -smp %d: %r' % (NCPU, lines[:10])) == 0

    # ==================== bring-up: every CPU came online ====================

    m_disc = re.search(r'\[smp\] Discovered (\d+) total CPUs, (\d+) online\.', serial)
    if not m_disc:
        ok = fail('no "[smp] Discovered N total CPUs, M online." marker — smp_init '
                  'did not complete') == 0
    else:
        if int(m_disc.group(1)) != NCPU:
            ok = fail('smp_init discovered %s CPUs, expected %d' % (m_disc.group(1), NCPU)) == 0
        if int(m_disc.group(2)) != NCPU:
            ok = fail('only %s of %d CPUs came online — an AP failed bring-up'
                      % (m_disc.group(2), NCPU)) == 0

    online = re.findall(r'\[smp\] AP online lapic_id=(\d+) cpu_index=(\d+)', serial)
    if len(online) != NCPU - 1:
        ok = fail('expected %d APs to report online, saw %d (%r)'
                  % (NCPU - 1, len(online), online)) == 0
    if len(set(online)) != len(online):
        ok = fail('duplicate AP (lapic_id, cpu_index) pairs %r — bring-up ran an AP '
                  'twice, or two CPUs share a per-CPU index' % online) == 0

    # ==================== NEGATIVE: the Phase-4 park is gone ====================

    if 'AP parked' in serial:
        ok = fail('found "[smp] AP parked" — an AP is still inert; the Phase-4 '
                  'single-CPU invariant was not actually replaced') == 0
    if 'AP GDT/TSS setup FAILED' in serial:
        ok = fail('an AP parked because its per-CPU GDT/TSS could not be allocated — '
                  'that CPU is not scheduling') == 0

    # ==================== the gate, and per-CPU idle threads ====================

    m_idle = re.search(r'\[smp\] idle threads created: (\d+)', serial)
    if not m_idle:
        ok = fail('no "[smp] idle threads created" marker — smp_start_scheduling() '
                  'never ran, so no CPU has a safe place to go on an empty queue') == 0
    elif int(m_idle.group(1)) != NCPU:
        ok = fail('%s idle threads created for %d online CPUs — a CPU without its own '
                  'idle thread resumes whoever it interrupted, including BLOCKED '
                  'threads' % (m_idle.group(1), NCPU)) == 0

    if 'idle-thread stack alloc FAILED' in serial:
        ok = fail('an idle thread could not be allocated a kernel stack') == 0

    if '[smp] scheduling gate OPEN' not in serial:
        ok = fail('the scheduling gate never opened — the APs are still spinning on '
                  'g_smp_sched_live and cannot schedule') == 0

    scheduling = re.findall(r'\[smp\] AP scheduling lapic_id=(\d+)', serial)
    if len(scheduling) != NCPU - 1:
        ok = fail('expected %d APs to arm their own LAPIC timer, saw %d (%r)'
                  % (NCPU - 1, len(scheduling), scheduling)) == 0

    # =========== THE criterion: every CPU actually switched to a thread ===========

    live = re.findall(r'\[smp\] cpu scheduling LIVE cpu_index=(\d+) lapic_id=(\d+)', serial)
    live_idx = [int(a) for a, _ in live]
    live_lapic = [int(b) for _, b in live]
    if len(live) != NCPU:
        ok = fail('only %d of %d CPUs reported a completed preemptive switch (%r). A '
                  'CPU that boots but never switches is not scheduling — this is the '
                  'exact failure the Phase-4 park represented.'
                  % (len(live), NCPU, live)) == 0
    if len(set(live_idx)) != len(live_idx):
        ok = fail('duplicate cpu_index in the scheduling-LIVE markers (%r) — two CPUs '
                  'alias onto one per-CPU slot' % live_idx) == 0
    if len(set(live_lapic)) != len(live_lapic):
        ok = fail('duplicate lapic_id in the scheduling-LIVE markers (%r) — the same '
                  'core reported twice, so fewer cores are working than counted'
                  % live_lapic) == 0

    # ============ ring-3 workload correctness with ALL CPUs scheduling ============
    # The Phase-3 exit criterion, re-run while N schedulers race the same kernel
    # state. This is where a lost wakeup, a doubly-scheduled thread, an unlocked
    # process table or a reap-vs-live-stack race actually shows up.

    m_spawn = re.search(r'\[lifecycle\] spawn pid=(\d+) free_before=(\d+)', serial)
    if not m_spawn:
        return fail('no "[lifecycle] spawn" marker — receiver was never spawned')
    rpid = int(m_spawn.group(1))
    spawn_free = int(m_spawn.group(2))

    m_block = re.search(r'\[lifecycle\] ipc-recv-block pid=(\d+) ch=(\d+)', serial)
    if not m_block or int(m_block.group(1)) != rpid or int(m_block.group(2)) != 0:
        ok = fail('receiver did not genuinely block on ipc_recv (pid=%d ch=0)' % rpid) == 0

    m_wake = re.search(r'\[lifecycle\] ipc-recv-wake pid=(\d+) ch=(\d+)', serial)
    if not m_wake or int(m_wake.group(1)) != rpid or int(m_wake.group(2)) != 0:
        ok = fail('blocked receiver never resumed (pid=%d ch=0) — a lost wakeup under '
                  'concurrent scheduling is exactly this symptom' % rpid) == 0

    # ordering: block < send < wake < verified — the unfakeable core
    i_block = idx(serial, 'ipc-recv-block')
    i_send  = idx(serial, '[ipc-init] delivering message on channel 0')
    i_wake  = idx(serial, 'ipc-recv-wake')
    i_match = idx(serial, '[ipc-recv] MATCH: message intact')
    if not (i_block >= 0 and i_send >= 0 and i_wake >= 0 and i_match >= 0):
        ok = fail('missing block/send/wake/match ordering markers under -smp %d' % NCPU) == 0
    elif not (i_block < i_send < i_wake < i_match):
        ok = fail('block/send/wake/verify ordering violated under -smp %d '
                  '(block=%d send=%d wake=%d match=%d)'
                  % (NCPU, i_block, i_send, i_wake, i_match)) == 0

    if '[ipc-recv] MATCH: message intact after block/resume' not in serial:
        ok = fail('receiver did not report MATCH — payload corrupted under -smp %d' % NCPU) == 0
    if 'MISMATCH' in serial:
        ok = fail('receiver reported MISMATCH — corrupted/stale context under -smp %d' % NCPU) == 0

    if ('[ipc-init] receiver reaped pid=%d status=77' % rpid) not in serial:
        ok = fail('sender did not reap receiver with verified status 77 (pid=%d)' % rpid) == 0

    m_reap = re.search(r'\[lifecycle\] reap pid=(\d+) free_after=(\d+)', serial)
    if not m_reap:
        ok = fail('no "[lifecycle] reap" marker — receiver never reaped') == 0
    elif int(m_reap.group(1)) != rpid:
        ok = fail('reap pid %s != spawned receiver pid %d' % (m_reap.group(1), rpid)) == 0
    elif int(m_reap.group(2)) != spawn_free:
        ok = fail('PMM free pages drifted across the lifecycle under -smp %d: '
                  'free_before=%d free_after=%d (leak / concurrent-alloc corruption)'
                  % (NCPU, spawn_free, int(m_reap.group(2)))) == 0

    if '[ipc-init] IPC-BLOCK-RESUME OK' not in serial:
        ok = fail('sender did not print IPC-BLOCK-RESUME OK under -smp %d' % NCPU) == 0
    if '[ipc-init] IPC-BLOCK-RESUME FAIL' in serial:
        ok = fail('sender printed IPC-BLOCK-RESUME FAIL under -smp %d' % NCPU) == 0

    if ok:
        print('  %d CPUs discovered and ALL %d online; %d APs each armed their own LAPIC '
              'timer (lapic_ids=%s).'
              % (NCPU, NCPU, NCPU - 1, ','.join(l for _, l in online)))
        print('  All %d CPUs completed a real preemptive switch onto a scheduler-chosen '
              'thread (cpu_index=%s, lapic_id=%s) — every core is doing work, none is '
              'parked.' % (NCPU,
                           ','.join(str(i) for i in sorted(live_idx)),
                           ','.join(str(i) for i in sorted(live_lapic))))
        print('  %d per-CPU idle threads created; scheduling gate opened once.' % NCPU)
        print('  Ring-3 workload correct with all %d schedulers live: receiver pid=%d '
              'blocked in its own address space, resumed after cross-process delivery, '
              'verified its payload intact, exited 77, reaped with zero page leak '
              '(free=%d). No hard faults on any CPU.' % (NCPU, rpid, spawn_free))
        print('PASS: v0.8 real multi-CPU scheduling verified end-to-end in QEMU')
        return 0
    return 1


if __name__ == '__main__':
    sys.exit(main())
