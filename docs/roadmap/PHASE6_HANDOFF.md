# SUTRA OS — Phase 6 Handoff (Observation / Vision / Context)

**Status: Phase 6 COMPLETE and QEMU-verified (2026-09-04). STOP POINT — next task is Phase 7.**

This document is self-contained: the next model/provider should treat the repository
plus this file as the source of truth (no conversation memory is available).

Phases 1–5 were already complete and QEMU-verified before this session (see
`docs/roadmap/roadmap.md` and the memory checkpoint). This session implemented and
verified **Phase 6 only**, then stopped by instruction.

---

## 0. Build & test environment (READ FIRST — non-obvious)

- **All build + QEMU testing runs inside the WSL distro `kali-linux`.** The host is Windows.
- Wrapper for every command:
  ```
  wsl.exe -d kali-linux -e bash -lc 'cd "/mnt/c/My projects/SUTRA-OS-V0.8-Clean/Buddy-OS-v0.5-complete" && <cmd> 2>&1 | tr -d "\0"'
  ```
- Build: `make CC=gcc LD=gcc [iso|test|user/<X>.elf]` (host gcc as the cross-compiler; see ADR-0004/0010 for the freestanding flags).
- Integration tests boot the **committed** `build/buddy-os.iso` headless
  (`-accel tcg -display none -serial file:<log> -m 256M`) and override
  `INIT.ELF` / `CHILD.ELF` on a `--scratch` FAT16 image via `mcopy`.
- QEMU gives the kernel a **real** std-VGA framebuffer even headless — Limine hands
  off a real 1280×720×32 packed framebuffer. This is what makes real-framebuffer
  Vision testable in CI.

---

## 1. What Phase 6 changed

Goal: make Observation / Vision / Context **real** — Vision on the REAL framebuffer,
Context strings from REAL event data — and **kill `fake_fb`**. No mocks, no synthetic-only Vision.

### Kernel
- **`kernel/arch/x86_64/cpu/syscall.c`**
  - `obs_emit()`: event timestamp is now `timer_get_ticks()` (the real monotonic PIT
    tick) instead of a fake incrementing `pseudo_time++` counter.
  - `sys_get_fb_info()` (**real OOB bug fixed**): it used to fill a 32-byte
    `static uint64_t fb_info[4]` and copy it into the **16-byte** user
    `struct fb_info` — a 16-byte out-of-bounds write past the user struct. It now
    packs exactly `{uint32_t width,height,pitch,bpp}` (16 bytes, matching
    `user/gui.h`) and `copy_to_user`s that. Returns `-ENODEV(4)` if there is no fb,
    `-1` on a copy fault.
  - `sys_mmap_fb()`: updated to the new 5-arg getter signature (adds a `bpp`
    out-param); still maps the real Limine framebuffer phys → user
    `0x0000700000000000` RW/USER/NX.
- **`kernel/drivers/vga_console.c`**
  - `vga_console_get_framebuffer()` gained a 5th out-param `uint64_t *bpp`
    (`if (bpp) *bpp = fb->bpp;`). Three call sites total (definition + two
    `extern` decls in `syscall.c`); there is no header declaration.

### Userspace
- **`user/sutra.c`** — Context engine de-mocked:
  - `ctx_push_observation()` builds `"proc <pid> started"` / `"proc <pid> exited"`
    from the **real event pid** (was the hardcoded label `"Started process"`).
  - `ctx_push_vision()` builds `"<w>x<h>@<x>,<y>"` from the **real rect geometry**
    (was `"Screen changed"`).
  - Added freestanding no-libc helpers `ctx_append_str` / `ctx_append_uint`.
- **`user/sutra_observer.c`** (NEW) — the Phase 6 exit-criterion program, used as the
  observe test's `INIT.ELF`. Queries real fb geometry, maps the real fb, snapshots the
  live screen, draws a known 40×30 rect at (100,50) into the real fb, and requires
  `vision_detect_changes` to return **exactly** that bounding box; then spawns
  `/CHILD.ELF`, drains the **real** observation ring through Context, and reaps the child.
- **`user/sutra_test.c`** — **`fake_fb` killed.** The old synthetic 100×100
  Vision self-check (section 3) was removed and replaced with a one-line pointer to
  the real-fb observer audit. `sutra_test.c` is the *lifecycle* regression's INIT
  payload; that test asserts only on spawn/wait/leak markers, never on Vision output,
  so removal is safe (re-verified — see §2).
- **`tests/integration/v0.8_observe_test.py`** (NEW) — Phase 6 QEMU exit criterion.
- **`Makefile`** — added the `user/sutra_observer.elf` rule.

### Cross-cutting correctness fix — `"memory"` clobbers on syscall wrappers
The userspace `int $0x80` inline-asm wrappers (in **both** `user/gui.h` and
`user/sutra.c`) lacked a `"memory"` clobber. For any syscall where the kernel writes
user memory through a pointer (`get_fb_info`, `read_event`, `obs_poll`, `wait`,
`file_read`) or reads a caller-populated buffer (`file_open`/`write`/`spawn` paths),
the missing clobber lets GCC at `-O2` elide or reorder those memory accesses.

It never bit earlier phases (the compositor ignores the returned fb fields; the other
wrappers simply happened not to be miscompiled), but `sutra_observer.c` reading the fb
struct surfaced it as a `-Wuninitialized` warning — the visible symptom of a real
latent miscompile. Root-caused by adding `"memory"` to **every** boundary-crossing
wrapper in `gui.h` and `sutra.c` (and to `sutra_observer.c`'s local `print`, whose
`print_num` passes a just-filled stack buffer). This is a correctness fix, not cosmetic;
do not remove these clobbers.

---

## 2. Exact tests performed

All via the WSL wrapper in §0.

| Step | Command | Result |
|------|---------|--------|
| Build | `make CC=gcc LD=gcc iso user/sutra_observer.elf user/child.elf` | ISO built; **warning-clean** |
| Host suite | `make CC=gcc LD=gcc test` | green — runs ~23 test binaries sequentially, **aborts on first failure**, ran to completion through the final binary (`test_net`: 43/43 asserts). Includes `test_capability` 59/59. |
| Phase 6 QEMU | `python3 tests/integration/v0.8_observe_test.py` | **PASS** |
| Regression | `python3 tests/integration/v0.8_lifecycle_test.py` | **PASS** (exit=0) |
| Regression | `python3 tests/integration/v0.8_ipc_test.py` | **PASS** (exit=0) |
| Regression | `python3 tests/integration/v0.8_smp_test.py` | **PASS** (exit=0, `-smp 4`) |
| Regression | `python3 tests/integration/v0.8_cap_test.py` | **PASS** (exit=0) |
| Fault audit | direct grep of all 5 `/tmp/serial_v08_*.log` | **0** hard-fault markers |

Regressions were mandatory because this session modified the kernel (`syscall.c`,
`vga_console.c`). All four prior-phase QEMU tests stayed green. `user/sutra_test.elf`
was rebuilt after the `fake_fb` removal and the lifecycle test re-run to confirm.

---

## 3. Exact QEMU evidence

### Phase 6 exit criterion — `/tmp/serial_v08_observe.log`
```
[sutra] observer up (real fb + real events)
[sutra] fb w=1280 h=720 pitch=5120 bpp=32
[sutra] vision n=1 rect x=100 y=50 w=40 h=30
[sutra] ctx vision activity='rect 40x30@100,50'
[sutra] ctx syscalls=38 file_opens=0 active_pid=-1 activity='proc 4 exited'
[sutra] OBSERVE OK
```
Why this is unfakeable:
- `pitch=5120 == width*4 (1280*4)` confirms the corrected 16-byte `get_fb_info` ABI.
- The detected bounding box is **exactly** the drawn rect `(100,50,40,30)` at the real
  reported stride — a 100×100 `fake_fb` (the thing we deleted) cannot produce this;
  Vision is diffing real screen memory.
- Context strings are derived from **real** data: `"rect 40x30@100,50"` from the real
  rect, `"proc 4 exited"` from the real `PROCESS_EXIT` pid (=4). `active_pid=-1` proves
  the exit path that resets the active process ran. 38 real syscall events were drained.

### Phase 5 DENY + ALLOW + AUDIT (re-verified as a regression) — `/tmp/serial_v08_cap.log`
```
[cap-init] up (CAP_ALL); spawning baseline /CHILD.ELF
[lifecycle] spawn pid=4 free_before=64971
[cap-child] up (baseline caps); this write proves CAP_CONSOLE is held        <- ALLOW (held cap works)
[audit] deny pid=4 sys=4 need=0x0000000000000004 have=0x0000000000000039     <- DENY + kernel AUDIT
[cap-child] sys_mmap_fb was DENIED (no CAP_FB) as required                   <- syscall never reached the privileged op
[lifecycle] reap pid=4 free_after=64971                                      <- zero physical-page leak (before==after)
[cap-init] child reaped pid=4 status=88
[cap-init] CAP-ENFORCE OK
```
`have=0x39` is exactly `CAP_BASELINE (CONSOLE|IPC|OBS|FS_READ)` — no `CAP_FB (0x4)` bit,
so `need & have != need` → `-EPERM` at the kernel `syscall_dispatch` chokepoint
(`kernel/arch/x86_64/cpu/syscall.c:588`), before the switch. A raw `int 0x80` cannot
bypass it. The authorized action (console write) in the same process succeeded.

### Regression leak/verdict summary
- **lifecycle**: 6 spawn/reap cycles, PMM free pages stable @64071, zero leak, `All foundations verified`.
- **ipc**: receiver pid=4 blocked on empty channel → resumed after cross-process delivery → 14-byte payload intact → exit 77 → reaped zero-leak @64951.
- **smp** (`-smp 4`): 4 CPUs discovered, 3 APs brought online and **parked inert** (lapic_ids 1,2,3), none entered the scheduler; BSP ran the full ring-3 IPC block/resume workload correctly with all 4 CPUs live, zero leak @64946, no unhandled faults.
- **cap**: the DENY+ALLOW+AUDIT chain above, zero leak @64971.

### Fault audit
Direct scan of all 5 serial logs for
`unhandled CPU exception | PANIC | triple fault | double fault | general protection fault | privilege escalat | [FAULT]`
→ **0 hits in every log.** (A broader scan matched only benign, deliberately-triggered
**and serviced** `#PF` self-test narration: the VMM demand-paging self-test
`[#PF] serviced on demand ... resumed ... OK` and the usermode page-permission-bit
checks `required #PF bits present = yes (OK)`. These are expected, successful self-tests.)

---

## 4. Known issues / deferred concerns

- **Vision assumes packed 32bpp** (stride in pixels == width). `sutra_observer.c`
  guards this honestly (bails with `OBSERVE FAIL: fb not packed 32bpp` if
  `pitch != width*4` or `bpp != 32`); `sutra.c`'s Vision indexes `y*w + x`. The real
  QEMU fb is packed (pitch 5120 == 1280*4), so it holds today. *Upgrade path
  (ponytail-marked in `sutra_observer.c`): pitch-aware Vision stride.*
- **Leftover debug print**: `kernel/arch/x86_64/cpu/syscall.c:428`
  `"\n[DEBUG] sys_mmap_fb phys_addr = "`. Harmless; deferred to Phase 9 cleanup.
- **SMP is a deliberate single-CPU invariant, not real multiprocessing.** Phase 4
  brings APs up then parks them with interrupts masked (`cli;hlt`) so only the BSP
  schedules; the uniprocessor-only process table / PMM / IPC bookkeeping is therefore
  safe. Real SMP scheduling is a future phase (upgrade path marked in
  `kernel/arch/x86_64/cpu/smp.c` `ap_main`).
- **Per-ALLOW audit is deferred** to the future AI/permissions layer (only DENIALS are
  audited, to avoid flooding the raw-syscall log). Phase 5 design ceiling, by intent.
- **`user/init.c` (the desktop compositor) still contains fake UI stats** (e.g.
  "23% 6.4GB", a static clock, mock icons). This is **Phase 8 (Desktop)** scope and was
  intentionally NOT touched in Phase 6.

---

## 5. Exact next task — Phase 7

**Phase 7 — AI service + host-bridge Qwen3-0.6B.**

Recorded decisions:
- AI runs as **real Qwen3-0.6B inference on the HOST** (via WSL); the OS talks to it
  over a **serial / virtio bridge**. The model cannot run inside a 256 MB VM.
- **The LLM stays OUT of the kernel** (SUTRA architecture invariant). The AI service is
  a userspace/host component consuming the OS's Observation/Vision/Context outputs and
  the Tool layer — it does not run in Ring 0.

Remaining phases after 7: **8** Desktop UI (dark glassmorphism) + real apps on real OS
services (this is where `init.c`'s fake stats get replaced with real data); **9** harden
/ clean (remove the debug print) / release + evidence-based final report.

Method for every phase (unchanged mandate): INSPECT → UNDERSTAND → PLAN → IMPLEMENT →
BUILD → HOST TEST → QEMU TEST → AUDIT → FIX. Never fake functionality; never weaken
security; no LLM in kernel; no permanent resource leaks; prove everything with real
host + QEMU evidence.
