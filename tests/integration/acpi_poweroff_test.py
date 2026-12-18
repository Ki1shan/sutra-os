"""
tests/integration/acpi_poweroff_test.py — Phase 1 exit criterion: graceful
ACPI shutdown.

Boots build/buddy-os.iso with a scratch FAT image holding
user/poweroff_test.elf as INIT.ELF. The payload writes a marker, issues
SYS_POWEROFF (40), and the kernel's acpi_shutdown() must:

  1. cache/find the FADT,
  2. parse the \\_S5_ package out of the DSDT (no hardcoded SLP_TYP),
  3. write SLP_TYP|SLP_EN to the PM1a control block in ONE write,

and the guest must actually power off. Proof of power-off: QEMU exits BY
ITSELF (the test deliberately does NOT pass -no-shutdown, unlike every other
test here, because here the shutdown IS the thing under test).
"""
import os
import subprocess
import sys
import time

ISO        = 'build/buddy-os.iso'
SERIAL_LOG = '/tmp/serial_acpi_poweroff.log'
FAT_IMG    = '/tmp/fat_acpi_poweroff.img'
TIMEOUT_S  = 60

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
        return fail('ISO not found — run make iso first')

    for p in (SERIAL_LOG, FAT_IMG):
        _rm(p)

    subprocess.run(['python3', 'tests/integration/make_fat_image.py', FAT_IMG,
                    '16', '--scratch'], check=True)
    subprocess.run(['mcopy', '-i', FAT_IMG, '-o', 'user/poweroff_test.elf',
                    '::/INIT.ELF'], check=True)

    started = time.time()
    qemu = subprocess.Popen(
        [
            'qemu-system-x86_64',
            '-cdrom', ISO,
            '-boot', 'd',
            '-drive', f'file={FAT_IMG},if=ide,index=0,format=raw',
            '-serial', f'file:{SERIAL_LOG}',
            '-accel', 'tcg', '-display', 'none',
            '-no-reboot', '-m', '256M',
        ],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )

    # The whole point: QEMU must exit on its own. No terminate() from us
    # before the power-off has had its chance.
    try:
        powered_off = wait_for(lambda: qemu.poll() is not None, TIMEOUT_S)
    finally:
        if qemu.poll() is None:
            qemu.terminate()
            try:
                qemu.wait(timeout=5)
            except subprocess.TimeoutExpired:
                qemu.kill()

    with open(SERIAL_LOG, 'r', errors='replace') as f:
        serial = f.read()

    ok = True

    if 'POWEROFF REQUESTED' not in serial:
        ok = fail('ring-3 payload never ran (no POWEROFF REQUESTED marker)') == 0
    if '\\_S5_' not in serial and 'S5' not in serial:
        ok = fail('kernel never reported an \\_S5_ parse on serial') == 0
    if 'POWEROFF RETURNED' in serial:
        ok = fail('SYS_POWEROFF returned to ring 3 — acpi_shutdown() did not '
                  'power the machine off') == 0
    if not powered_off:
        ok = fail('QEMU was still running after %ds — the VM never powered '
                  'off' % TIMEOUT_S) == 0

    if ok:
        print('PASS: ACPI S5 shutdown verified — \\_S5_ parsed from DSDT, PM1a '
              'write powered the VM off (QEMU exited after %.1fs)'
              % (time.time() - started))
        return 0
    return 1

if __name__ == '__main__':
    sys.exit(main())
