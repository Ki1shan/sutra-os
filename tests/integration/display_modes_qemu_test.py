#!/usr/bin/env python3
"""QEMU gate: negotiated display resolution (Phase 4.4).

A deliberately FOCUSED gate, same shape as pkg_install_qemu_test.py. It proves
the display-resolution feature end to end against the real kernel, and nothing
else:

  * at boot, the kernel detected the VBE Dispi interface (QEMU std VGA), and
    NEGOTIATED the mode list from the hardware itself — every offered mode was
    written to the (disabled) hardware and read back, so the list is what this
    machine really does, not a hardcoded table;
  * a KERNEL-side boot self-test applied a negotiated mode, watched an
    over-max mode get REJECTED by the readback gate with the running mode
    surviving untouched, and restored the boot mode exactly ([display]
    selftest lines on COM1);
  * a real RING-3 payload (/DISPLAY.ELF, spawned by the AI service over the
    bridge like any registered process.spawn call, holding
    CAP_BASELINE | CAP_FB) then drove the same thing through the user
    syscalls a Settings click uses:
        SYS_DISPLAY_MODES  -> the negotiated list + current mode
        SYS_DISPLAY_SET_MODE 1280x720 -> applied, fb geometry follows
        SYS_DISPLAY_SET_MODE 3000x1600 -> refused (readback gate)
        restore original mode exactly
    its verdict arrives as the real exit status process.wait reads back
    (0 = all proofs held), plus its own [display-test] serial lines.

Everything rides the native bridge schema (magic SUTA, HELLO/TOOLS/ACTION/
RESULT/APPROVAL over COM2), restated on purpose so a C-encoder drift is a
test failure rather than a shared mistake. process.spawn/process.wait are
SECURITY_POLICY mutations: this driver plays the operator and signs every
approval with the HMAC key it provisioned.

Run from WSL:  python3 tests/integration/display_modes_qemu_test.py
"""

import hashlib
import hmac
import os
import re
import socket
import struct
import subprocess
import sys
import time
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
os.chdir(ROOT)

ISO = 'build/buddy-os.iso'
SERIAL_LOG = '/tmp/serial_display_modes.log'
FAT_IMG = '/tmp/fat_display_modes.img'
INIT_ELF = 'user/ai_init.elf'
SVC_ELF = 'user/ai_svc.elf'
DISPLAY_ELF = 'user/display_test.elf'

# A fresh key per run, provisioned to the guest as /AI_KEY.BIN (the service
# fails closed without it). Same mechanism as the other gates.
APPROVAL_KEY = os.urandom(32)
os.environ['SUTRA_APPROVAL_KEY_HEX'] = APPROVAL_KEY.hex()

BRIDGE_PORT = int(os.environ.get('SUTRA_DISPLAY_TEST_PORT', '45583'))
# Generous, tunable frame timeout — shared CI runners boot slower than a
# workstation under TCG (see pkg_install_qemu_test.py).
_FRAME_TIMEOUT = int(os.environ.get('SUTRA_GATE_FRAME_TIMEOUT', '420'))

# ---- wire schema (ai/schema/sutra_ast_v1.md), restated on purpose ----
AI_MAGIC, AI_HDR_SIZE, AI_VER = b'SUTA', 20, 1
K_HELLO, K_TOOLS, K_ACTION, K_RESULT, K_ERROR, K_APPROVAL = 1, 2, 4, 5, 6, 8
T_STR, T_U64, T_PATH = 1, 2, 5

OP_PROC_SPAWN, OP_PROC_WAIT = 20, 21

E_OK = 0


def a_str(s, t=T_STR):
    b = s.encode('ascii')
    return struct.pack('<HH', t, len(b)) + b


def a_path(s):
    return a_str(s, T_PATH)


def a_u64(v):
    return struct.pack('<HH', T_U64, 8) + struct.pack('<Q', v)


def frame(kind, seq, opcode, args=()):
    body = struct.pack('<HH', opcode, len(args)) + b''.join(args)
    crc = zlib.crc32(body) & 0xFFFFFFFF
    return AI_MAGIC + struct.pack('<HHIII', AI_VER, kind, seq, len(body), crc) + body


def parse(buf):
    if buf[:4] != AI_MAGIC:
        raise ValueError('frame does not start with %r' % AI_MAGIC)
    ver, kind = struct.unpack_from('<HH', buf, 4)
    seq, blen, crc = struct.unpack_from('<III', buf, 8)
    if ver != AI_VER:
        raise ValueError('schema version %d' % ver)
    body = buf[AI_HDR_SIZE:AI_HDR_SIZE + blen]
    if zlib.crc32(body) & 0xFFFFFFFF != crc:
        raise ValueError('CRC mismatch on a frame the guest sent')
    opcode, n_args = struct.unpack_from('<HH', body, 0)
    args, off = [], 4
    for _ in range(n_args):
        t, ln = struct.unpack_from('<HH', body, off)
        off += 4
        payload = body[off:off + ln]
        off += ln
        if t in (T_STR, T_PATH):
            args.append(payload.decode('ascii', 'replace'))
        elif t == T_U64:
            args.append(struct.unpack('<Q', payload)[0])
        else:
            args.append(payload[0] if payload else 0)
    if off != blen:
        raise ValueError('trailing bytes in body')
    return {'kind': kind, 'seq': seq, 'opcode': opcode, 'args': args}


class Bridge:
    """The host end of COM2. QEMU listens; this script connects."""

    def __init__(self, port, connect_timeout=_FRAME_TIMEOUT, qemu=None):
        deadline = time.time() + connect_timeout
        self.sock = None
        while time.time() < deadline:
            try:
                self.sock = socket.create_connection(('127.0.0.1', port), timeout=2)
                break
            except OSError:
                time.sleep(0.2)
        if self.sock is None:
            raise RuntimeError('could not connect to QEMU COM2 on port %d' % port)
        self.sock.settimeout(1.0)
        self.qemu = qemu
        self.buf = b''
        self.rx = 0
        self.tx = 0

    def send(self, data):
        self.sock.sendall(data)
        self.tx += 1

    def next_frame(self, timeout=_FRAME_TIMEOUT):
        deadline = time.time() + timeout
        while True:
            if self.qemu is not None and self.qemu.poll() is not None:
                # QEMU exited early: triple fault (with -no-reboot), shutdown,
                # or crash. Fail immediately with the evidence, not the clock.
                raise TimeoutError(
                    'QEMU exited early (rc=%s) before a frame arrived; '
                    'guest serial tail: %r'
                    % (self.qemu.returncode, _tail(SERIAL_LOG, 600)))
            if len(self.buf) >= AI_HDR_SIZE:
                if self.buf[:4] != AI_MAGIC:
                    raise ValueError('COM2 carried non-frame bytes: %r'
                                     % self.buf[:32])
                blen = struct.unpack_from('<I', self.buf, 12)[0]
                total = AI_HDR_SIZE + blen
                if len(self.buf) >= total:
                    f = parse(self.buf[:total])
                    self.buf = self.buf[total:]
                    self.rx += 1
                    return f
            if time.time() >= deadline:
                # The serial tail is the only way to see WHERE the guest was
                # when no frame arrived (boot stage? service crash? slow CI?).
                raise TimeoutError('no complete frame within %ds; guest serial tail: %r'
                                   % (timeout, _tail(SERIAL_LOG, 600)))
            try:
                chunk = self.sock.recv(4096)
            except socket.timeout:
                continue
            if not chunk:
                raise ValueError('COM2 closed by QEMU')
            self.buf += chunk

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass


def fail(msg):
    print('FAIL: ' + msg)
    return 1


def main():
    problems = []

    # Build from CURRENT source: an old binary would prove nothing.
    for target in ('iso', INIT_ELF, SVC_ELF, DISPLAY_ELF):
        r = subprocess.run(['make', 'CC=gcc', 'LD=gcc', target],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        if r.returncode != 0:
            return fail('make %s failed:\n%s'
                        % (target, r.stdout.decode('utf-8', 'replace')[-2000:]))

    for p in (SERIAL_LOG, FAT_IMG):
        if os.path.exists(p):
            os.remove(p)

    # Provision: scratch FAT16 (+ /DISPLAY.ELF and /AI_KEY.BIN via
    # make_fat_image.py), then the launcher and the service.
    subprocess.run(['python3', 'tests/integration/make_fat_image.py', FAT_IMG,
                    '16', '--scratch'], check=True)
    subprocess.run(['mcopy', '-i', FAT_IMG, '-o', INIT_ELF, '::/INIT.ELF'],
                   check=True)
    subprocess.run(['mcopy', '-i', FAT_IMG, '-o', SVC_ELF, '::/AI_SVC.ELF'],
                   check=True)

    print('Booting QEMU (COM1 log: %s, COM2 bridge :%d)...' % (SERIAL_LOG,
                                                               BRIDGE_PORT))
    qemu = subprocess.Popen(
        ['qemu-system-x86_64', '-cdrom', ISO, '-boot', 'd',
         '-drive', 'file=%s,if=ide,index=0,format=raw' % FAT_IMG,
         '-serial', 'file:%s' % SERIAL_LOG,
         '-chardev', 'socket,id=aibr,host=127.0.0.1,port=%d,server=on,wait=off'
                     % BRIDGE_PORT,
         '-serial', 'chardev:aibr',
         # Same rationale as pkg_install_qemu_test.py: pin the CPU model and
         # trace interrupts/resets so an early guest crash is diagnosable.
         '-cpu', 'max',
         '-d', 'int,cpu_reset', '-D', '/tmp/qemu_int_debug.log',
         '-accel', 'tcg', '-display', 'none', '-no-reboot', '-no-shutdown',
         '-m', '256M'],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, cwd=ROOT)

    br = None
    try:
        try:
            br = Bridge(BRIDGE_PORT, qemu=qemu)
        except RuntimeError as exc:
            return fail('%s (serial log tail: %r)'
                        % (exc, _tail(SERIAL_LOG, 400)))

        # ---- handshake: HELLO carries the operator challenge.
        f = br.next_frame()
        if f['kind'] != K_HELLO:
            return fail('first frame kind=%d, expected HELLO' % f['kind'])
        challenge = None
        m = re.search(r'\bchallenge=([0-9]+)\b', str(f['args'][0]))
        if m:
            challenge = int(m.group(1))
        if challenge is None:
            return fail('HELLO published no operator challenge: %r'
                        % (f['args'],))
        n_tools = f['args'][1]
        for _ in range(n_tools):
            t = br.next_frame()
            if t['kind'] != K_TOOLS:
                return fail('expected TOOLS frame, got kind=%d' % t['kind'])
        print('Handshake: %d tools published.' % n_tools)

        seq = 0x4000

        def call(label, opcode, args, want_err=E_OK, want_prefix=None,
                 want_out=None, needs_approval=False):
            nonlocal seq
            action_seq = seq + 1
            approval_seq = seq + 2
            seq = approval_seq
            action = frame(K_ACTION, action_seq, opcode, args)
            if needs_approval:
                token = hmac.new(APPROVAL_KEY,
                                 struct.pack('<Q', challenge) + action,
                                 hashlib.sha256).hexdigest()
                br.send(frame(K_APPROVAL, approval_seq, opcode,
                              (a_u64(action_seq), a_u64(opcode), a_str(token))))
            br.send(action)
            r = br.next_frame()
            if r['kind'] != K_RESULT:
                problems.append('%s: kind=%d, expected RESULT (args=%r)'
                                % (label, r['kind'], r.get('args')))
                return None
            if r['seq'] != action_seq:
                problems.append('%s: seq=0x%X, expected 0x%X'
                                % (label, r['seq'], action_seq))
            err = r['args'][0] if len(r['args']) > 0 else None
            out = r['args'][2] if len(r['args']) > 2 else ''
            if err != want_err:
                problems.append('%s: err=%d, expected %d (out=%r)'
                                % (label, err, want_err, out))
            if want_prefix is not None and not out.startswith(want_prefix):
                problems.append('%s: out=%r, expected prefix %r'
                                % (label, out, want_prefix))
            if want_out is not None and out != want_out:
                problems.append('%s: out=%r, expected %r'
                                % (label, out, want_out))
            print('  %-42s err=%-2d out=%r' % (label, err, out[:72]))
            return {'err': err, 'out': out}

        # ---- the display flow, against the real kernel ----
        # Spawn /DISPLAY.ELF (policy: CAP_BASELINE | CAP_FB) and read its
        # verdict as the REAL exit status process.wait reports. exit=0 means
        # every ring-3 proof held: negotiated list readable, a negotiated mode
        # applied with the fb geometry following, an over-max mode refused,
        # original mode restored.
        sp = call('process.spawn /DISPLAY.ELF', OP_PROC_SPAWN,
                  [a_path('/DISPLAY.ELF')], want_prefix='pid=',
                  needs_approval=True)
        if sp is None:
            return _finish(br, qemu, problems, None)
        pid = int(sp['out'].split('=')[1])
        w = call('process.wait %d' % pid, OP_PROC_WAIT, [a_u64(pid)],
                 want_out='pid=%d exit=0' % pid, needs_approval=True)
        display_rc = None
        if w and re.match(r'pid=\d+ exit=(-?\d+)', w['out']):
            display_rc = int(re.match(r'pid=\d+ exit=(-?\d+)', w['out']).group(1))

        return _finish(br, qemu, problems, display_rc)
    finally:
        if br:
            br.close()
        if qemu.poll() is None:
            qemu.terminate()
            try:
                qemu.wait(timeout=10)
            except subprocess.TimeoutExpired:
                qemu.kill()


def _tail(path, n):
    try:
        with open(path, 'rb') as f:
            return f.read()[-n:]
    except OSError:
        return b''


# Ring-3 exit codes from user/display_test.c — each one names the step that
# disagreed, so a failure here is diagnosable without rerunning the VM.
DISPLAY_EXIT_NAMES = {
    1: 'SYS_DISPLAY_MODES refused',
    2: 'target mode absent from the negotiated list',
    3: 'negotiated mode refused by set-mode',
    4: 'fb geometry did not follow the mode change',
    5: 'original mode not restored',
    6: 'over-max 3000x1600 was NOT refused',
    7: 'no modes negotiated (no dispi) - nothing to prove',
}


def _finish(br, qemu, problems, display_rc):
    br.close()
    if qemu.poll() is None:
        qemu.terminate()
        try:
            qemu.wait(timeout=10)
        except subprocess.TimeoutExpired:
            qemu.kill()

    # Post-run, VM dead: the serial log must show the KERNEL-side evidence —
    # boot-time negotiation, the kernel self-test, and the ring-3 service
    # path — not just the child's own claim.
    try:
        serial = open(SERIAL_LOG, 'r', errors='replace').read()
    except OSError as exc:
        serial = ''
        problems.append('serial log unreadable: %s' % exc)

    def want_snippet(snippet, what):
        if snippet not in serial:
            problems.append('serial log lacks %s (looked for %r)' % (what, snippet))

    want_snippet('[display] dispi present id=0x', 'the Dispi probe result')
    want_snippet('[display] negotiated modes:', 'the boot-time mode negotiation')
    want_snippet('[display] selftest: set mode applied and reported',
                 'the kernel self-test applying a negotiated mode')
    want_snippet('[display] selftest: over-max 3000x1600 rejected',
                 'the kernel self-test refusing an over-max mode')
    want_snippet('[display] selftest: boot mode restored',
                 'the kernel self-test restoring the boot mode')
    want_snippet('[display] svc set-mode 1280x720 -> APPLIED (ring 3)',
                 'the ring-3 mode change through SYS_DISPLAY_SET_MODE')
    want_snippet('[display-test] original mode restored - ALL PROOFS HELD',
                 'the ring-3 payload verdict')
    if 'selftest FAIL' in serial:
        problems.append('kernel display self-test reported a FAIL line')
    if display_rc is not None and display_rc != 0:
        what = DISPLAY_EXIT_NAMES.get(abs(display_rc), 'unknown step')
        problems.append('/DISPLAY.ELF exited %d (%s)' % (display_rc, what))

    print()
    if problems:
        print('FAIL: %d problem(s):' % len(problems))
        for p in problems:
            print('  - ' + p)
        return 1
    print('PASS: display negotiation proven on the real OS — boot-time '
          'hardware-verified mode list, kernel self-test (apply / over-max '
          'refused / restore), and a ring-3 mode change over the user '
          'syscalls a Settings click uses.')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
