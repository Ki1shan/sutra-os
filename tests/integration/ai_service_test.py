#!/usr/bin/env python3
"""
tests/integration/v0.8_ai_service_test.py — Phase 7 step-5 QEMU exit criterion:
the SUTRA AI Service.

Proves, in real QEMU, with a real ring-3 service holding real policy-derived
capabilities, that the whole OS half of the Phase 7 pipeline is genuine:

    schema frame from the host  ->  AST decode  ->  tool-registry validation
      ->  real handler  ->  real syscall  ->  real kernel  ->  real result
      ->  re-observation  ->  RESULT/ERROR frame back to the host

Specifically:
  * the service PUBLISHES its tool list from the registry itself (1 HELLO + one
    TOOLS frame per entry), including which tools are honestly unimplemented, what
    capabilities each declares, and the result contract each one commits to — its
    output shape, its real failure set, and (for anything that can change the
    machine) the tool that independently confirms the change. The host learns the
    OS's abilities from the OS, not from a hand-written list on this side, and every
    real result below is then measured against that published contract;
  * seven malformed / illegal frames are REJECTED with the real reason (bad CRC,
    unknown opcode, wrong argument count, wrong argument type, non-printable
    payload, and a non-ACTION kind) and none of them executes anything;
  * real tools run and report real outcomes: fs.exists yes/no, fs.read returning
    KEEP.TXT's actual bytes (with the real non-ASCII substitution note), fs.write
    creating a file and reporting "verified by re-read", a SECOND fs.write to the
    same name refused with the FAT16 create-only truth (AI_E_EXISTS), the Phase 6
    observation and context tools reporting real counters, SUTRA Vision reporting the
    real framebuffer, and process.spawn/process.wait starting a real child and reading
    back its real exit status (42, chosen by user/child.c, not by this test);
  * EVERY tool the OS published as interface-only is then called, well formed, with
    argument types taken from that tool's own published argspec — so the frame is one
    the validator has no reason to refuse and the AI_E_NOT_IMPLEMENTED can only have
    come from the handler. Each must return that code and NO output. The set comes
    from the registry, so a new interface-only row is exercised as soon as it is
    published;
  * the two SELF-KNOWLEDGE tools report measured state, cross-checked against facts
    this test obtained elsewhere: workspace.list must list the file fs.write created
    earlier in the SAME session (a stale listing therefore fails), and
    system.inspect must show the child under the pid process.spawn returned, holding
    exactly CAP_BASELINE — the Phase 5 no-escalation intersection, observed through
    a third syscall rather than restated from the grant;
  * the PROJECT tools report a project SUTRA knows nothing about: this test writes
    /SUTRA.PRJ before boot and project.detect/project.deps must return exactly what
    that file declares, quoted as declared_*, with the key it was never given absent
    and the key the OS does not understand ignored (§4). The lines are shaped to
    break a careless parser — see PRJ_DATA. Not exercised by any gate: the wording
    for a workspace with NO manifest at all, which needs an image without the file;
  * the file the AI created is then extracted from the FAT16 image with mtools
    AFTER the VM is gone and compared byte-for-byte — the one check the guest
    cannot influence;
  * and the child the model spawned must have handed every physical page back: the
    PMM free-page count the kernel printed before sys_spawn allocated its frames
    must equal the one it printed after reap_process freed them, matched PER PID so
    the never-reaped boot processes cannot mask a leak in the AI path.

What it deliberately does NOT claim: that a model ran. The host end of the bridge
here is a TEST DRIVER that emits hand-built schema frames. No inference happens, no
model output is simulated, and nothing in this test would look different if a model
were attached later — which is the point: the service does not care what is on the
far side of the wire.

Setup: a scratch FAT16 image (SCRATCH.TAG write authorization + KEEP.TXT), with
INIT.ELF <- user/ai_init.elf (the launcher, so the service is SPAWNED and gets
policy caps) and AI_SVC.ELF <- user/ai_svc.elf. COM1 -> log file, COM2 -> TCP
socket this script drives.
"""

import os
import re
import socket
import struct
import subprocess
import sys
import time
import zlib

ISO        = 'build/buddy-os.iso'
SERIAL_LOG = '/tmp/serial_v08_ai_svc.log'
FAT_IMG    = '/tmp/fat_v08_ai_svc.img'
INIT_ELF   = 'user/ai_init.elf'          # -> INIT.ELF (launcher, CAP_ALL)
SVC_ELF    = 'user/ai_svc.elf'           # -> AI_SVC.ELF (policy caps)
PRJ_TMP    = '/tmp/sutra_v08_ai_svc.prj'  # staging for ::/SUTRA.PRJ (see PRJ_DATA)

BRIDGE_PORT = int(os.environ.get('SUTRA_AI_SVC_PORT', '45573'))

# ---- schema (ai/schema/sutra_ast_v1.md); restated here on purpose so a drift in
# ---- the C encoder is a test failure rather than a shared mistake.
AI_MAGIC    = b'SUTA'
AI_HDR_SIZE = 20
AI_VER      = 1
K_HELLO, K_TOOLS, K_REQUEST, K_ACTION, K_RESULT, K_ERROR, K_CANCEL = 1, 2, 3, 4, 5, 6, 7
T_STR, T_U64, T_I64, T_BOOL, T_PATH = 1, 2, 3, 4, 5

# Tool opcodes (user/ai_tools.h).
OP_FS_READ, OP_FS_WRITE, OP_FS_EXISTS, OP_WS_LIST = 1, 2, 3, 4
OP_SYS_OBSERVE, OP_SYS_INSPECT, OP_SYS_SCREEN, OP_SYS_CONTEXT = 10, 11, 12, 13
OP_PROC_SPAWN, OP_PROC_WAIT = 20, 21
OP_PROJ_DETECT, OP_PROJ_DEPS = 60, 61
# The interface-only opcodes are deliberately NOT listed: those calls are built from
# the opcode and argspec the OS published, so the registry decides what gets exercised.

# Error taxonomy (user/ai_tools.h).
E_OK, E_NOT_IMPLEMENTED, E_UNSUPPORTED, E_DENIED, E_IO = 0, 1, 2, 3, 4
E_NOENT, E_EXISTS, E_BUSY, E_INVAL, E_NOSPC, E_VERIFY = 5, 6, 7, 8, 9, 10
E_NAME = {E_OK: 'ok', E_NOT_IMPLEMENTED: 'not_implemented', E_UNSUPPORTED: 'unsupported',
          E_DENIED: 'denied', E_IO: 'io', E_NOENT: 'noent', E_EXISTS: 'exists',
          E_BUSY: 'busy', E_INVAL: 'inval', E_NOSPC: 'nospc', E_VERIFY: 'verify'}

# Declared output shapes and the contract-word bit layout (user/ai_tools.h and
# ai/schema/sutra_ast_v1.md §3.1) — restated here, like the rest of the schema, so a
# repacking on the C side fails this test instead of being read back wrongly.
OUT_NONE, OUT_TEXT, OUT_KV = 0, 1, 2
CW_VERIFY_SHIFT, CW_VERIFY_MASK = 0, 0xFFFF
CW_OUT_SHIFT, CW_OUT_MASK = 16, 0xFF
CW_ERR_SHIFT, CW_ERR_MASK = 24, 0xFFFFFFFF

# Capability bits (kernel/security/capability.h) — independent restatement.
CAP_CONSOLE, CAP_PROC, CAP_FB, CAP_IPC = 1 << 0, 1 << 1, 1 << 2, 1 << 3
CAP_OBS, CAP_FS_READ, CAP_FS_WRITE, CAP_AI = 1 << 4, 1 << 5, 1 << 6, 1 << 7

# The two capability sets system.inspect must report back as raw numbers, derived
# here from the bits above and from the Phase 5 policy table — never copied from the
# guest's output. CAP_BASELINE is what an unlisted path gets; SVC_CAPS is the
# /AI_SVC.ELF policy row. The service holding 0xFF is the DOCUMENTED Phase 5 finding
# that it effectively receives every capability bit that currently exists; pinning it
# here means that fact cannot quietly change without this test saying so.
CAP_BASELINE = CAP_CONSOLE | CAP_IPC | CAP_OBS | CAP_FS_READ
SVC_CAPS     = CAP_BASELINE | CAP_AI | CAP_FS_WRITE | CAP_PROC | CAP_FB

# What the registry must claim it can really do. Stated HERE, so if ai_tools.c ever
# marked a web/package tool implemented, this test fails instead of believing it.
EXPECT_IMPLEMENTED = {
    'fs.read', 'fs.write', 'fs.exists', 'workspace.list',
    'system.observe', 'system.inspect', 'system.screen', 'system.context',
    'process.spawn', 'process.wait',
    'project.detect', 'project.deps',
}
EXPECT_CAPS = {
    'fs.read':        CAP_FS_READ,
    'fs.write':       CAP_FS_READ | CAP_FS_WRITE,
    'fs.exists':      CAP_FS_READ,
    'workspace.list': CAP_FS_READ,
    'system.observe': CAP_OBS,
    'system.inspect': CAP_OBS,
    'system.context': CAP_OBS,
    'system.screen':  CAP_FB,
    'process.spawn':  CAP_PROC,
    'process.wait':   CAP_PROC,
    'project.detect': CAP_FS_READ,
    'project.deps':   CAP_FS_READ,
}

# The argument shape each tool must PUBLISH (ai_argspec(), 5th TOOLS argument).
# Restated independently, for every entry, because this is the schema the model is
# told and the validator enforces: if the two ever disagree the prompt would ask for
# frames the OS refuses. '-' means the tool takes no arguments.
EXPECT_ARGSPEC = {
    'fs.read': 'path,u64',   'fs.write': 'path,str',  'fs.exists': 'path',
    'workspace.list': '-',   'system.observe': 'u64', 'system.inspect': '-',
    'system.screen': '-',    'system.context': '-',   'process.spawn': 'path',
    'process.wait': 'u64',   'web.search': 'str',     'web.fetch': 'str',
    'web.read': 'str',       'pkg.discover': 'str',   'pkg.install': 'str',
    'pkg.remove': 'str',     'build.invoke': 'str',   'test.run': 'str',
    'project.detect': '-',   'project.deps': '-',     'process.terminate': 'u64',
}

# The RESULT CONTRACT each tool must publish (6th TOOLS argument, ai_contract_word());
# the 7th argument carries packed mutation/resource policy:
# what its output looks like, which tool independently confirms a change it makes, and
# which failures are real for it. Only the entries the model's behaviour depends on are
# pinned by name; the general invariants every row must satisfy are checked separately
# below, because those must hold for tools this table does not mention.
#   (out_shape, verifying tool or '', failure codes that MUST be declared)
EXPECT_CONTRACT = {
    'fs.read':        (OUT_TEXT, '',               {E_NOENT, E_IO, E_INVAL}),
    'fs.write':       (OUT_TEXT, 'fs.read',        {E_EXISTS, E_VERIFY, E_NOSPC}),
    'fs.exists':      (OUT_TEXT, '',               {E_INVAL}),
    'workspace.list': (OUT_KV,   '',               {E_INVAL}),
    # system.observe declares INVAL and NOT denied: sys_obs_poll()'s only negative is
    # an ambiguous -1, so the handler must not name a cause it cannot know.
    'system.observe': (OUT_KV,   '',               {E_INVAL}),
    'system.inspect': (OUT_KV,   '',               {E_INVAL}),
    'system.context': (OUT_KV,   '',               {E_INVAL}),
    'system.screen':  (OUT_TEXT, '',               {E_INVAL}),
    'process.spawn':  (OUT_KV,   'system.inspect', {E_NOENT, E_INVAL}),
    # process.wait REAPS the child, so it changes the process table too and must
    # publish how that change can be confirmed.
    'process.wait':   (OUT_KV,   'system.inspect', {E_NOENT, E_INVAL}),
}
# A tool that can change the machine must publish HOW to confirm the change (R11: never
# claim success without an independent observation).
MUTATING_CAPS = CAP_FS_WRITE | CAP_PROC

# Fixture facts (tests/integration/make_fat_image.py + user/child.c).
KEEP_DATA    = b'pre-existing file the G-E writer must not clobber\n'
CHILD_EXIT   = 42
AI_OUT_PATH  = '/AIOUT.TXT'
AI_OUT_TEXT  = 'SUTRA AI wrote this through the tool registry.'
# 250 printable bytes: past READ_TEXT_MAX (200), so reading it back needs two windows.
# Written at runtime (one <=255B fs.write) so no fixture/WS_MUST_LIST change is needed.
PAGE_PATH    = '/PAGE.TXT'
PAGE_DATA    = bytes((0x20 + (i % 0x5F)) for i in range(250))  # 0x20..0x7E, all printable

# workspace.list must find these, and each is known for an INDEPENDENT reason: the
# fixture generator copies SCRATCH.TAG / KEEP.TXT / CHILD.ELF, main() copies
# AI_SVC.ELF, and AIOUT.TXT is created by THIS session a few calls earlier — which is
# the point of including it. A listing that misses the file the AI just wrote is a
# stale picture of the disk, not a reading of it.
WS_MUST_LIST     = {'SCRATCH.TAG', 'KEEP.TXT', 'CHILD.ELF', 'AI_SVC.ELF', 'AIOUT.TXT',
                    'SUTRA.PRJ'}
# EVIL.TXT is the file a REJECTED frame tried to create; NOPE.TXT never existed. A
# listing that shows either would be inventing filesystem state.
WS_MUST_NOT_LIST = {'EVIL.TXT', 'NOPE.TXT'}

# The state words user/ai_exec.c's state_tag() may emit. '?' is its own "a state this
# build does not know" marker: honest, but it must never appear for a real process.
INSPECT_STATES = {'new', 'run', 'ready', 'blocked', 'zombie'}

# /SUTRA.PRJ is the manifest a PROJECT writes for ITSELF, and it is the whole of
# SUTRA's software-engineering knowledge (§4): no build system, package manager or
# language is named anywhere in the OS. So this fixture is written HERE, by the test,
# and the OS must report exactly what it says and nothing else. The lines are chosen
# to break a careless parser and to make invention visible:
#   - `names=` comes FIRST and must not answer a query for `name` (prefix, not key);
#   - the deps value contains '=' characters, which must not be read as a new key;
#   - `type=` has trailing blanks that are not part of what the project declared;
#   - there is NO `test=` line, so declared_test must be absent rather than guessed;
#   - `note=` is a key the OS does not know: it must be ignored, not echoed.
PRJ_PATH  = '/SUTRA.PRJ'
PRJ_NAME  = 'demo workspace'
PRJ_TYPE  = 'freestanding-c'
PRJ_BUILD = '/CHILD.ELF'
PRJ_DEPS  = 'libfoo=1.2 libbar=0.9'
PRJ_DATA  = ('names=NOT the project name\r\n'
             'name=' + PRJ_NAME + '\n'
             'type=' + PRJ_TYPE + '   \n'
             'build=' + PRJ_BUILD + '\n'
             'deps=' + PRJ_DEPS + '\t\n'
             'note=nothing in the OS reads this key\n')

def _rm(path):
    try:
        os.unlink(path)
    except FileNotFoundError:
        pass


def fail(msg):
    print('FAIL: ' + msg)
    return 1


# ---- frame codec (independent of the C implementation) -----------------------

def a_str(s, t=T_STR):
    b = s.encode('ascii')
    return struct.pack('<HH', t, len(b)) + b


def a_path(s):
    return a_str(s, T_PATH)


def a_u64(v):
    return struct.pack('<HH', T_U64, 8) + struct.pack('<Q', v)


def frame(kind, seq, opcode, args=(), crc_ok=True):
    body = struct.pack('<HH', opcode, len(args)) + b''.join(args)
    crc = zlib.crc32(body) & 0xFFFFFFFF
    if not crc_ok:
        crc ^= 0xFFFFFFFF               # a real, deliberate CRC failure
    return AI_MAGIC + struct.pack('<HHIII', AI_VER, kind, seq, len(body), crc) + body


def parse(buf):
    """Decode one frame. Returns a dict; raises ValueError on anything malformed —
    the guest is not allowed to send us garbage, and silence about garbage would be
    the same lie this whole phase is about avoiding."""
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
        elif t == T_I64:
            args.append(struct.unpack('<q', payload)[0])
        else:
            args.append(payload[0] if payload else 0)
    if off != blen:
        raise ValueError('trailing bytes in body')
    return {'kind': kind, 'seq': seq, 'opcode': opcode, 'args': args}

class Bridge:
    """The host end of COM2: a blocking frame reader/writer. QEMU listens, we
    connect. Every byte on this wire must be part of a frame — the kernel bridge
    carries nothing else — so a partial or non-magic buffer is a real failure."""

    def __init__(self, port, connect_timeout=40):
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
        self.buf = b''
        self.rx_frames = 0
        self.tx_frames = 0

    def send(self, data):
        self.sock.sendall(data)
        self.tx_frames += 1

    def next_frame(self, timeout=90):
        """Read exactly one whole frame, or raise TimeoutError."""
        deadline = time.time() + timeout
        while True:
            if len(self.buf) >= AI_HDR_SIZE:
                if self.buf[:4] != AI_MAGIC:
                    raise ValueError('COM2 carried non-frame bytes: %r' % self.buf[:32])
                blen = struct.unpack_from('<I', self.buf, 12)[0]
                if blen > 4096:
                    raise ValueError('frame claims a %d-byte body' % blen)
                total = AI_HDR_SIZE + blen
                if len(self.buf) >= total:
                    f = parse(self.buf[:total])
                    self.buf = self.buf[total:]
                    self.rx_frames += 1
                    return f
            if time.time() >= deadline:
                raise TimeoutError('no complete frame within %ds (have %d byte(s))'
                                   % (timeout, len(self.buf)))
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

class Session:
    """The TEST DRIVER. Emits hand-built schema frames and checks the real replies.
    It is not a model and does not pretend to be one."""

    def __init__(self, br, tools=None):
        self.br = br
        self.seq = 0x1000
        self.problems = []
        # Opcode -> the contract the OS published for that tool, so every real result
        # below is measured against the OS's own declaration rather than only against
        # this test's expectations.
        self.by_op = {t['opcode']: (n, t) for n, t in (tools or {}).items()}
        self.contract_checked = 0

    def _send(self, kind, opcode, args, crc_ok=True):
        self.seq += 1
        self.br.send(frame(kind, self.seq, opcode, args, crc_ok))
        return self.seq

    def _reply(self, label, kind, opcode, args, want_kind, crc_ok=True, want_seq=None):
        sent = self._send(kind, opcode, args, crc_ok)
        try:
            r = self.br.next_frame()
        except (TimeoutError, ValueError) as exc:
            self.problems.append('%s: no valid reply (%s)' % (label, exc))
            return None
        if r['kind'] != want_kind:
            self.problems.append('%s: reply kind=%d, expected %d (args=%r)'
                                 % (label, r['kind'], want_kind, r['args']))
            return None
        expect_seq = sent if want_seq is None else want_seq
        if r['seq'] != expect_seq:
            self.problems.append('%s: reply seq=0x%X, expected 0x%X'
                                 % (label, r['seq'], expect_seq))
        return r

    def refused(self, label, rej, kind=K_ACTION, opcode=0, args=(), crc_ok=True,
                want_seq=None):
        """An illegal frame must come back as a real ERROR naming the real reason."""
        r = self._reply(label, kind, opcode, args, K_ERROR, crc_ok, want_seq)
        if r is None:
            return None
        if len(r['args']) != 2 or r['args'][1] != rej:
            self.problems.append('%s: refused as %r, expected %r'
                                 % (label, r['args'], rej))
        print('  refused %-26s -> %-8s (rej=%s)' % (label, r['args'][1], r['args'][0]))
        return r

    def call(self, label, opcode, args, want_err=E_OK, want_out=None, want_prefix=None):
        r = self._reply(label, K_ACTION, opcode, args, K_RESULT)
        if r is None:
            return None
        if r['opcode'] != opcode:
            self.problems.append('%s: reply opcode=%d, expected %d'
                                 % (label, r['opcode'], opcode))
        err, delta = r['args'][0], r['args'][1]
        out = r['args'][2] if len(r['args']) > 2 else ''
        if err != want_err:
            self.problems.append('%s: err=%d, expected %d (out=%r)'
                                 % (label, err, want_err, out))
        if want_out is not None and out != want_out:
            self.problems.append('%s: out=%r, expected %r' % (label, out, want_out))
        if want_prefix is not None and not out.startswith(want_prefix):
            self.problems.append('%s: out=%r, expected it to start with %r'
                                 % (label, out, want_prefix))
        self.check_contract(label, opcode, err, out)
        print('  %-34s err=%-2d obs_delta=%-3d out=%r' % (label, err, delta, out))
        return {'err': err, 'delta': delta, 'out': out}

    def check_contract(self, label, opcode, err, out):
        """Every real result must satisfy the contract the OS itself published for that
        tool. The service enforces this on its own results too (ai_result_contract_ok);
        this is the same rule applied from outside, over the wire, so a service that
        stopped enforcing it would still be caught here."""
        if opcode not in self.by_op:
            return
        name, t = self.by_op[opcode]
        self.contract_checked += 1
        if err != E_OK and not t['errs'] & (1 << err):
            self.problems.append('%s: %s returned %s, which it does not declare '
                                 '(declares %s)'
                                 % (label, name, E_NAME.get(err, err), errs_of(t['errs'])))
        if any(not (0x20 <= ord(c) <= 0x7E or ord(c) in (0x09, 0x0A)) for c in out):
            self.problems.append('%s: output has a byte outside printable ASCII+\\t\\n: %r'
                                 % (label, out))
        if t['out'] == OUT_NONE and out:
            self.problems.append('%s: %s declares no output but returned %r'
                                 % (label, name, out))
        if t['out'] == OUT_KV:
            head = out.split(' ')[0] if out else ''
            if err == E_OK and ('=' not in head or head.startswith('=')):
                self.problems.append('%s: %s declares key=value output but returned %r'
                                     % (label, name, out))

def handshake(br, problems):
    """Read HELLO + every TOOLS frame. The tool list comes from the OS."""
    f = br.next_frame()
    if f['kind'] != K_HELLO:
        problems.append('first frame was kind=%d, expected HELLO' % f['kind'])
        return None, {}
    if len(f['args']) != 2 or not isinstance(f['args'][0], str):
        problems.append('HELLO args are %r, expected [schema-id, n_tools]' % (f['args'],))
        return None, {}
    schema_id, n_tools = f['args'][0], f['args'][1]
    tools = {}
    for i in range(n_tools):
        t = br.next_frame()
        if t['kind'] != K_TOOLS:
            problems.append('tool frame %d was kind=%d, expected TOOLS' % (i, t['kind']))
            break
        if len(t['args']) != 7:
            problems.append('TOOLS args are %r' % (t['args'],))
            break
        cw = t['args'][5]
        tools[t['args'][0]] = {'opcode': t['opcode'], 'impl': t['args'][1],
                               'caps': t['args'][2], 'summary': t['args'][3],
                               'argspec': t['args'][4],
                               'policy': t['args'][6],
                               'out': (cw >> CW_OUT_SHIFT) & CW_OUT_MASK,
                               'verify': (cw >> CW_VERIFY_SHIFT) & CW_VERIFY_MASK,
                               'errs': (cw >> CW_ERR_SHIFT) & CW_ERR_MASK}
    if len(tools) != n_tools:
        problems.append('HELLO announced %d tools, %d TOOLS frames arrived'
                        % (n_tools, len(tools)))
    return schema_id, tools


def check_published_registry(tools, problems):
    """The published list must match what this test independently expects the OS to
    be able to do — including the tools it must admit it CANNOT do."""
    impl = {n for n, t in tools.items() if t['impl']}
    if impl != EXPECT_IMPLEMENTED:
        problems.append('published implemented set %s != expected %s'
                        % (sorted(impl), sorted(EXPECT_IMPLEMENTED)))
    for name, caps in EXPECT_CAPS.items():
        if name not in tools:
            problems.append('registry did not publish %s' % name)
        elif tools[name]['caps'] != caps:
            problems.append('%s declares caps 0x%X, expected 0x%X'
                            % (name, tools[name]['caps'], caps))
    for name, t in tools.items():
        if not t['impl'] and 'navailable' not in t['summary']:
            problems.append('%s is unimplemented but its summary does not say so: %r'
                            % (name, t['summary']))
    if set(tools) != set(EXPECT_ARGSPEC):
        problems.append('published tool names %s != expected %s'
                        % (sorted(tools), sorted(EXPECT_ARGSPEC)))
    for name, spec in EXPECT_ARGSPEC.items():
        got = tools.get(name, {}).get('argspec')
        if got != spec:
            problems.append('%s publishes argspec %r, expected %r' % (name, got, spec))
    check_published_contracts(tools, problems)


def errs_of(mask):
    return sorted(E_NAME.get(b, 'code%d' % b) for b in range(1, 32) if mask & (1 << b))


def check_published_contracts(tools, problems):
    """The result contract must be declared for every tool, and it must be honest: an
    unimplemented tool may promise nothing, an implemented one may not promise
    infallibility, and anything that can change the machine must name the tool that
    confirms the change. This is the OS's own declaration, read back off the wire."""
    by_op = {t['opcode']: n for n, t in tools.items()}
    for name, t in sorted(tools.items()):
        errs, out, ver = t['errs'], t['out'], t['verify']
        if errs & (1 << E_OK):
            problems.append('%s declares AI_E_OK as a failure mode' % name)
        if out not in (OUT_NONE, OUT_TEXT, OUT_KV):
            problems.append('%s declares output shape %d, which is not defined'
                            % (name, out))
        if not t['impl']:
            # An honest "cannot do this" promises exactly one outcome and no output.
            if errs != (1 << E_NOT_IMPLEMENTED) or out != OUT_NONE or ver != 0:
                problems.append('unimplemented %s declares out=%d verify=%d errs=%s — it '
                                'can only ever return NOT_IMPLEMENTED and no output'
                                % (name, out, ver, errs_of(errs)))
            continue
        if out == OUT_NONE:
            problems.append('%s is implemented but declares it returns nothing' % name)
        if errs & (1 << E_NOT_IMPLEMENTED):
            problems.append('%s is implemented yet declares NOT_IMPLEMENTED' % name)
        if not errs & (1 << E_INVAL):
            problems.append('%s declares no INVAL — every handler can be given bad '
                            'arguments (declares %s)' % (name, errs_of(errs)))
        if t['caps'] & MUTATING_CAPS and ver == 0:
            problems.append('%s can change the machine (caps 0x%X) but publishes no '
                            'verifying tool' % (name, t['caps']))
        if ver:
            vname = by_op.get(ver)
            if vname is None:
                problems.append('%s says verify with opcode %d, which the registry does '
                                'not publish' % (name, ver))
            elif vname == name:
                problems.append('%s names itself as its own verification' % name)
            elif not tools[vname]['impl']:
                problems.append('%s must be confirmed with %s, which is unimplemented'
                                % (name, vname))
            elif tools[vname]['caps'] & MUTATING_CAPS:
                problems.append('%s says confirm with %s, which itself changes the '
                                'machine' % (name, vname))
    for name, (out, vname, need) in EXPECT_CONTRACT.items():
        t = tools.get(name)
        if not t:
            continue                      # already reported as a missing tool
        if t['out'] != out:
            problems.append('%s publishes output shape %d, expected %d'
                            % (name, t['out'], out))
        got_v = by_op.get(t['verify'], '') if t['verify'] else ''
        if got_v != vname:
            problems.append('%s publishes verify=%r, expected %r' % (name, got_v, vname))
        missing = {e for e in need if not t['errs'] & (1 << e)}
        if missing:
            problems.append('%s does not declare %s among its failures (declares %s)'
                            % (name, sorted(E_NAME[e] for e in missing),
                               errs_of(t['errs'])))


def expected_fs_read(data, offset=0):
    """Recompute ai_h_fs_read's windowed contract: from OFFSET, emit up to
    READ_TEXT_MAX bytes (printable ASCII + \\t/\\n pass through, every other byte
    becomes '.'), then the machine-readable '[bytes OFF..END of TOTAL]' note
    (END==TOTAL means fully read) with the real substitution count. Advancing
    OFFSET until END==TOTAL is how a caller pages a file past one window."""
    READ_TEXT_MAX = 200
    total = len(data)
    off = min(offset, total)
    window = min(total - off, READ_TEXT_MAX)
    end = off + window
    chunk = data[off:end]
    ok = lambda c: 0x20 <= c <= 0x7E or c in (0x09, 0x0A)
    text = ''.join(chr(c) if ok(c) else '.' for c in chunk)
    subst = sum(1 for c in chunk if not ok(c))
    if total == 0:
        text += "(empty file)"
    elif window == 0:
        text += "(no bytes at that offset)"
    text += " [bytes %d..%d of %d" % (off, end, total)
    if subst:
        text += ", %d non-ascii as '.'" % subst
    text += "]"
    return text

def drive(br, tools):
    """The whole conversation, in order. Returns (session, notes)."""
    s = Session(br, tools)
    notes = {}

    # ---- illegal frames: each must come back as ERROR naming the REAL reason, and
    # ---- none of them may execute anything (proved afterwards by the fs state).
    s.refused('bad CRC', 'crc', opcode=OP_FS_EXISTS, args=[a_path('/KEEP.TXT')],
              crc_ok=False, want_seq=0)
    s.refused('non-printable payload', 'nonascii', opcode=OP_FS_WRITE,
              args=[a_path('/EVIL.TXT'), a_str('a\x01b')], want_seq=0)
    s.refused('unknown opcode 999', 'opcode', opcode=999)
    s.refused('fs.read with 1 arg', 'argc', opcode=OP_FS_READ, args=[a_path('/KEEP.TXT')])
    s.refused('fs.exists STR not PATH', 'argtype', opcode=OP_FS_EXISTS,
              args=[a_str('/KEEP.TXT')])
    s.refused('kind=RESULT not ACTION', 'kind', kind=K_RESULT, opcode=OP_FS_EXISTS,
              args=[a_path('/KEEP.TXT')])

    # ---- real tools, real kernel, real outcomes ----
    s.call('fs.exists /KEEP.TXT', OP_FS_EXISTS, [a_path('/KEEP.TXT')], want_out='yes')
    s.call('fs.exists /NOPE.TXT', OP_FS_EXISTS, [a_path('/NOPE.TXT')], want_out='no')
    s.call('fs.exists /EVIL.TXT', OP_FS_EXISTS, [a_path('/EVIL.TXT')], want_out='no')
    # offset 0: the whole 49-byte file in one window. KEEP_DATA ends in '\n', so this
    # also proves a real newline survives handler -> ai_encode -> the wire (item 1a/1c).
    s.call('fs.read /KEEP.TXT @0', OP_FS_READ, [a_path('/KEEP.TXT'), a_u64(0)],
           want_out=expected_fs_read(KEEP_DATA, 0))
    # offset past EOF: honest '(no bytes at that offset) [bytes 49..49 of 49]'.
    s.call('fs.read /KEEP.TXT @64', OP_FS_READ, [a_path('/KEEP.TXT'), a_u64(64)],
           want_out=expected_fs_read(KEEP_DATA, 64))

    s.call('fs.write /AIOUT.TXT', OP_FS_WRITE, [a_path(AI_OUT_PATH), a_str(AI_OUT_TEXT)],
           want_prefix='wrote %d bytes, verified by re-read after_hash=0x'
           % len(AI_OUT_TEXT))
    s.call('fs.read /AIOUT.TXT back', OP_FS_READ, [a_path(AI_OUT_PATH), a_u64(0)],
           want_out=expected_fs_read(AI_OUT_TEXT.encode('ascii'), 0))
    # FAT16 here is create-only (kernel/fs/vfs.c): a second write is a real refusal.
    s.call('fs.write /AIOUT.TXT again', OP_FS_WRITE,
           [a_path(AI_OUT_PATH), a_str('overwrite attempt')], want_err=E_EXISTS)
    # workspace.list: the REAL FAT16 root, read through SYS_DIR_LIST. Deliberately
    # placed AFTER the write above, so the set it returns has to include a file that
    # did not exist when this session started.
    # The `root=` head is the §3 working-directory answer, and it must be the path the
    # OS really read — not a string the host supplied, since the host sends no
    # argument at all here.
    ws = s.call('workspace.list', OP_WS_LIST, [], want_prefix='root=/ entries=')
    if ws:
        m = re.match(r'root=(\S+) entries=(\d+)', ws['out'])
        total = int(m.group(2)) if m else -1
        notes['ws_root'] = m.group(1) if m else '?'
        names = set(ws['out'].split()[2:])
        notes['ws_entries'] = total
        notes['ws_names'] = sorted(n for n in names if not n.startswith('['))
        if not m:
            s.problems.append('workspace.list did not report the root it listed: %r'
                              % (ws['out'],))
        missing = WS_MUST_LIST - names
        if missing:
            s.problems.append('workspace.list omitted %s from %r — the listing does not '
                              'match the real disk' % (sorted(missing), ws['out']))
        shown = WS_MUST_NOT_LIST & names
        if shown:
            s.problems.append('workspace.list reported %s, which is not on the disk'
                              % sorted(shown))
        # The truncation contract: either the note is there, or the count and the
        # number of names agree. A short list that claims to be whole is the failure
        # this check exists for.
        if '[+' not in ws['out'] and len(names) != total:
            s.problems.append('workspace.list said entries=%d but listed %d name(s) with '
                              'no truncation note: %r' % (total, len(names), ws['out']))

    # ---- fs.read paging: a >200B file read back whole across two windows ----------
    # Written here (after workspace.list, so no WS_MUST_LIST change) with one 250-byte
    # fs.write, then read in two windows. The '[bytes OFF..END of TOTAL]' notes must
    # advance 0..200 then 200..250 (END==TOTAL = done), and the two windows must
    # reassemble byte-for-byte into what was written. This is the item-1c proof.
    s.call('fs.write %s (250B)' % PAGE_PATH, OP_FS_WRITE,
           [a_path(PAGE_PATH), a_str(PAGE_DATA.decode('ascii'))],
           want_prefix='wrote %d bytes, verified by re-read after_hash=0x' % len(PAGE_DATA))
    w0 = s.call('fs.read %s @0' % PAGE_PATH, OP_FS_READ, [a_path(PAGE_PATH), a_u64(0)],
                want_out=expected_fs_read(PAGE_DATA, 0))
    w1 = s.call('fs.read %s @200' % PAGE_PATH, OP_FS_READ, [a_path(PAGE_PATH), a_u64(200)],
                want_out=expected_fs_read(PAGE_DATA, 200))
    if w0 and w1:
        strip = lambda o: o[:o.rindex(' [bytes ')]   # drop the paging note, keep the bytes
        reassembled = (strip(w0['out']) + strip(w1['out'])).encode('ascii', 'replace')
        notes['paging_reassembled'] = (reassembled == PAGE_DATA)
        if reassembled != PAGE_DATA:
            s.problems.append('fs.read paging did not reassemble %s: got %d bytes, want %d'
                              % (PAGE_PATH, len(reassembled), len(PAGE_DATA)))

    # ---- every interface-only tool, refused for real (step 9) --------------------
    # Each call here is WELL FORMED: the argument types come from the argspec the OS
    # itself published, and the caps these rows declare are caps the service really
    # holds, so the validator has no reason to reject the frame. The refusal can
    # therefore only come from the handler, which is what makes it a real
    # AI_E_NOT_IMPLEMENTED and not an argument-count error wearing the same code. The
    # set is read out of the registry instead of listed here, so a row added as
    # interface-only is exercised the day it is published rather than quietly skipped
    # — and `want_out=''` is the other half of the promise: no output at all, so
    # there is nothing a model could mistake for a result.
    argv = {'str': a_str('http://example.invalid/PWN.SH'), 'u64': a_u64(1)}
    unimpl = sorted(n for n, t in tools.items() if not t['impl'])
    for name in unimpl:
        t = tools[name]
        types = [] if t['argspec'] == '-' else t['argspec'].split(',')
        if any(ty not in argv for ty in types):
            s.problems.append('%s publishes argument types this test cannot build a '
                              'well-formed call for: %r' % (name, t['argspec']))
            continue
        s.call('%s (interface only)' % name, t['opcode'],
               [argv[ty] for ty in types], want_err=E_NOT_IMPLEMENTED, want_out='')
    notes['unimplemented'] = unimpl

    # --- §4: the project's OWN manifest, and nothing SUTRA guessed ---------------
    # Every value below was written by this test into /SUTRA.PRJ before boot, so a
    # match proves the OS read the file. The absences prove as much as the matches:
    # no declared_test (the manifest has no test= line) and no note (a key the OS
    # does not know), so nothing was filled in on the project's behalf.
    det = s.call('project.detect', OP_PROJ_DETECT, [], want_prefix='manifest=/SUTRA.PRJ')
    if det:
        out = det['out']
        notes['project'] = out
        for key, val in (('name', PRJ_NAME), ('type', PRJ_TYPE), ('build', PRJ_BUILD)):
            if ('declared_%s=%s' % (key, val)) not in out:
                s.problems.append('project.detect did not report declared_%s=%r from the '
                                  'real manifest: %r' % (key, val, out))
        if 'declared_test' in out:
            s.problems.append('project.detect reported a test= the manifest never '
                              'declared: %r' % (out,))
        if 'NOT the project name' in out:
            s.problems.append('project.detect read the names= line as name=: %r' % (out,))
        if 'note' in out or 'nothing in the OS reads' in out:
            s.problems.append('project.detect echoed a key it does not understand: %r'
                              % (out,))
        # type= is declared with trailing blanks in the fixture; they are not part of
        # what the project meant, so build= must follow it after exactly one space.
        if ('declared_type=%s declared_build=%s' % (PRJ_TYPE, PRJ_BUILD)) not in out:
            s.problems.append('project.detect did not trim the trailing blanks of '
                              'type=: %r' % (out,))
    dep = s.call('project.deps', OP_PROJ_DEPS, [], want_prefix='declared_deps=')
    if dep:
        out = dep['out']
        notes['deps'] = out
        if ('declared_deps=' + PRJ_DEPS) not in out:
            s.problems.append('project.deps did not quote the real deps= line %r: %r'
                              % (PRJ_DEPS, out))
        if 'not resolved' not in out:
            s.problems.append('project.deps did not say the names are unresolved — a '
                              'model could read them as installed software: %r' % (out,))

    obs = s.call('system.observe 32', OP_SYS_OBSERVE, [a_u64(32)], want_prefix='events=')
    if obs:
        m = re.match(r'events=(\d+)', obs['out'])
        notes['observe'] = int(m.group(1)) if m else -1
        if notes['observe'] <= 0:
            s.problems.append('system.observe drained %r — the ring held no real kernel '
                              'events even though every syscall above emits one'
                              % obs['out'])
    ctx = s.call('system.context', OP_SYS_CONTEXT, [], want_prefix='active_pid=')
    if ctx:
        notes['context'] = ctx['out']
        m = re.search(r'syscalls=(\d+)', ctx['out'])
        if not m or int(m.group(1)) <= 0:
            s.problems.append('system.context reported %r — the Phase 6 engine counted no '
                              'real syscall events' % ctx['out'])
    scr = s.call('system.screen', OP_SYS_SCREEN, [])
    if scr:
        notes['screen'] = scr['out']
        if not (scr['out'] == 'no pixels changed since the last look'
                or scr['out'].startswith('changed ')):
            s.problems.append('system.screen said %r — not a real Vision verdict'
                              % scr['out'])

    sp = s.call('process.spawn /CHILD.ELF', OP_PROC_SPAWN, [a_path('/CHILD.ELF')],
                want_prefix='pid=')
    if sp:
        pid = int(sp['out'].split('=')[1])
        notes['child_pid'] = pid

        # system.inspect, deliberately BETWEEN spawn and wait: sys_wait reaps the
        # child and clears its table slot, so this is the only window in which the
        # process table really holds two entries. What makes this a proof rather than
        # a printout is that every number is cross-checked against a fact this test
        # learned from somewhere else:
        #   - the child's pid came from process.spawn, a different syscall;
        #   - the child's caps must be CAP_BASELINE, because policy grants an unlisted
        #     path baseline and sys_spawn intersects with the parent's own caps — the
        #     Phase 5 no-escalation rule, now visible through a third syscall;
        #   - the service's own caps must be the /AI_SVC.ELF policy row;
        #   - the process asking must describe itself as running.
        ins = s.call('system.inspect', OP_SYS_INSPECT, [], want_prefix='procs=')
        if ins:
            out = ins['out']
            notes['inspect'] = out
            m = re.match(r'procs=(\d+)', out)
            total = int(m.group(1)) if m else -1
            rows = re.findall(
                r'pid=(\d+) (\S+) (\S+) thr=(\d+)/(\d+) ticks=(\d+) caps=(\d+)', out)
            if '(ring3-spawned)' not in out:
                s.problems.append('system.inspect did not say what its count covers: %r'
                                  % out)
            if '[+' not in out and len(rows) != total:
                s.problems.append('system.inspect said procs=%d but described %d row(s) '
                                  'with no truncation note: %r' % (total, len(rows), out))
            by_pid = {int(r[0]): r for r in rows}
            for r in rows:
                if r[2] not in INSPECT_STATES:
                    s.problems.append('system.inspect reported state %r, not a real '
                                      'PROC_STATE_*: %r' % (r[2], out))
                if int(r[3]) > int(r[4]) or int(r[4]) < 1:
                    s.problems.append('system.inspect reported thr=%s/%s, which cannot '
                                      'describe a real process: %r' % (r[3], r[4], out))
            if pid not in by_pid:
                s.problems.append('system.inspect did not list pid=%d, the child '
                                  'process.spawn had just really created: %r' % (pid, out))
            else:
                c = by_pid[pid]
                if c[1] != '/CHILD.ELF':
                    s.problems.append('pid=%d is named %r, expected /CHILD.ELF: %r'
                                      % (pid, c[1], out))
                if int(c[6]) != CAP_BASELINE:
                    s.problems.append('the spawned child holds caps=%s, expected '
                                      'CAP_BASELINE=%d — the policy intersection did not '
                                      'happen as Phase 5 requires: %r'
                                      % (c[6], CAP_BASELINE, out))
            svc = [r for r in rows if r[1] == '/AI_SVC.ELF']
            if not svc:
                s.problems.append('system.inspect did not list /AI_SVC.ELF, the process '
                                  'that issued the call: %r' % out)
            else:
                if int(svc[0][6]) != SVC_CAPS:
                    s.problems.append('/AI_SVC.ELF holds caps=%s, expected the policy row '
                                      '%d: %r' % (svc[0][6], SVC_CAPS, out))
                if svc[0][2] != 'run':
                    s.problems.append('/AI_SVC.ELF describes itself as %r while it is the '
                                      'process executing this call: %r' % (svc[0][2], out))
                notes['svc_caps'] = int(svc[0][6])
                notes['svc_ticks'] = int(svc[0][5])

        s.call('process.wait %d' % pid, OP_PROC_WAIT, [a_u64(pid)],
               want_out='pid=%d exit=%d' % (pid, CHILD_EXIT))
        s.call('process.wait 63 (no child)', OP_PROC_WAIT, [a_u64(63)], want_err=E_NOENT)

    # CANCEL: the host closing the session cleanly. No reply — the service exits 77.
    s._send(K_CANCEL, 0, [])
    return s, notes

def mtools_read(img, name):
    """Extract ::/name with mcopy — an external FAT stack, running after the VM is
    dead. Returns the bytes, or None if mtools could not read the file at all."""
    out = '/tmp/mx_ai_' + name.replace('.', '_')
    _rm(out)
    r = subprocess.run(['mcopy', '-n', '-i', img, '::/' + name, out],
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    if r.returncode != 0 or not os.path.exists(out):
        return None
    with open(out, 'rb') as f:
        data = f.read()
    _rm(out)
    return data


def main():
    # Build, rather than merely check for existence: an ELF older than its source
    # would let this test "prove" a binary the repo no longer contains.
    for target in ('iso', INIT_ELF, SVC_ELF):
        r = subprocess.run(['make', 'CC=gcc', 'LD=gcc', target],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        if r.returncode != 0:
            return fail('make %s failed:\n%s'
                        % (target, r.stdout.decode('utf-8', 'replace')[-2000:]))
    for path, how in ((ISO, 'make iso'), (INIT_ELF, 'make ' + INIT_ELF),
                      (SVC_ELF, 'make ' + SVC_ELF)):
        if not os.path.exists(path):
            return fail('%s not found — build it first: %s' % (path, how))

    for p in (SERIAL_LOG, FAT_IMG, PRJ_TMP):
        _rm(p)

    subprocess.run(['python3', 'tests/integration/make_fat_image.py', FAT_IMG, '16',
                    '--scratch'], check=True)
    subprocess.run(['mcopy', '-i', FAT_IMG, '-o', INIT_ELF, '::/INIT.ELF'], check=True)
    subprocess.run(['mcopy', '-i', FAT_IMG, '-o', SVC_ELF, '::/AI_SVC.ELF'], check=True)
    # The project's own manifest, written here so the OS can only report what a real
    # project declared. mcopy takes it from a temp file so the exact bytes above --
    # trailing blanks and CRLF included -- are what lands on the FAT16 image.
    with open(PRJ_TMP, 'w', newline='') as f:
        f.write(PRJ_DATA)
    subprocess.run(['mcopy', '-i', FAT_IMG, '-o', PRJ_TMP, '::' + PRJ_PATH], check=True)

    qemu = subprocess.Popen(
        [
            'qemu-system-x86_64',
            '-cdrom', ISO,
            '-boot', 'd',
            '-drive', 'file=%s,if=ide,index=0,format=raw' % FAT_IMG,
            # COM1: the kernel + service log, as every other integration test sees it.
            '-serial', 'file:%s' % SERIAL_LOG,
            # COM2: the AI bridge. QEMU listens; this script connects.
            '-chardev', 'socket,id=aibr,host=127.0.0.1,port=%d,server=on,wait=off'
                        % BRIDGE_PORT,
            '-serial', 'chardev:aibr',
            '-accel', 'tcg', '-display', 'none',
            '-no-reboot', '-no-shutdown', '-m', '256M',
        ],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )

    problems, notes, tools, schema_id, br = [], {}, {}, None, None
    try:
        br = Bridge(BRIDGE_PORT)
        print('  connected to COM2 on port %d' % BRIDGE_PORT)
        schema_id, tools = handshake(br, problems)
        print('  HELLO schema_id=%r, %d tool(s) published by the OS' % (schema_id, len(tools)))
        check_published_registry(tools, problems)
        s, notes = drive(br, tools)
        problems.extend(s.problems)
        notes['contract_checked'] = s.contract_checked
        rx, tx = br.rx_frames, br.tx_frames
    except (RuntimeError, TimeoutError, ValueError, OSError) as exc:
        problems.append('bridge failure: %s: %s' % (type(exc).__name__, exc))
        rx = br.rx_frames if br else 0
        tx = br.tx_frames if br else 0
    finally:
        if br:
            br.close()

    # The service exits on CANCEL; the launcher then reports its real status.
    deadline = time.time() + 60
    while time.time() < deadline:
        try:
            with open(SERIAL_LOG, 'r', errors='replace') as f:
                if 'AI-SERVICE REPORTED' in f.read():
                    break
        except FileNotFoundError:
            pass
        time.sleep(0.3)
    time.sleep(0.5)

    qemu.terminate()
    try:
        qemu.wait(timeout=5)
    except subprocess.TimeoutExpired:
        qemu.kill()

    with open(SERIAL_LOG, 'r', errors='replace') as f:
        serial = f.read()

    def want(text, why):
        if text not in serial:
            problems.append('serial log is missing %r — %s' % (text, why))

    def reject(text, why):
        if text in serial:
            problems.append('serial log contains %r — %s' % (text, why))

    # ---- guest-side evidence (COM1), independent of what came back over COM2 ----
    want('[ai-init] up (CAP_ALL); spawning /AI_SVC.ELF with POLICY caps',
         'the launcher never ran, so the service was not spawned with policy caps')
    want('[ai-svc] SUTRA AI Service up', 'the service never started')
    want('[ai-svc] vision: real framebuffer mapped and snapshotted',
         'SUTRA Vision never got the real framebuffer')
    want('CHILD RUNNING', 'process.spawn did not really start /CHILD.ELF')
    want('[ai-svc] CANCEL received: closing the session', 'the CANCEL never arrived')
    want('obs_poll_faults=0', 'the kernel failed to copy at least one observation event')
    want('contract_violations=0',
         'a handler returned a result its own published contract forbids')
    want('[ai-svc] AI-SERVICE OK', "the service's own verdict was not OK")
    want('[ai-init] AI-SERVICE REPORTED OK', 'the launcher did not see exit status 77')
    reject('unhandled CPU exception', 'the guest faulted')
    reject('PANIC', 'the kernel panicked')
    reject('BUG: handler return/result mismatch', 'a tool handler contradicted itself')
    reject('[ai-svc] CONTRACT VIOLATION',
           'the service caught one of its own handlers breaking its published contract')
    reject('-ENODEV: no host bridge attached', 'the service could not reach the bridge')
    reject('encoder refused to build', 'the service built a frame the schema rejected')

    m_fb = re.search(r'\[ai-svc\] fb w=(\d+) h=(\d+) pitch=(\d+) bpp=(\d+)', serial)
    if not m_fb:
        problems.append('no "[ai-svc] fb ..." line — sys_get_fb_info returned nothing real')
    else:
        fw, fh, fpitch, fbpp = (int(m_fb.group(i)) for i in range(1, 5))
        notes['fb'] = '%dx%d pitch=%d bpp=%d' % (fw, fh, fpitch, fbpp)
        if fbpp != 32 or fw <= 0 or fh <= 0 or fpitch != fw * 4:
            problems.append('framebuffer geometry %s is not self-consistent packed 32bpp'
                            % notes['fb'])

    m_pub = re.search(r'\[ai-svc\] published (\d+) of (\d+) tools', serial)
    if not m_pub or m_pub.group(1) != m_pub.group(2):
        problems.append('the service did not publish every registry entry (%s)'
                        % (m_pub.group(0) if m_pub else 'no "published" line'))
    elif int(m_pub.group(1)) != len(tools):
        problems.append('serial says %s tools published but %d TOOLS frames arrived'
                        % (m_pub.group(1), len(tools)))

    n_rejected = serial.count('[ai-svc] REJECTED')
    n_refused = serial.count('[ai-svc] REFUSED')
    if n_rejected != 2 or n_refused != 4:
        problems.append('guest logged %d decode rejections + %d validator refusals, '
                        'expected 2 + 4' % (n_rejected, n_refused))

    # The interface-only refusals, counted in ring 3 rather than on the wire: each
    # DISPATCHED (so it passed the validator) and each answered not_implemented.
    n_ni = serial.count('err=not_implemented')
    if n_ni != len(notes.get('unimplemented', ())):
        problems.append('the guest logged %d not_implemented result(s), expected one per '
                        'interface-only tool (%d)'
                        % (n_ni, len(notes.get('unimplemented', ()))))

    m_exit = re.search(r'\[ai-init\] service exited pid=(\d+) status=(-?\d+)', serial)
    if not m_exit or m_exit.group(2) != '77':
        problems.append('launcher did not report a clean service exit (%s)'
                        % (m_exit.group(0) if m_exit else 'no "service exited" line'))

    # Leak invariant for the AI's OWN process path (mandate: "no permanent resource
    # leaks"). sys_spawn prints the PMM free-page count before it allocates a
    # process's frames and reap_process prints it again after freeing them, so the
    # instrument is already there — v0.8_lifecycle_test.py reads the same two lines.
    # It cannot use that test's rule ("every count identical") here, because this
    # boot also spawns INIT, the compositor and the service itself, and those are
    # never reaped: their pages are legitimately gone for good and the counts around
    # them legitimately differ. The invariant that survives interleaving is
    # PER-PID — a pid that was spawned AND reaped must hand back exactly what it
    # took — which is the sharper claim anyway: it is about this child, not about
    # the machine being quiet. The child here was created by the model's own
    # process.spawn and reaped by its process.wait, so a drift of one page is the
    # AI dispatch path leaking.
    sp = dict((int(p), int(v)) for p, v in
              re.findall(r'\[lifecycle\] spawn pid=(\d+) free_before=(\d+)', serial))
    rp = dict((int(p), int(v)) for p, v in
              re.findall(r'\[lifecycle\] reap pid=(\d+) free_after=(\d+)', serial))
    cycles = sorted(set(sp) & set(rp))
    drift = [(p, sp[p], rp[p]) for p in cycles if sp[p] != rp[p]]
    if not cycles:
        problems.append('no spawn/reap pair appeared in the log, so the AI process '
                        'path was not leak-checked at all (spawned=%s reaped=%s)'
                        % (sorted(sp), sorted(rp)))
    elif drift:
        problems.append('PMM free pages did NOT return to their pre-spawn value: %s '
                        '(pid, before, after) -> the AI process path leaked'
                        % (drift,))
    else:
        notes['leak'] = 'pids %s spawned and reaped, free pages back to %s' % (
            cycles, [sp[p] for p in cycles])
        if notes.get('child_pid') is not None and notes['child_pid'] not in cycles:
            problems.append('pid %s, the child process.spawn really created, was not '
                            'among the reaped pids %s' % (notes['child_pid'], cycles))

    # ---- the one check the guest cannot influence: read the image with mtools,
    # ---- after the VM is gone.
    wrote = mtools_read(FAT_IMG, 'AIOUT.TXT')
    if wrote is None:
        problems.append('mtools could NOT read AIOUT.TXT out of the image — the file the '
                        'AI reported as "verified by re-read" is not really on the disk')
    elif wrote != AI_OUT_TEXT.encode('ascii'):
        problems.append('AIOUT.TXT on disk is %r, the AI reported writing %r'
                        % (wrote, AI_OUT_TEXT))
    keep = mtools_read(FAT_IMG, 'KEEP.TXT')
    if keep != KEEP_DATA:
        problems.append('KEEP.TXT changed: %r != %r — the AI path clobbered a '
                        'pre-existing file' % (keep, KEEP_DATA))
    if mtools_read(FAT_IMG, 'EVIL.TXT') is not None:
        problems.append('EVIL.TXT exists — a REJECTED frame executed anyway')
    # The >200B paging fixture, read off the image after the VM is gone: proves the two
    # windows fs.read paged back are the real on-disk bytes, not something the guest made up.
    page = mtools_read(FAT_IMG, 'PAGE.TXT')
    if page != PAGE_DATA:
        problems.append('PAGE.TXT on disk is %r (%s bytes), fs.write reported writing %d '
                        'bytes — the paged read did not reflect the real file'
                        % (page, len(page) if page is not None else None, len(PAGE_DATA)))

    print()
    if problems:
        print('FAIL: %d problem(s):' % len(problems))
        for p in problems:
            print('  - ' + p)
        return 1

    print('PASS: the SUTRA AI Service ran the whole pipeline on the real OS.')
    print('  Bridge: %d frame(s) received from the guest, %d sent to it.' % (rx, tx))
    print('  Registry PUBLISHED BY THE OS: %d tools, %d implemented, %d honestly '
          'unimplemented; per-tool capabilities matched an independent restatement.'
          % (len(tools), len(EXPECT_IMPLEMENTED), len(tools) - len(EXPECT_IMPLEMENTED)))
    print('  Result contracts published too (output shape, real failure set, verifying '
          'tool): every unimplemented tool promises only NOT_IMPLEMENTED, every '
          'mutating tool names the tool that confirms its effect, and all %s real '
          'results this session satisfied the contract their own tool declared.'
          % notes.get('contract_checked'))
    print('  Refused: bad CRC, unknown opcode, wrong argc, wrong argtype, '
          'non-printable payload, non-ACTION kind — none of them executed.')
    print('  Real results: KEEP.TXT read byte-exact, AIOUT.TXT created and verified by '
          're-read, a second write refused AI_E_EXISTS.')
    print('  Interface-only tools, all %d called well-formed (types from the argspec the '
          'OS published, so the handler and not the validator answered): each returned a '
          'real AI_E_NOT_IMPLEMENTED and no output — %s'
          % (len(notes.get('unimplemented', ())), notes.get('unimplemented')))
    print('  Real workspace: root %s, %s entries listed from the FAT16 root, including '
          'the file this session had just written: %s'
          % (notes.get('ws_root'), notes.get('ws_entries'), notes.get('ws_names')))
    print('  Real project (§4), read from the manifest the PROJECT wrote and nothing '
          'else:\n    %s\n    %s' % (notes.get('project'), notes.get('deps')))
    print('    No build system, package manager or language is named anywhere in the OS; '
          'the test wrote those values into /SUTRA.PRJ before boot, the OS reported them '
          'as declared_*, left out the test= it was never given, and ignored the key it '
          'does not know.')
    print('  Real process table: %r' % (notes.get('inspect'),))
    print('    the child\'s caps == CAP_BASELINE (%d) and /AI_SVC.ELF\'s == its policy '
          'row (%s) — checked through SYS_PROC_STAT, not restated from the grant.'
          % (CAP_BASELINE, notes.get('svc_caps')))
    print('  Zero physical-page leak on the AI process path: %s.' % notes.get('leak'))
    print('  Phase 6: system.observe drained %s real kernel event(s); context = %r.'
          % (notes.get('observe'), notes.get('context')))
    print('  SUTRA Vision on the real framebuffer (%s): %r.'
          % (notes.get('fb'), notes.get('screen')))
    print('  Real process: spawned /CHILD.ELF as pid %s and read back its real exit '
          'status %d.' % (notes.get('child_pid'), CHILD_EXIT))
    print('  mtools (outside the VM) confirms AIOUT.TXT == %r on the FAT16 image.'
          % AI_OUT_TEXT)
    print('  Not claimed: no model ran. The host end here is a labelled test driver.')
    return 0


if __name__ == '__main__':
    sys.exit(main())
