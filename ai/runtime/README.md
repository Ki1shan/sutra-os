# ai/runtime — RESERVED

The local inference/runtime host that loads the supplied model from
[`../model/`](../model/) and exposes a **local, in-process API** to the OS
integration layer. Python-first (ADR-0005); never in the kernel.

**Status: reserved, empty. Implemented at v0.9.**

Intended responsibilities (v0.9):
- Load model + tokenizer from the paths declared in [`../config/`](../config/).
- Provide a narrow local API: `infer(intent_context) -> proposed_action`.
- Enforce runtime resource limits (memory, time) from config.
- Expose **no** direct filesystem/network/process capability itself — all
  actions flow out as tool requests through [`../tools/`](../tools/) and
  [`../permissions/`](../permissions/).

No model is downloaded or embedded here.
