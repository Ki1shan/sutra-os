import os
import re
import subprocess
import sys
import time

ISO        = 'build/buddy-os.iso'
SERIAL_LOG = '/tmp/serial_v08_lifecycle.log'
FAT_IMG    = '/tmp/fat_v08_lifecycle.img'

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
        return fail('ISO not found')
        
    for p in (SERIAL_LOG, FAT_IMG):
        _rm(p)
        
    subprocess.run(['python3', 'tests/integration/make_fat_image.py', FAT_IMG, '16', '--scratch'], check=True)
    
    # OVERRIDE: We test V0.8-C lifecycle by using SUTRA.ELF as the INIT payload
    subprocess.run(['mcopy', '-i', FAT_IMG, '-o', 'user/sutra_test.elf', '::/INIT.ELF'], check=True)
    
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
        if not wait_for(lambda: serial_contains('All foundations verified'), 45):
            return fail('boot never reached All foundations verified marker')
        time.sleep(0.5) 
    finally:
        qemu.terminate()
        try:
            qemu.wait(timeout=5)
        except subprocess.TimeoutExpired:
            qemu.kill()

    with open(SERIAL_LOG, 'r', errors='replace') as f:
        serial = f.read()

    ok = True

    if 'process creation successful' not in serial:
        ok = fail('Missing process spawn success') == 0
    if 'CHILD RUNNING' not in serial:
        ok = fail('Missing CHILD RUNNING output') == 0
    if 'sys_wait successful' not in serial:
        ok = fail('Missing wait / exit resolution') == 0
    if 'All foundations verified' not in serial:
        ok = fail('Missing SUTRA-AUDIT completion marker') == 0

    # Leak invariant (mandate: "No permanent resource leaks"). sys_spawn prints
    # the PMM free-page count before allocating a process's frames; reap_process
    # prints it again after freeing everything that spawn allocated. The
    # leak-stress loop in user/sutra_test.c drives several full spawn -> run ->
    # exit -> wait -> reap cycles. For zero leak, EVERY one of those counts must
    # be identical — each cycle returns physical memory to the exact same
    # baseline. A drift of even one page means teardown missed a frame; a
    # spawn/reap count mismatch means a process was never reaped at all.
    befores = [int(m) for m in re.findall(r'\[lifecycle\] spawn pid=\d+ free_before=(\d+)', serial)]
    afters  = [int(m) for m in re.findall(r'\[lifecycle\] reap pid=\d+ free_after=(\d+)', serial)]
    counts  = befores + afters
    if len(befores) < 3 or len(afters) < 3:
        ok = fail('too few spawn/reap cycles observed (spawns=%d reaps=%d); the '
                  'leak-stress loop should have run' % (len(befores), len(afters))) == 0
    elif len(befores) != len(afters):
        ok = fail('spawn/reap count mismatch: %d spawns vs %d reaps -> a process '
                  'was not reaped (resource leak)' % (len(befores), len(afters))) == 0
    elif len(set(counts)) != 1:
        ok = fail('PMM free-page count NOT stable across spawn/reap cycles: %s -> '
                  'non-zero net allocation (resource leak)' % sorted(set(counts))) == 0
    else:
        print('  leak-check: %d spawn/reap cycles, PMM free pages stable at %d '
              '(zero physical-page leak)' % (len(afters), counts[0]))

    if ok:
        print('PASS: V0.8 Lifecycle (Spawn/Wait/IO + zero-leak reaping) verified end-to-end')
        return 0
    return 1

if __name__ == '__main__':
    sys.exit(main())
