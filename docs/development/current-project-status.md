# Current Project Status

**Last updated:** 2026-10-26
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
  Both answers still passed. The run's lower timings are encouraging but not
  yet a controlled, repeated benchmark; all remain far too slow for interactive
  use.
- **Dot-accumulator optimization: initial acceptance passed.** The real-model
  Chat-and-terminal IPC gate passed on a dedicated VM and disk, and that VM
  was powered off afterward. The original VM and model disk were untouched.
  Repeatable performance and broader answer-quality acceptance remain open.
- **Full-context numerical agreement: not yet accepted.** The Q32.32 guest
  now passes both user-facing arithmetic prompts, but no post-fix
  layer-by-layer guest/BF16-reference comparison has been captured. The
  earlier diagnostic trace showed large attention and hidden-state divergence;
  its metrics cannot be treated as measurements of the corrected build.
- **Visual Chat and terminal acceptance:** the IPC route is shared with those
  surfaces, but the visible desktop UI has not passed a real-model reply test.
- **Interactive display acceptance:** the documented live resize modes passed
  in an isolated VM, but interactive window dragging and wheel/middle-button
  behavior remain unchecked in the release checklist.
- **First-stage/open-source release:** no final release build/checklist has
  passed. The release preview records remaining items including a
  redistribution license, shutdown workflow, hardware/platform boundaries,
  and other explicitly excluded features.

## Next verification priorities

1. Capture and compare post-fix guest activations/logits with the host
   reference; the current IPC pass verifies only two bounded prompts.
2. Repeat and control the accumulator benchmark, then profile and optimize
   prefill, decode, and logits selection; the measured latency remains far too
   slow for interactive use.
3. Evaluate a larger acceleration path after profiling: SIMD is currently
   disabled by the freestanding user build, and thread contexts do not save
   FPU/SSE state. Enabling vector code therefore requires correct CPU setup
   and per-thread state preservation, not just changing a compiler flag.
4. Exercise broader Chat and coding prompts, tool paths, and visible desktop
   UI rendering.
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
- Corrected-polynomial guest Chat failure:
  `../../build/sutra-os-model-bios-rope-test-serial.log`
- Full-context layer and stage captures:
  `../../build/sutra-os-model-bios-rope-diag-serial.log` and
  `../../build/sutra-os-model-bios-rope-stage-serial.log`
