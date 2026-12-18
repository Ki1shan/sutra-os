"""
tests/integration/phase2_network_fetch_test.py — Phase 2 #4: live userspace
network acceptance test.

Boots build/buddy-os.iso with QEMU user-mode networking (rtl8139) and
user/net_test.elf as INIT.ELF. The payload runs entirely in ring 3:

  1. SYS_DNS_RESOLVE  example.com   (syscall 34)
  2. SYS_CONNECT      <ip> :80      (syscall 31)
  3. SYS_SEND         "GET / HTTP/1.1 ..."  (syscall 32)
  4. SYS_RECV         read response bytes   (syscall 33)
  5. SYS_SOCKET_CLOSE                      (syscall 35)

Proof it worked: the VM serial log contains "SUCCESS" — net_test prints that
only after a real TCP round-trip completes. QEMU user-mode networking provides
DHCP (10.0.2.15) and a DNS forwarder (10.0.2.3), so no host network setup is
needed beyond outbound DNS/TCP, which QEMU handles itself.

Exit criterion: serial contains "SUCCESS" before the timeout.
"""
import os
import subprocess
import sys
import time

ISO        = 'build/buddy-os.iso'
SERIAL_LOG = '/tmp/serial_phase2_network_fetch.log'
FAT_IMG    = '/tmp/fat_phase2_network_fetch.img'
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

    # Author a scratch FAT16 image carrying net_test.elf as INIT.ELF.
    subprocess.run(['python3', 'tests/integration/make_fat_image.py', FAT_IMG,
                    '16', '--scratch'], check=True)
    subprocess.run(['mcopy', '-i', FAT_IMG, '-o', 'user/net_test.elf',
                    '::/INIT.ELF'], check=True)

    qemu = subprocess.Popen(
        [
            'qemu-system-x86_64',
            '-cdrom', ISO,
            '-boot', 'd',
            '-drive', f'file={FAT_IMG},if=ide,index=0,format=raw',
            '-serial', f'file:{SERIAL_LOG}',
            '-accel', 'tcg', '-display', 'none',
            '-no-reboot', '-no-shutdown', '-m', '256M',
            '-netdev', 'user,id=n0',
            '-device', 'rtl8139,netdev=n0',
        ],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )

    started = time.time()
    try:
        # Wait for the network stack self-test to report PASS first — that
        # proves RTL8139 + DHCP + the kernel TCP/DNS stack are up before the
        # userspace payload attempts its own DNS resolve.
        net_up = wait_for(lambda: serial_contains('[net] v0.5 G-F networking self-test: PASS'), 30)
        if not net_up:
            return fail('kernel network self-test never reported PASS (RTL8139/DHCP/TCP not up)')

        # Then wait for the ring-3 payload to complete a real fetch.
        got_success = wait_for(lambda: serial_contains('SUCCESS'), TIMEOUT_S - 30)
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

    if '[net] v0.5 G-F networking self-test: PASS' not in serial:
        ok = fail('kernel network self-test missing from serial') == 0
    if 'RESOLVING example.com...' not in serial:
        ok = fail('ring-3 payload never started DNS resolve') == 0
    if 'DNS OK' not in serial:
        ok = fail('DNS resolve did not return an IP address') == 0
    if 'CONNECT OK' not in serial:
        ok = fail('TCP connect to port 80 never completed') == 0
    if 'SEND OK' not in serial:
        ok = fail('HTTP GET was never sent') == 0
    if 'RECV OK' not in serial:
        ok = fail('no response bytes were received') == 0
    if 'SUCCESS' not in serial:
        ok = fail('userspace fetch did not complete — no SUCCESS marker') == 0

    if ok:
        print('PASS: Phase 2 #4 live userspace fetch verified — DNS -> connect -> '
              'HTTP GET -> response -> close, all in ring 3, QEMU exited after '
              '%.1fs' % (time.time() - started))
        return 0
    return 1

if __name__ == '__main__':
    sys.exit(main())
