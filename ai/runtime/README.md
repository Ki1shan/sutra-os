# ai/runtime — HOST-LOCAL BACKENDS

The local inference/runtime host that loads the supplied model from
[`../model/`](../model/) and exposes a **local, in-process API** to the OS
integration layer. Python-first (ADR-0005); never in the kernel.

**Status: host-local reference backend and bounded guest-native production path
available.** `/AI_SVC.ELF` validates the checked-in package, streams real BF16
weights through `qwen_runtime`, and emits bounded native token responses over
COM2. The explicit guest fixture remains a separate test mode and is never a
fallback for a production request.

## Explicit guest fixture mode

The integration target `make qwen-service-fixture` provisions `/AI.LOC` with
the exact marker `LOCAL-FIXTURE-V1` and a small `QWENFIX.BF1` package. The
policy-launched AI service then prints `FIXTURE INFERENCE (not production model
inference)`, invokes the bounded fixture, and exits without opening COM2.
Normal images do not contain `/AI.LOC`, so the existing COM2 host-bridge path
and its approval/HELLO/tool protocol are unchanged.

This proves only that the bounded fixture request can cross the guest userspace
runtime boundary. It does **not** load or execute the packaged production model,
and it must not be described as production inference.

## Host-local Qwen3 reference backend

`HostAdapter` is selected with `model.backend = "host"` (or automatically for
an existing `.safetensors` path). It loads the validated BF16 package and calls
the dependency-light `qwen3_host_generate` reference path with strict context
and new-token bounds, greedy deterministic decoding, and typed timeout,
cancellation, load, and runtime errors. This is a **host-local backend** only:
it does not execute inference in the guest and does not change guest C code.

Intended responsibilities (v0.9):
- Load model + tokenizer from the paths declared in [`../config/`](../config/).
- Provide a narrow local API: `infer(intent_context) -> proposed_action`.
- Enforce runtime resource limits (memory, time) from config.
- Expose **no** direct filesystem/network/process capability itself — all
  actions flow out as tool requests through [`../tools/`](../tools/) and
  [`../permissions/`](../permissions/).

No model is downloaded or embedded here.
