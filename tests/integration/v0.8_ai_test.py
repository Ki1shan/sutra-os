#!/usr/bin/env python3
"""
tests/integration/v0.8_ai_test.py — Phase 7 step-4 QEMU exit criterion: the AI
host bridge transport.

Proves, in real QEMU with a real ring-3 process and a real host socket, that:

    "A schema frame built by SUTRA's own encoder in ring 3 crosses the kernel
     (SYS_AI_SEND -> COM2), arrives at a HOST process byte-identically, and a
     frame sent back — buried in garbage — is re-framed by the kernel, delivered
     to ring 3 (SYS_AI_RECV), and still passes CRC and full decode."

What it deliberately does NOT claim: that a model ran. No inference happens here
and no answer is fabricated; the host end is an echo. This step proves the pipe
the model adapter will later speak through, and nothing more.

Two independent verifications, from opposite ends:
  * the GUEST decodes what came back with user/ai_ast.c (the real decoder), and
  * this script parses the frame the guest sent using Python's zlib.crc32 —
    an independent implementation of the same CRC-32. If the C and Python sides
    ever disagreed about a byte, this fails. That is the cross-language check the
    bridge encoder depends on.

The echo deliberately prepends garbage ending in a stray 'S' (a magic byte) before
replying, so the kernel framer's resync path runs against real UART bytes, not only
against tests/kernel/test_ai_frame.c's synthetic stream.

Setup: author a scratch FAT16 image, override INIT.ELF <- user/ai_loop.elf, boot
the committed ISO headless with TWO serial ports — COM1 to a log file (the kernel
log every other test parses, untouched) and COM2 to a TCP socket this script
connects to.
"""

import os
import re
import socket
import struct
import subprocess
import sys
import threading
import time
import zlib

ISO        = 'build/buddy-os.iso'
SERIAL_LOG = '/tmp/serial_v08_ai.log'
FAT_IMG    = '/tmp/fat_v08_ai.img'
INIT_ELF   = 'user/ai_loop.elf'          # -> INIT.ELF (CAP_ALL, incl. CAP_AI)

BRIDGE_PORT = int(os.environ.get('SUTRA_AI_PORT', '45571'))
GARBAGE     = b'hi there\x00\xff\x7fS'   # ends in magic[0]: forces a resync
EXPECT_SEQ  = 0xC0FFEE
AI_MAGIC    = b'SUTA'
AI_HDR_SIZE = 20
AI_KIND_HELLO = 1
AI_SCHEMA_VER = 1
BUDDY_EINVAL  = 22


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


class Echo(threading.Thread):
    """Connects to QEMU's COM2 socket and echoes whole frames back, prefixed with
    garbage. Records everything the guest sent so the frame can be verified here."""

    def __init__(self, port):
        super().__init__(daemon=True)
        self.port = port
        self.received = b''
        self.echoed = 0
        self.error = None
        self.stop = threading.Event()

    def run(self):
        try:
            sock = None
            deadline = time.time() + 30
            while time.time() < deadline and not self.stop.is_set():
                try:
                    sock = socket.create_connection(('127.0.0.1', self.port), timeout=2)
                    break
                except OSError:
                    time.sleep(0.2)
            if sock is None:
                self.error = 'could not connect to QEMU COM2 socket on port %d' % self.port
                return
            sock.settimeout(0.5)
            with sock:
                while not self.stop.is_set():
                    try:
                        chunk = sock.recv(4096)
                    except socket.timeout:
                        continue
                    if not chunk:
                        return
                    self.received += chunk
                    # Echo each complete frame back once, garbage first.
                    while len(self.received) - self.echoed >= AI_HDR_SIZE:
                        hdr = self.received[self.echoed:self.echoed + AI_HDR_SIZE]
                        blen = struct.unpack_from('<I', hdr, 12)[0]
                        total = AI_HDR_SIZE + blen
                        if blen > 4096 or len(self.received) - self.echoed < total:
                            break
                        frame = self.received[self.echoed:self.echoed + total]
                        sock.sendall(GARBAGE + frame)
                        self.echoed += total
        except Exception as exc:                      # noqa: BLE001 - reported, not hidden
            self.error = '%s: %s' % (type(exc).__name__, exc)


def verify_frame(buf):
    """Independent parse + CRC of the frame the GUEST produced. Returns (ok, note)."""
    if len(buf) < AI_HDR_SIZE:
        return False, 'guest sent only %d bytes (< a %d-byte header)' % (len(buf), AI_HDR_SIZE)
    if buf[:4] != AI_MAGIC:
        return False, 'guest frame does not start with %r (got %r)' % (AI_MAGIC, buf[:4])
    ver, kind = struct.unpack_from('<HH', buf, 4)
    seq, blen, crc = struct.unpack_from('<III', buf, 8)
    if ver != AI_SCHEMA_VER:
        return False, 'schema version %d, expected %d' % (ver, AI_SCHEMA_VER)
    if kind != AI_KIND_HELLO:
        return False, 'kind %d, expected HELLO (%d)' % (kind, AI_KIND_HELLO)
    if seq != EXPECT_SEQ:
        return False, 'seq 0x%X, expected 0x%X' % (seq, EXPECT_SEQ)
    body = buf[AI_HDR_SIZE:AI_HDR_SIZE + blen]
    if len(body) != blen:
        return False, 'body truncated: header says %d bytes, %d arrived' % (blen, len(body))
    py_crc = zlib.crc32(body) & 0xFFFFFFFF
    if py_crc != crc:
        return False, ("CRC mismatch: the C encoder wrote 0x%08X, Python's zlib.crc32 "
                       'computes 0x%08X over the same %d body bytes — the two '
                       'implementations disagree' % (crc, py_crc, blen))
    opcode, n_args = struct.unpack_from('<HH', body, 0)
    return True, ('%d-byte HELLO seq=0x%X opcode=%d n_args=%d, CRC 0x%08X confirmed by '
                  'zlib.crc32' % (AI_HDR_SIZE + blen, seq, opcode, n_args, crc))


def main():
    if not os.path.exists(ISO):
        return fail('ISO not found (%s) — build it first: make iso' % ISO)
    if not os.path.exists(INIT_ELF):
        return fail('%s not found — build it first: make %s' % (INIT_ELF, INIT_ELF))

    for p in (SERIAL_LOG, FAT_IMG):
        _rm(p)

    subprocess.run(['python3', 'tests/integration/make_fat_image.py', FAT_IMG, '16', '--scratch'],
                   check=True)
    subprocess.run(['mcopy', '-i', FAT_IMG, '-o', INIT_ELF, '::/INIT.ELF'], check=True)

    echo = Echo(BRIDGE_PORT)
    echo.start()

    qemu = subprocess.Popen(
        [
            'qemu-system-x86_64',
            '-cdrom', ISO,
            '-boot', 'd',
            '-drive', f'file={FAT_IMG},if=ide,index=0,format=raw',
            # COM1: the kernel log, exactly as every other integration test sees it.
            '-serial', f'file:{SERIAL_LOG}',
            # COM2: the AI bridge. QEMU listens; the Echo thread connects.
            '-chardev', f'socket,id=aibr,host=127.0.0.1,port={BRIDGE_PORT},server=on,wait=off',
            '-serial', 'chardev:aibr',
            '-accel', 'tcg', '-display', 'none',
            '-no-reboot', '-no-shutdown', '-m', '256M',
        ],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )

    try:
        reached = wait_for(lambda: serial_contains('AI-BRIDGE OK')
                                    or serial_contains('AI-BRIDGE FAIL'), 120)
        time.sleep(0.5)
    finally:
        echo.stop.set()
        qemu.terminate()
        try:
            qemu.wait(timeout=5)
        except subprocess.TimeoutExpired:
            qemu.kill()
        echo.join(timeout=5)

    with open(SERIAL_LOG, 'r', errors='replace') as f:
        serial = f.read()

    if echo.error:
        return fail('host bridge endpoint failed: ' + echo.error)
    if not reached:
        tail = serial[-1500:] if serial else '(serial log empty)'
        return fail('guest never printed an AI-BRIDGE verdict (boot hang / crash). '
                    'Serial tail:\n' + tail)

    ok = True

    if 'unhandled CPU exception' in serial:
        ok = fail('kernel took an UNHANDLED CPU exception — see [FAULT] block in serial') == 0

    # ---- the kernel's own probe found the port (it is not a rubber stamp) ----
    if '[ai] host bridge: COM2 present' not in serial:
        return fail('kernel did not detect COM2 even though QEMU attached it — the '
                    'presence probe is wrong (log says: %s)'
                    % (re.search(r'\[ai\] host bridge:.*', serial).group(0)
                       if re.search(r'\[ai\] host bridge:.*', serial) else 'nothing'))

    # ---- the kernel enforced the send bounds, in ring 3, for real ----
    m_zero = re.search(r'\[ai-loop\] send len=0 -> (-?\d+)', serial)
    m_over = re.search(r'\[ai-loop\] send len=AI_FRAME_MAX\+1 -> (-?\d+)', serial)
    if not m_zero or not m_over:
        ok = fail('the guest did not report the two bounds-check results') == 0
    else:
        if int(m_zero.group(1)) != -BUDDY_EINVAL:
            ok = fail('a zero-length SYS_AI_SEND returned %s, expected -%d (-EINVAL)'
                      % (m_zero.group(1), BUDDY_EINVAL)) == 0
        if int(m_over.group(1)) != -BUDDY_EINVAL:
            ok = fail('an oversize SYS_AI_SEND returned %s, expected -%d (-EINVAL)'
                      % (m_over.group(1), BUDDY_EINVAL)) == 0

    # ---- THE unfakeable half: the host really received the guest's frame ----
    if not echo.received:
        return fail('the host end received NOTHING from the guest — no bytes left the '
                    'VM, so SYS_AI_SEND did not reach the wire')
    good, note = verify_frame(echo.received)
    if not good:
        ok = fail('the frame the host received is not the one the schema describes: '
                  + note) == 0
    if echo.echoed == 0:
        ok = fail('the host never echoed a complete frame back') == 0

    # ---- the guest re-framed it out of a dirty stream and decoded it ----
    if '[ai-loop] ai_decode -> ok' not in serial:
        m = re.search(r'\[ai-loop\] ai_decode -> (\S+)', serial)
        ok = fail('the guest decoder rejected the echoed frame with "%s" — the round '
                  'trip corrupted it' % (m.group(1) if m else '(no result printed)')) == 0
    m_seq = re.search(r'\[ai-loop\] decoded seq=(\d+)', serial)
    if not m_seq or int(m_seq.group(1)) != EXPECT_SEQ:
        ok = fail('the guest decoded seq=%s, expected %d — a different frame came back'
                  % (m_seq.group(1) if m_seq else '(none)', EXPECT_SEQ)) == 0

    if 'AI-BRIDGE FAIL' in serial:
        ok = fail('the guest printed AI-BRIDGE FAIL') == 0
    if 'AI-BRIDGE OK' not in serial:
        ok = fail('the guest never printed AI-BRIDGE OK') == 0

    if ok:
        m_polls = re.search(r'\[ai-loop\] polls until frame=(\d+)', serial)
        print('  kernel probed COM2 at 0x2F8 and reported it present; a zero-length and '
              'an oversize SYS_AI_SEND were both refused -EINVAL.')
        print('  host received %d byte(s) from the guest: %s' % (len(echo.received), note))
        print('  host echoed the frame back behind %d bytes of garbage ending in a stray '
              "'S'; the kernel framer resynced and delivered it whole." % len(GARBAGE))
        print('  guest decoded it with the real ai_decode(): seq=0x%X, CRC intact, after '
              '%s poll(s).' % (EXPECT_SEQ, m_polls.group(1) if m_polls else '?'))
        print('  NOTE: no model ran — this proves the transport, not inference.')
        print('PASS: Phase 7 AI host bridge (COM2 + SYS_AI_SEND/RECV + framer) verified '
              'end-to-end in QEMU')
        return 0
    return 1


if __name__ == '__main__':
    sys.exit(main())
