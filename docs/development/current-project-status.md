# Current Project Status

**Last updated:** 2026-10-24
**Status:** Development continues; first-stage release readiness is not established.

This report records demonstrated behavior, failed checks, and work that has
not yet been verified. A build, model load, or transport success is not proof
that user-facing inference works. Status statements should be updated here
whenever implementation or verification changes materially affect them; keep
the detailed test evidence in the linked acceptance documents and logs.

## Demonstrated working

- The host regression suite (`make test`) completed successfully during this
  work. The standalone sampler regression passed all 3 checks, and focused
  Python tests reported 24 passed and 2 skipped.
- The bounded resident inference service and Chat IPC probe compiled with the
  repository's host-GCC fallback. The ISO also built successfully. This is not
  a release cross-compiler build.
- The production BF16 model package was validated and loaded fully resident
  in the 4 GiB VirtualBox guest. The request reached the model and returned a
  non-empty response through the Chat IPC path.
- The guest tokenizer's exact IDs for the test Chat prompt match the host
  Hugging Face reference (40 tokens).
- Earlier production-native inference checks passed in VirtualBox BIOS and
  UEFI: all 28 layers and 151,936 vocabulary rows ran, with one model-generated
  token delivered over the native response transport. This proves the bounded
  native gate, not useful conversational answers.
- The release baseline documents successful VirtualBox BIOS/UEFI boot,
  selected live display mode changes up to 3840x2160, pointer movement and
  right-click, plus the listed QEMU keyboard, mouse, networking, and regression
  checks. These claims and their boundaries are detailed in the release
  preview document.

## Failing or not yet accepted

- **Useful Chat answers: failing.** On 2026-10-24, the guest generated a
  non-empty but garbled response to “What is two plus two? Answer with the
  word four.” The IPC probe reported `CHAT_PROMPT_FAIL`. The terminal prompt
  was not submitted after that failure.
- **Inference latency: unacceptable for interactive use.** The 40-token
  prompt prefill took 96,240 ms. The service reported 118,100 ms for inference
  including eight generated tokens. These timings are guest/service
  measurements, not a claim of acceptable end-to-end responsiveness.
- **Root cause of incorrect text: unresolved.** A top-k=1 deterministic
  diagnostic did not finish prefill within 20 minutes, so guest logits were
  not compared with the host reference. Sampling and guest numerical
  divergence have not been separated.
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

1. Capture guest hidden-state/logit evidence and compare it with the host
   reference to locate the numerical divergence before changing the sampler
   again.
2. Fix answer correctness, then profile and optimize the measured prefill and
   decode bottlenecks; rerun the same real-model prompt and record both answer
   quality and timings.
3. Pass meaningful Chat and terminal prompts through their real guest path.
4. Complete the remaining visible UI/display checks and the release checklist
   against the final build.

## Evidence

- Detailed model/runtime gates and measurements:
  [production inference acceptance](./production-inference-acceptance.md)
- Release scope, display evidence, and known platform limitations:
  [v0.8 virtualization preview](../release/v0.8-virtualization-preview.md)
- Failed stochastic Chat probe:
  `../../build/sutra_mouse_test-chat-exp.serial.log`
- Incomplete top-k=1 diagnostic:
  `../../build/sutra_mouse_test-chat-greedy.serial.log`
