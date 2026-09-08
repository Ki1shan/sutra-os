#!/usr/bin/env python3
"""
tests/integration/v0.8_ai_bridge_test.py

v0.8 Phase 7, step 6 gate: the REAL host bridge (ai/integration/bridge.py) against
the REAL OS booted in QEMU, with NO model configured.

What makes this different from v0.8_ai_service_test.py: that test drives COM2 with a
labelled test driver that knows the answers. This one runs the actual production
bridge — the same file Phase 9 will hand a real backend — and proves the path a
model's answer will travel is already load-bearing while the model is absent:

  1. The bridge verifies the System Contract pin before it opens the session, learns
     the tool registry from the OS's own HELLO+TOOLS frames, and OBSERVES by invoking
     the OS's own context tools — including the workspace one, so the working
     directory and its contents are reported by the OS (§3) and never asserted by the
     host. Nothing about SUTRA's state is invented here.
  2. With no model it produces a real MODEL_UNAVAILABLE, sends it as a kind=6 ERROR
     frame, and the SERVICE IN RING 3 logs it as a host-side failure that took no
     action. That is the honest end of the closed loop, not a stub answer.
  3. Nothing is fabricated on the way: no tool other than those read-only context
     tools is invoked, no answer is reported, and the FAT16 image is unchanged
     afterwards (checked with mtools, outside the VM).

Run (from the repo root):  python3 tests/integration/v0.8_ai_bridge_test.py
Exit 0 = PASS. Every failure prints the real reason.
"""

import json
import os
import re
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
os.chdir(ROOT)

ISO        = 'build/buddy-os.iso'
INIT_ELF   = 'user/ai_init.elf'
SVC_ELF    = 'user/ai_svc.elf'
FAT_IMG    = 'build/ai_bridge_fat16.img'
SERIAL_LOG = 'build/ai_bridge_serial.log'
AUDIT_LOG  = 'build/ai_bridge_audit.jsonl'
PORT       = int(os.environ.get('SUTRA_AI_BRIDGE_PORT', '45574'))

REQUEST = 'summarise what this machine is doing right now'

# What the bridge must find on the wire. Restated here so a registry change that the
# service publishes but nobody expected is a failure, not a silent new capability.
EXPECT_TOOLS       = 21
EXPECT_IMPLEMENTED = 12         # +workspace.list, +system.inspect, +project.detect/deps
# The context tools ai/config/sutra_ai.toml tells the bridge to OBSERVE with, in that
# order: where the work is (§3), then what has been happening. Restated here so a
# config change that silently drops the workspace out of every prompt — or adds a tool
# that CHANGES the machine before the model has asked for anything — fails this gate.
CONTEXT_TOOLS      = [('workspace.list', 4), ('system.context', 13)]
CONTEXT_TOOL       = 'system.context'
CONTEXT_OPCODE     = 13
EXIT_NO_MODEL      = 5          # ai/integration/bridge.py
MODEL_UNAVAILABLE  = 1          # ai/runtime/adapter.py ErrorCode


def _rm(path):
    try:
        os.unlink(path)
    except FileNotFoundError:
        pass


def fail(msg):
    print('FAIL: ' + msg)
    return 1


def build():
    for target in ('iso', INIT_ELF, SVC_ELF):
        r = subprocess.run(['make', 'CC=gcc', 'LD=gcc', target],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        if r.returncode != 0:
            return 'make %s failed:\n%s' % (target,
                                            r.stdout.decode('utf-8', 'replace')[-2000:])
    return None


def mtools_has(img, name):
    """True if `name` exists on the FAT16 image. mdir's exit status is the answer, so
    this cannot be fooled by output formatting."""
    r = subprocess.run(['mdir', '-i', img, '::/' + name],
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    return r.returncode == 0


def boot_qemu():
    return subprocess.Popen(
        [
            'qemu-system-x86_64',
            '-cdrom', ISO,
            '-boot', 'd',
            '-drive', 'file=%s,if=ide,index=0,format=raw' % FAT_IMG,
            '-serial', 'file:%s' % SERIAL_LOG,            # COM1: kernel + service log
            # COM2: the AI bridge. QEMU listens; the bridge connects.
            '-chardev', 'socket,id=aibr,host=127.0.0.1,port=%d,server=on,wait=off'
                        % PORT,
            '-serial', 'chardev:aibr',
            '-accel', 'tcg', '-display', 'none',
            '-no-reboot', '-no-shutdown', '-m', '256M',
        ],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    )


def run_bridge():
    """The production bridge, as an operator would run it. Its stdout is captured but
    the assertions below read the JSONL audit log, because that is the artifact the
    bridge promises."""
    r = subprocess.run(
        [sys.executable, '-m', 'ai.integration.bridge',
         '--request', REQUEST, '--port', str(PORT), '--host', '127.0.0.1',
         '--log', AUDIT_LOG, '--connect-timeout', '150'],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=300)
    return r.returncode, r.stdout.decode('utf-8', 'replace')


def read_audit(problems):
    """The audit log, as a list of event dicts. A line that is not JSON is a real
    failure: this file is the bridge's own record of what it did."""
    events = []
    try:
        with open(AUDIT_LOG, 'r', encoding='utf-8', errors='replace') as f:
            for n, line in enumerate(f, 1):
                line = line.strip()
                if not line:
                    continue
                try:
                    events.append(json.loads(line))
                except ValueError as exc:
                    problems.append('audit log line %d is not JSON: %s' % (n, exc))
    except FileNotFoundError:
        problems.append('the bridge wrote no audit log at %s' % AUDIT_LOG)
    return events


def check_audit(events, problems):
    """Every claim here is read out of the bridge's own log — nothing is inferred."""
    by_ev = {}
    for e in events:
        by_ev.setdefault(e.get('ev'), []).append(e)

    def one(ev):
        got = by_ev.get(ev, [])
        if len(got) != 1:
            problems.append('expected exactly one %r event, got %d' % (ev, len(got)))
            return None
        return got[0]

    ok = one('contract_ok')
    if ok and (ok.get('version') != 2 or ok.get('sha256') != '3d47b13d9e60274556f3f229edb87deb1d5680348bb68b3c41b8d8acd0668567'):
        problems.append('contract_ok is not the canonical v2 pin: %r' % (ok,))

    ad = one('adapter')
    if ad and (ad.get('state') != 'absent' or ad.get('name') != 'null'):
        problems.append('the adapter was not an honest absent/null: %r' % (ad,))

    reg = one('registry')
    if reg:
        if reg.get('n') != EXPECT_TOOLS or reg.get('implemented') != EXPECT_IMPLEMENTED:
            problems.append('the OS published %s tools / %s implemented, expected %d/%d'
                            % (reg.get('n'), reg.get('implemented'),
                               EXPECT_TOOLS, EXPECT_IMPLEMENTED))
        specs = {t['name']: t['args'] for t in reg.get('tools', [])}
        if specs.get('fs.write') != 'path,str' or specs.get(CONTEXT_TOOL) != '-':
            problems.append('the argument shapes did not survive the wire: %r'
                            % ({k: specs.get(k) for k in ('fs.write', CONTEXT_TOOL)},))
        # The RESULT CONTRACT the OS published, as the bridge unpacked it. This is what
        # the prompt tells the model about outcomes, so an empty or fabricated contract
        # here would let the model claim results the OS cannot produce.
        rows = {t['name']: t for t in reg.get('tools', [])}
        blank = sorted(n for n, t in rows.items() if not t.get('errors'))
        if blank:
            problems.append('these tools published no failure modes at all: %s' % blank)
        w = rows.get('fs.write', {})
        if w.get('verify') != 'fs.read' or w.get('out') != 'text' \
                or 'verify' not in w.get('errors', []):
            problems.append('fs.write did not publish a usable contract: %r' % (w,))
        for n, t in sorted(rows.items()):
            if not t.get('implemented'):
                if t.get('errors') != ['not_implemented'] or t.get('out') != 'none' \
                        or t.get('verify'):
                    problems.append('unimplemented %s published %r — it can only ever '
                                    'return NOT_IMPLEMENTED and no output' % (n, t))
            elif t.get('out') == 'none':
                problems.append('%s is implemented but published no output shape' % n)

    # OBSERVE: every configured context tool really ran on the OS and returned real
    # text. The workspace one is what makes the model's working directory a fact the
    # OS reported rather than a string the host asserted.
    obs = {e.get('tool'): e for e in by_ev.get('observed', [])}
    if sorted(obs) != sorted(n for n, _ in CONTEXT_TOOLS):
        problems.append('the bridge OBSERVED %r, expected %r'
                        % (sorted(obs), sorted(n for n, _ in CONTEXT_TOOLS)))
    for name, _ in CONTEXT_TOOLS:
        e = obs.get(name)
        if e and (e.get('err') != 0 or not e.get('chars')):
            problems.append('%s returned no real state: %r' % (name, e))
    if by_ev.get('observe_skipped'):
        problems.append('a configured context tool was skipped: %r'
                        % (by_ev['observe_skipped'],))

    err = one('adapter_error')
    if err:
        if err.get('code') != MODEL_UNAVAILABLE or err.get('name') != 'MODEL_UNAVAILABLE':
            problems.append('the failure was not a real MODEL_UNAVAILABLE: %r' % (err,))
        if 'model.path is empty' not in err.get('detail', ''):
            problems.append('the error detail does not name the real reason: %r'
                            % (err.get('detail'),))

    # The inference ATTEMPT is real and is recorded: the prompt was assembled from the
    # pinned contract, the OS's context and the OS's registry, and handed to the
    # configured adapter — which is exactly the path a Phase 9 backend will take.
    inf = one('infer')
    if inf and (inf.get('adapter') != 'null' or inf.get('state') != 'absent'
                or inf.get('contract_version') != 2 or not inf.get('context_chars')):
        problems.append('the inference attempt was not the real path: %r' % (inf,))

    for ev in ('model_reply', 'final_answer', 'action_result'):
        if by_ev.get(ev):
            problems.append('with no model the bridge logged %r: %r' % (ev, by_ev[ev]))

    # Exactly the configured context ACTIONS left the host, in configured order, and
    # nothing else: with no model there is nothing else to ask for.
    actions = [e for e in by_ev.get('sent', []) if e.get('kind') == 'action']
    want_ops = [op for _, op in CONTEXT_TOOLS]
    if [a.get('opcode') for a in actions] != want_ops:
        problems.append('actions sent were %r, expected only the context tools %r'
                        % ([a.get('opcode') for a in actions], want_ops))
    kinds = [e.get('kind') for e in by_ev.get('sent', [])]
    if kinds != ['action'] * len(want_ops) + ['error', 'cancel']:
        problems.append('the frames the bridge sent were %r, expected %d context '
                        "action(s) then ['error', 'cancel']" % (kinds, len(want_ops)))

    done = one('done')
    if done and done.get('status') != EXIT_NO_MODEL:
        problems.append('the bridge recorded status %r, expected %d'
                        % (done.get('status'), EXIT_NO_MODEL))
    return by_ev


def check_serial(serial, problems):
    """Guest-side evidence (COM1): what the service in ring 3 actually did with the
    host's failure. Independent of anything the bridge reported about itself."""
    def want(text, why):
        if text not in serial:
            problems.append('serial log is missing %r — %s' % (text, why))

    def reject(text, why):
        if text in serial:
            problems.append('serial log contains %r — %s' % (text, why))

    want('[ai-init] up (CAP_ALL); spawning /AI_SVC.ELF with POLICY caps',
         'the service was not spawned with policy-computed caps')
    want('[ai-svc] SUTRA AI Service up', 'the service never started')
    want('[ai-svc] act op=4 tool=workspace.list err=ok',
         'the OS never ran the workspace tool the bridge asked for')
    want('[ai-svc] act op=13 tool=system.context err=ok',
         'the OS never ran the context tool the bridge asked for')
    want("-> no action taken, nothing fabricated",
         'the service did not report the host error as a no-action failure')
    want('[ai-svc] CANCEL received: closing the session',
         'the bridge did not end the session deliberately')
    want('[ai-svc] AI-SERVICE OK', "the service's own verdict was not OK")
    want('contract_violations=0',
         'a handler returned a result its own published contract forbids')
    want('[ai-init] AI-SERVICE REPORTED OK',
         'the launcher did not see the clean exit status 77')
    reject('unhandled CPU exception', 'the guest faulted')
    reject('PANIC', 'the kernel panicked')
    reject('[ai-svc] CONTRACT VIOLATION',
           'a handler contradicted the contract the OS published for it')
    reject('-ENODEV: no host bridge attached', 'the service could not reach the bridge')
    reject('encoder refused to build', 'the service built a frame the schema rejected')
    reject('[ai-svc] REJECTED', 'the real bridge sent a frame the OS could not decode')

    m = re.search(r"\[ai-svc\] HOST ERROR code=(-?\d+) detail='([^']*)'", serial)
    if not m:
        problems.append('no "[ai-svc] HOST ERROR" line — the MODEL_UNAVAILABLE never '
                        'reached ring 3')
        return None
    code, detail = int(m.group(1)), m.group(2)
    if code != MODEL_UNAVAILABLE or not detail.startswith('MODEL_UNAVAILABLE: '):
        problems.append('the guest logged code=%d detail=%r, expected a real '
                        'MODEL_UNAVAILABLE' % (code, detail))

    # The service must not have executed anything else on the host's behalf: the only
    # act lines are the read-only context tools the bridge explicitly requested.
    acts = re.findall(r'\[ai-svc\] act op=(\d+) tool=(\S+)', serial)
    if acts != [(str(op), n) for n, op in CONTEXT_TOOLS]:
        problems.append('the service executed %r, expected only the context tools %r'
                        % (acts, CONTEXT_TOOLS))
    return detail


def main():
    err = build()
    if err:
        return fail(err)
    for p in (SERIAL_LOG, FAT_IMG, AUDIT_LOG):
        _rm(p)
    subprocess.run(['python3', 'tests/integration/make_fat_image.py', FAT_IMG, '16',
                    '--scratch'], check=True)
    subprocess.run(['mcopy', '-i', FAT_IMG, '-o', INIT_ELF, '::/INIT.ELF'], check=True)
    subprocess.run(['mcopy', '-i', FAT_IMG, '-o', SVC_ELF, '::/AI_SVC.ELF'], check=True)
    if mtools_has(FAT_IMG, 'AIOUT.TXT'):
        return fail('the fixture already contains AIOUT.TXT — the "nothing was '
                    'written" check below would prove nothing')

    problems = []
    qemu = boot_qemu()
    try:
        status, out = run_bridge()
    except subprocess.TimeoutExpired:
        status, out = -1, '(the bridge did not finish within 300s)'
        problems.append('the bridge never terminated')
    finally:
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

    if status != EXIT_NO_MODEL:
        problems.append('the bridge exited %d, expected %d (no model). Output:\n%s'
                        % (status, EXIT_NO_MODEL, out[-1500:]))

    events = read_audit(problems)
    check_audit(events, problems)
    try:
        with open(SERIAL_LOG, 'r', errors='replace') as f:
            serial = f.read()
    except FileNotFoundError:
        return fail('no serial log at %s — QEMU never ran' % SERIAL_LOG)
    detail = check_serial(serial, problems)

    if mtools_has(FAT_IMG, 'AIOUT.TXT'):
        problems.append('AIOUT.TXT appeared on the image — something wrote a file '
                        'without a model ever asking for it')

    if problems:
        print('\nFAIL: %d problem(s):' % len(problems))
        for p in problems:
            print('  - %s' % p)
        return 1

    ws = re.search(r"\[ai-svc\] act op=4 tool=workspace\.list err=ok "
                   r"obs_delta=\d+ out='([^']*)'", serial)
    ctx = re.search(r"\[ai-svc\] act op=13 tool=system.context err=ok "
                    r"obs_delta=(\d+) out='([^']*)'", serial)
    print('\nPASS: the real host bridge drove the real OS with no model.')
    print('  Contract: pin verified before the session opened.')
    print('  Registry: %d tools (%d implemented) learned from the OS itself, argument '
          'shapes and per-tool result contracts included (output shape, real failure '
          'set, verifying tool).' % (EXPECT_TOOLS, EXPECT_IMPLEMENTED))
    if ws:
        print("  OBSERVE (workspace, §3): the OS reported its own root and contents: "
              "'%s'" % ws.group(1))
    if ctx:
        print("  OBSERVE: system.context returned real state (obs_delta=%s): '%s'"
              % (ctx.group(1), ctx.group(2)))
    print("  REASON: refused honestly — ring 3 logged code=1 '%s'." % detail)
    print('  ACT: nothing. Only the read-only context ACTION frames left the host (the '
          'tools the bridge was configured to observe with); no file appeared on the '
          'FAT16 image.')
    print('  Session closed by a real CANCEL; the service exited 77 and the launcher '
          'reported it.')
    print('  Not claimed: no model ran, and no answer was produced or invented.')
    return 0


if __name__ == '__main__':
    sys.exit(main())

