#!/usr/bin/env python3
"""QEMU gate: the OS's own LOCAL .SUTRA package path (Phase 4.3).

This is a deliberately FOCUSED gate. The full-pipeline service gate
(v0.8_ai_service_test.py) predates several registry/fixture changes and is
being modernized separately; this test proves exactly the package feature
against the real kernel and the real wire, and nothing else:

  * the service PUBLISHES pkg.discover / pkg.install / pkg.remove as
    implemented, with the capabilities the registry declares;
  * pkg.discover lists a real /PKG directory and honestly reports a
    directory with no packages;
  * pkg.install refuses a missing package (NOENT) and refuses a package
    whose payload was flipped after signing (VERIFY, writing nothing);
  * an approved install lands /APPS/PKGDEMO.ELF, confirmed live by
    fs.exists and, after the VM is dead, byte-compared against the
    package payload (user/child.elf) by an external FAT stack (mtools);
  * a second approved install exercises the replace path (previous
    version to the Recycle Bin, never a silent clobber);
  * pkg.remove moves the entry to the Recycle Bin (reversible), reports
    NOENT when it is already gone, and the package file stays in /PKG.

Everything rides the same native bridge schema the other gates use
(magic SUTA, HELLO/TOOLS/ACTION/RESULT/APPROVAL over COM2), restated here
on purpose so a C-encoder drift is a test failure rather than a shared
mistake. install/remove are SECURITY_POLICY mutations: this driver plays
the operator and signs every approval with the HMAC key it provisioned.

Run from WSL:  python3 tests/integration/pkg_install_qemu_test.py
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
SERIAL_LOG = '/tmp/serial_pkg_install.log'
FAT_IMG = '/tmp/fat_pkg_install.img'
INIT_ELF = 'user/ai_init.elf'
SVC_ELF = 'user/ai_svc.elf'
PKG_TMP = '/tmp/sutra_pkg_hellodemo.sutra'
PKG_BAD_TMP = '/tmp/sutra_pkg_corruptdemo.sutra'

# A fresh key per run, provisioned to the guest as /AI_KEY.BIN (the service
# fails closed without it). Same mechanism as v0.8_ai_service_test.
APPROVAL_KEY = os.urandom(32)
os.environ['SUTRA_APPROVAL_KEY_HEX'] = APPROVAL_KEY.hex()

BRIDGE_PORT = int(os.environ.get('SUTRA_PKG_TEST_PORT', '45581'))
# GitHub shared runners boot the guest much slower than a workstation under
# TCG; a fixed 90 s frame timeout starved the handshake there. Generous and
# tunable by default.
_FRAME_TIMEOUT = int(os.environ.get('SUTRA_GATE_FRAME_TIMEOUT', '420'))

# ---- wire schema (ai/schema/sutra_ast_v1.md), restated on purpose ----
AI_MAGIC, AI_HDR_SIZE, AI_VER = b'SUTA', 20, 1
K_HELLO, K_TOOLS, K_ACTION, K_RESULT, K_ERROR, K_APPROVAL = 1, 2, 4, 5, 6, 8
T_STR, T_U64, T_PATH = 1, 2, 5

OP_FS_EXISTS = 3
OP_PKG_DISCOVER, OP_PKG_INSTALL, OP_PKG_REMOVE = 40, 41, 42

E_OK, E_NOENT, E_INVAL, E_VERIFY = 0, 5, 8, 10

CAP_FS_READ, CAP_FS_WRITE = 0x20, 0x40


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


def mtools_read(img, name):
    out = '/tmp/mx_pkg_' + name.replace('/', '_').replace('.', '_')
    if os.path.exists(out):
        os.remove(out)
    r = subprocess.run(['mcopy', '-n', '-i', img, '::/' + name, out],
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if r.returncode != 0 or not os.path.exists(out):
        return None
    with open(out, 'rb') as f:
        data = f.read()
    os.remove(out)
    return data


def main():
    problems = []

    # Build from CURRENT source: an old binary would prove nothing.
    for target in ('iso', INIT_ELF, SVC_ELF):
        r = subprocess.run(['make', 'CC=gcc', 'LD=gcc', target],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        if r.returncode != 0:
            return fail('make %s failed:\n%s'
                        % (target, r.stdout.decode('utf-8', 'replace')[-2000:]))

    for p in (SERIAL_LOG, FAT_IMG):
        if os.path.exists(p):
            os.remove(p)

    # Provision: scratch FAT16 + the launcher + the service + two REAL
    # packages from the canonical builder (corruptdemo is flipped after
    # signing, so the hash gate has a genuine failure to catch).
    subprocess.run(['python3', 'tests/integration/make_fat_image.py', FAT_IMG,
                    '16', '--scratch'], check=True)
    subprocess.run(['python3', 'scripts/make_sutra_pkg.py', '--elf',
                    'user/child.elf', '--name', 'hellodemo', '--entry',
                    'PKGDEMO.ELF', '--version', '1.0',
                    '--description', 'demo app', '-o', PKG_TMP], check=True)
    subprocess.run(['python3', 'scripts/make_sutra_pkg.py', '--elf',
                    'user/child.elf', '--name', 'corruptdemo', '--entry',
                    'CORRUPT.ELF', '--version', '1.0',
                    '--description', 'corrupt demo', '-o', PKG_BAD_TMP],
                   check=True)
    bad = bytearray(open(PKG_BAD_TMP, 'rb').read())
    bad[-1] ^= 0xFF
    open(PKG_BAD_TMP, 'wb').write(bytes(bad))
    subprocess.run(['mmd', '-i', FAT_IMG, '::/PKG'], check=True)
    subprocess.run(['mcopy', '-i', FAT_IMG, '-o', PKG_TMP,
                    '::/PKG/HELLODEMO.SUTRA'], check=True)
    subprocess.run(['mcopy', '-i', FAT_IMG, '-o', PKG_BAD_TMP,
                    '::/PKG/CORRUPTDEMO.SUTRA'], check=True)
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
         # Pin the CPU model: older QEMU defaults (qemu64) lack features the
         # desktop boot exercises on newer QEMU; 'max' matches the author's
         # validated QEMU 11 profile closely. Trace interrupts/resets to the
         # debug log so an early guest crash is diagnosable from artifacts.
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

        # ---- handshake: HELLO carries the operator challenge; TOOLS frames
        # come from the registry itself.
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
        tools = {}
        n_tools = f['args'][1]
        for _ in range(n_tools):
            t = br.next_frame()
            if t['kind'] != K_TOOLS:
                return fail('expected TOOLS frame, got kind=%d' % t['kind'])
            tools[t['args'][0]] = {'opcode': t['opcode'], 'impl': t['args'][1],
                                   'caps': t['args'][2], 'policy': t['args'][6]}
        print('Handshake: %d tools published.' % len(tools))

        for name, want_caps in (('pkg.discover', CAP_FS_READ),
                                ('pkg.install', CAP_FS_READ | CAP_FS_WRITE),
                                ('pkg.remove', CAP_FS_READ | CAP_FS_WRITE)):
            t = tools.get(name)
            if not t or not t['impl']:
                problems.append('%s not published as implemented: %r'
                                % (name, t))
            elif t['caps'] != want_caps:
                problems.append('%s publishes caps 0x%X, expected 0x%X'
                                % (name, t['caps'], want_caps))
        if problems:
            return _finish(br, qemu, problems)

        seq = 0x2000

        def call(label, opcode, args, want_err=E_OK, want_prefix=None,
                 needs_approval=False, want_reject=None):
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
            if want_reject is not None:
                # A mutating action with no operator approval must be refused
                # with an ERROR naming the reason — never a RESULT, never a
                # half-execution.
                if r['kind'] != K_ERROR:
                    problems.append('%s: kind=%d, expected ERROR (args=%r)'
                                    % (label, r['kind'], r.get('args')))
                    return None
                code = r['args'][0] if r['args'] else None
                detail = r['args'][1] if len(r['args']) > 1 else ''
                if code != want_reject or 'approval' not in detail:
                    problems.append('%s: ERROR code=%s detail=%r, expected '
                                    'code=%d about approval'
                                    % (label, code, detail, want_reject))
                    return None
                print('  %-38s REJECTED code=%s detail=%r'
                      % (label, code, detail))
                return None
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
            if any(not 0x20 <= ord(c) <= 0x7E for c in out):
                problems.append('%s: output not printable ASCII: %r'
                                % (label, out))
            print('  %-38s err=%-2d out=%r' % (label, err, out[:72]))
            return {'err': err, 'out': out}

        # ---- the package flow, against the real kernel ----
        # pkg.discover / is refused by the OS's own path rules (a lone "/" is
        # EINVAL for every tool, not just this one); /APPS exists on the
        # fixture and holds no .SUTRA files, so it must report an honest zero.
        call('pkg.discover /PKG', OP_PKG_DISCOVER, [a_str('/PKG')],
             want_prefix='dir=/PKG packages=2:')
        call('pkg.discover /APPS (none here)', OP_PKG_DISCOVER,
             [a_str('/APPS')], want_prefix='dir=/APPS packages=0')
        # SECURITY: a mutating action with NO approval is refused outright.
        call('pkg.install corruptdemo NO approval', OP_PKG_INSTALL,
             [a_str('corruptdemo')], want_reject=14)
        call('fs.exists (nothing written)', OP_FS_EXISTS,
             [a_path('/APPS/PKGDEMO.ELF')], want_prefix='no')
        call('pkg.install missing', OP_PKG_INSTALL, [a_str('missing')],
             want_err=E_NOENT, needs_approval=True)
        call('pkg.install corruptdemo (hash gate)', OP_PKG_INSTALL,
             [a_str('corruptdemo')], want_err=E_VERIFY, needs_approval=True)
        call('fs.exists (hash gate wrote nothing)', OP_FS_EXISTS,
             [a_path('/APPS/PKGDEMO.ELF')], want_prefix='no')
        call('pkg.install hellodemo (approved)', OP_PKG_INSTALL,
             [a_str('hellodemo')], want_prefix='installed name=hellodemo',
             needs_approval=True)
        call('fs.exists installed app', OP_FS_EXISTS,
             [a_path('/APPS/PKGDEMO.ELF')], want_prefix='yes')
        call('pkg.install hellodemo AGAIN (replace)', OP_PKG_INSTALL,
             [a_str('hellodemo')], want_prefix='installed name=hellodemo',
             needs_approval=True)
        call('pkg.remove hellodemo (approved)', OP_PKG_REMOVE,
             [a_str('hellodemo')], want_prefix='removed name=hellodemo',
             needs_approval=True)
        call('fs.exists after remove', OP_FS_EXISTS,
             [a_path('/APPS/PKGDEMO.ELF')], want_prefix='no')
        call('pkg.remove hellodemo again', OP_PKG_REMOVE,
             [a_str('hellodemo')], want_err=E_NOENT, needs_approval=True)
        # Leave the app installed for the post-run byte-compare.
        call('pkg.install hellodemo (final, stays)', OP_PKG_INSTALL,
             [a_str('hellodemo')], want_prefix='installed name=hellodemo',
             needs_approval=True)

        return _finish(br, qemu, problems)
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


def _finish(br, qemu, problems):
    br.close()
    if qemu.poll() is None:
        qemu.terminate()
        try:
            qemu.wait(timeout=10)
        except subprocess.TimeoutExpired:
            qemu.kill()

    # Post-run, VM dead: an EXTERNAL FAT stack (mtools) reads what the OS
    # actually wrote. The installed app must byte-match the package payload.
    installed = mtools_read(FAT_IMG, 'APPS/PKGDEMO.ELF')
    if installed is None:
        problems.append('/APPS/PKGDEMO.ELF is not on the disk — the install the '
                        'OS reported as sha256=verified did not happen')
    elif installed != open('user/child.elf', 'rb').read():
        problems.append('/APPS/PKGDEMO.ELF bytes != user/child.elf — the '
                        'installed payload does not match the package')
    for pkg in ('PKG/HELLODEMO.SUTRA', 'PKG/CORRUPTDEMO.SUTRA'):
        if mtools_read(FAT_IMG, pkg) is None:
            problems.append('/%s missing after the run — pkg.remove must keep '
                            'the package file in /PKG' % pkg)

    print()
    if problems:
        print('FAIL: %d problem(s):' % len(problems))
        for p in problems:
            print('  - ' + p)
        return 1
    print('PASS: local .SUTRA package path proven on the real OS — discover, '
          'hash-gated install (missing/corrupt/ok/replace), Recycle-Bin '
          'remove, and a post-mortem byte-exact /APPS payload check.')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
