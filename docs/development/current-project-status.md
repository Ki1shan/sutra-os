# Current Project Status

**Last updated:** 2026-11-03
**Status:** Development continues; first-stage release readiness is not established.

This report records demonstrated behavior, failed checks, and work that has
not yet been verified. A build, model load, or transport success is not proof
that user-facing inference works. Status statements should be updated here
whenever implementation or verification changes materially affect them; keep
the detailed test evidence in the linked acceptance documents and logs.

## Demonstrated working

- The final `make test` run completed successfully; the bridge suite reported
  101 checks with 0 failures, and the Qwen sampler/runtime C regression passed
  all 6 checks. The full native-model Python test file reported 11 passed and
  2 skipped, including the regression for every Q32.32 RoPE frequency.
- Completed the first measured speed iteration: removed per-element saturating
  int64 checks from bounded Q16 dot-product and attention accumulators. Each
  term is already int32-saturated, and no affected accumulation exceeds 32,768
  terms, so the int64 sums remain in range. The isolated real-model Chat and
  terminal IPC acceptance run passed on a dedicated VM and model disk. Chat
  returned the accepted arithmetic answer in 410,860 ms service inference
  time; terminal returned “Four.” in 214,640 ms. These single-run timings are
  faster than the prior Q32.32 run, but do not establish a stable speedup.
- **Latest scalar inference hot-path trial:** BF16-to-Q16 conversion now takes
  an acquire-load fast path once its lookup table is initialized, avoiding a
  compare-exchange for every converted weight. The projection, FFN, and Q16
  dot loops also use four independent exact accumulators while preserving
  per-term fixed-point saturation. The host suite passed, and the isolated
  4-vCPU VirtualBox Chat/terminal acceptance passed in 195.7 seconds host
  wall time (Chat at 121.6 seconds). Guest inference timings still read zero,
  so this single run does not establish a reliable speedup.
- **Controlled 4-vCPU RAM matrix:** clean Kali GCC 15.3 VirtualBox BIOS runs
  passed the same real Chat/Terminal gate at 4096 MiB (Chat 49.2 s, Terminal
  69.3 s) and 6144 MiB (Chat 53.4 s, Terminal 73.4 s). Both guests discovered
  all four CPUs and emitted `CHAT-AND-TERMINAL-IPC-PASS`. One earlier 6144 MiB
  run stalled during Terminal and is retained as a stability observation, not
  a timing result.
- **Bounded multi-step Terminal agent:** the service now continues through up to
  eight verified tool actions in one request, so a directory plus five source
  files fits in one approved workflow. The directive parser preserves escaped
  source `|`/backslash bytes, the desktop names each approval target, and the
  host parser/agent checks pass. A live five-file VirtualBox GUI run remains a
  separate acceptance item.
- **Visible Chat/Terminal GUI path:** the rebuilt desktop now opens Chat and
  `sutra-shell` together, labels both title bars with the real shared guest IPC
  state, shows the approval boundary in Chat, wraps multiline Terminal output,
  and keeps a centered recording layout across common framebuffer sizes. A QEMU
  input probe drove both surfaces through the rebuilt desktop, captured rendered
  reply frames, and recorded two completed resident-model IPC requests. The
  corresponding evidence is in `build/sutra-ui-qemu-chat.png`,
  `build/sutra-ui-qemu-terminal.png`, and
  `build/sutra-ui-qemu-probe.serial.log`.
- The updated fixed-point sampler/activation regression passed 4 checks with
  sanitizers enabled. Focused native-protocol and host-reference tests passed
  12 checks with 2 skips.
- The bounded resident inference service and Chat IPC probe compiled with the
  repository's host-GCC fallback. The ISO also built successfully. This is not
  a release cross-compiler build.
- The production BF16 model package was validated and loaded fully resident
  in a 4 GiB VirtualBox BIOS guest. After the Q32.32 RoPE correction, real
  Chat and terminal IPC prompts both passed: Chat replied “The correct answer
  to your question is four.” and terminal replied “Four.” This is bounded
  arithmetic acceptance, not broad answer-quality or visible-UI acceptance.
- The guest tokenizer's exact IDs for the test Chat prompt match the host
  Hugging Face reference (40 tokens).
- Earlier production-native inference checks passed in VirtualBox BIOS and
  UEFI: all 28 layers and 151,936 vocabulary rows ran, with one model-generated
  token delivered over the native response transport. This proves the bounded
  native gate, not useful conversational answers.
- Replaced the inaccurate linear guest SiLU approximation with a fixed-point
  exponential sigmoid and reciprocal iteration. In the one-token VirtualBox
  comparison, final-hidden mean absolute error against the BF16 host reference
  fell from about 0.754 to 0.083, and the guest hidden vector selected the same
  greedy next token as the host. This is a single-token numerical result, not
  proof of full-context Chat correctness.
- The full-context trace exposed a second RoPE defect beyond trigonometric
  approximation: the guest's inverse-frequency table did not match Qwen3's
  configured `theta^(-2*i/head_dim)` formula. The table now uses Q32.32 so all
  64 frequencies remain represented at long positions; the regression that
  compares the complete table against the checked-in model config passes. The
  normal full-resident service and isolated BIOS image rebuilt successfully.
  The runtime also reduces angles into the Taylor polynomial's accurate
  half-quadrant; its sanitizer-backed regression passed all 6 math and
  argument checks. The real guest Chat-and-terminal IPC gate passed on this
  build, including full 28-layer inference for both prompts.
- The full-resident weight-streaming path now passes pointers into the resident
  model buffer instead of copying through intermediate buffers. A subsequent
  native request completed all layers, emitted one model-generated token, and
  returned a final successful DONE response. The request took 85.91 seconds
  end to end in an already-running 4 GiB VirtualBox guest; this is a one-token
  native gate, not a full-context Chat benchmark or proof of a speedup.
- The pre-fix full-context activation trace reached layer 11 with rapidly
  increasing guest/reference divergence. At layer 10 the last-token hidden
  state had MAE about 0.633 and cosine similarity about 0.691; at layer 11 it
  was MAE about 2.037 and cosine about 0.333. Stage capture showed disagreement
  in attention before the MLP, so the activation function was not assumed to
  be the sole cause.
- The release baseline documents successful VirtualBox BIOS/UEFI boot,
  selected live display mode changes up to 3840x2160, pointer movement and
  right-click, plus the listed QEMU keyboard, mouse, networking, and regression
  checks. These claims and their boundaries are detailed in the release
  preview document.

## Failing or not yet accepted

- **General answer quality: not accepted.** The Q32.32 guest passed two short
  arithmetic prompts through Chat and terminal IPC, but this does not verify
  open-ended coding, tool use, longer context, visual UI rendering, or robust
  answers across a representative evaluation set.
- **Inference latency: unacceptable for interactive use.** In the passing
  Q32.32 run, the 40-token Chat prompt took 374,040 ms to prefill and produced
  9 tokens in 494,900 ms total; the 38-token terminal prompt took 349,380 ms
  to prefill and produced 2 tokens in 380,740 ms. After the scalar
  dot-accumulator change, a single isolated run measured 344,740 ms / 410,860
  ms for Chat prefill / inference and 200,500 ms / 214,640 ms for terminal.
  The latest BF16 conversion trial, profiled on the fixed VirtualBox BIOS
  profile, measured Chat at 192,160 ms prefill and 279,400 ms inference
  (9 generated tokens); terminal measured 201,440 ms prefill and 214,700 ms
  inference (2 generated tokens). Both answers passed. These are single-run
  comparisons and do not isolate a conversion speedup; an earlier unprofiled
  run on the same VM profile varied substantially (Chat 364,580 ms prefill;
  terminal 428,560 ms prefill). Latency remains far too slow for interactive
   use.
- **6 GiB stability: not yet repeatably accepted.** A clean 6144 MiB repeat
  passed both prompts in 73.4 seconds, but one otherwise matching run stalled
  at the first Terminal decode layer for 600 seconds. The RAM comparison is
  functionally demonstrated once and must be repeated before treating 6144 MiB
  as the stable release profile.
- **Same-day `-O3` scalar compiler experiment: inconclusive and reverted.**
  One isolated run emitted both expected replies, but the harness rejected its
  AP count because a scheduling marker was concatenated with another serial
  message. After fixing marker matching, a repeat made no progress to the
  full-resident load marker for more than 15 minutes; the test VM was powered
  off. No valid timing comparison was obtained, so the stronger compiler
  flags were removed and no speedup is claimed.
- **Four-vCPU performance: promising, cause not established.** With the same
  full-resident profiled image, 4 GiB RAM, BIOS firmware, and prompts, the
  one-vCPU gate took 1,965.7 seconds host wall time; the 4-vCPU gate took
  189.3 seconds on its repeat (188.5 seconds on the first run), about a
  10.4x observed wall-time difference. Both gates returned correct Chat and
  terminal answers. This is strong preliminary evidence that the four-vCPU
  profile changes throughput, but not proof that the inference math is
  parallel: guest inference timings report zero on 4 vCPUs, host and guest
  elapsed times disagree substantially on 1 vCPU, and the transformer loops
  are not explicitly split into worker threads. Validate the timing source
  and identify the SMP scheduling/throughput mechanism before attributing the
  gain or relying on it as a stable benchmark.
- **Dot-accumulator optimization: initial acceptance passed.** The real-model
  Chat-and-terminal IPC gate passed on a dedicated VM and disk, and that VM
  was powered off afterward. The original VM and model disk were untouched.
  Repeatable performance and broader answer-quality acceptance remain open.
- Inference performance work and its real-model acceptance runs target
  VirtualBox only. The release profile is 4 vCPUs with 4096 MiB BIOS RAM; a
  matching 6144 MiB run has passed once as the headroom comparison but needs
  repeatability before it becomes a stable alternate. The acceptance gate
  verifies every requested CPU came online. Earlier 1-vCPU runs remain useful
  diagnostic history, not the release baseline.
- Added optional guest-side aggregate timings for Q/K/V projection, attention,
  attention output projection, and MLP. Profiling is enabled with
  `SUTRA_PROFILE_INFERENCE=1` on a 4096+ MiB VirtualBox BIOS full-resident
  build. The isolated real-model Chat-and-terminal gate passed with profiling
  enabled. Its stage breakdown identifies MLP and Q/K/V projections as the
  dominant measured transformer costs; these results are diagnostic, not a
  speedup claim.
- Reworked BF16-to-Q16.16 conversion to fast-path values whose exact result
  fits without saturation, and added an exhaustive regression comparing all
  65,536 BF16 bit patterns with the prior integer reference. The regression
  passed with address/undefined-behavior sanitizers. A separate isolated,
  profiled 4096 MiB VirtualBox BIOS run passed both real-model prompts: Chat
  returned “The correct answer to your question is four.” and terminal
  returned “Four.” The new measurements and their limitations are recorded in
  the inference acceptance report.
- The four-vCPU VirtualBox experiment passed the same real-model Chat/terminal
  gate twice, with all four guest CPUs online and three APs entering
  scheduling. The repeat completed in 189.3 seconds host wall time; the Chat
  reply arrived 116.2 seconds after VM start and the terminal reply at
  189.3 seconds. However, the guest's PIT-backed uptime reported zero for all
  inference timings in SMP mode. A paired run of the same image at one vCPU
  completed in 1,965.7 seconds host wall time. The observed host-time
  difference is about 10.4x in favor of four vCPUs, but guest/host timing
  disagrees and the cause is not yet traced. See the acceptance report before
  treating this as a stable speedup or as proof of parallel matrix math.
- **Latest isolated timer-calibration rerun: functional pass, timing still
  invalid.** The dedicated 4-vCPU BIOS VM passed both real-model prompts and
  was powered off afterward. Host wall time was 127.9 seconds to Chat and
  209.0 seconds to terminal, while the guest reported 4 ms and 20 ms. Timer
  diagnostics recorded a 4,000 Hz aggregate timebase and reached only the
  100-tick milestone (not 1,000) during the run. Do not use these guest values
  for performance claims; timer delivery/calibration still needs a root-cause
  fix and another paired measurement.
- **Full-context numerical agreement: not yet accepted.** The Q32.32 guest
  now passes both user-facing arithmetic prompts, but no post-fix
  layer-by-layer guest/BF16-reference comparison has been captured. The
  earlier diagnostic trace showed large attention and hidden-state divergence;
  its metrics cannot be treated as measurements of the corrected build.
- **VirtualBox manual-input acceptance:** the recording-ready 4-vCPU/4096-MiB
  preview boots with both surfaces and a fully resident model. The automated
  visible reply proof passed under QEMU; VirtualBox command-line keyboard
  injection delivered only its first key in this host session, so the manual
  VirtualBox typing step remains for the operator recording.
- **Interactive display acceptance:** the documented live resize modes passed
  in an isolated VM, but interactive window dragging and wheel/middle-button
  behavior remain unchecked in the release checklist. Chat conversation
  scrollback now responds to the mouse wheel, follows new output when already
  at the bottom, and preserves an older reading position while output arrives.
  The shared mouse/keyboard GUI event ring is now protected against concurrent
  SMP producers and consumers; consecutive absolute pointer moves are coalesced,
  and a failed enqueue no longer suppresses retries of VirtualBox button-state
  transitions. A QEMU end-to-end click test visibly opened Quick Access, and
  the QEMU absolute-pointer/button checks passed. Live VirtualBox click,
  dragging, and wheel/middle-button behavior still need verification.
- **First-stage/open-source release:** no final release build/checklist has
  passed. The release preview records remaining items including a
  redistribution license, shutdown workflow, hardware/platform boundaries,
  and other explicitly excluded features.

## Next verification priorities

1. Capture and compare post-fix guest activations/logits with the host
   reference; the current IPC pass verifies only two bounded prompts.
2. Benchmark the latest MLP and Q/K/V scalar-kernel changes across repeatable
   VirtualBox runs, then pursue safe vectorization or another inference backend;
   the measured latency remains far too slow for interactive use.
3. Evaluate a larger acceleration path after profiling: SIMD is currently
   disabled by the freestanding user build, and thread contexts do not save
   FPU/SSE state. Enabling vector code therefore requires correct CPU setup
   and per-thread state preservation, not just changing a compiler flag.
4. Exercise broader Chat and coding prompts, tool paths, and the live approved
   five-file workflow in the visible desktop.
5. Complete the remaining display checks and release checklist against the
   final build.

## Evidence

- Detailed model/runtime gates and measurements:
  [production inference acceptance](./production-inference-acceptance.md)
- Release scope, display evidence, and known platform limitations:
  [v0.8 virtualization preview](../release/v0.8-virtualization-preview.md)
- Failed stochastic Chat probe:
  `../../build/sutra_mouse_test-chat-exp.serial.log`
- Incomplete top-k=1 diagnostic:
  `../../build/sutra_mouse_test-chat-greedy.serial.log`
- One-token host/guest layer trace:
  `../../build/sutra_mouse_test-silu.serial.log`
- Earlier full-context Chat IPC run (timed out before a reply):
  `../../build/sutra_mouse_test-chat-fast-retest.serial.log`
- Direct-buffer full-context Chat IPC run (completed with garbled text):
  `../../build/sutra-os-model-bios-serial.log`
- Q32.32 RoPE Chat-and-terminal IPC acceptance pass:
  `../../build/sutra-os-model-bios-rope-frequency-serial.log`
- Scalar dot-accumulator A/B acceptance pass:
  `../../build/sutra-os-model-bios-dotopt-test-serial.log`
- VirtualBox inference-stage profiling acceptance pass:
  `../../build/sutra-os-model-bios-profile-test-serial.log`
- Corrected-polynomial guest Chat failure:
  `../../build/sutra-os-model-bios-rope-test-serial.log`
- Full-context layer and stage captures:
  `../../build/sutra-os-model-bios-rope-diag-serial.log` and
  `../../build/sutra-os-model-bios-rope-stage-serial.log`
