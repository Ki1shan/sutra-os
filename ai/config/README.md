# ai/config — RESERVED

Declarative configuration for the AI layer — the single place that says
*where* the model is and *what limits* apply, so no path or limit is
hardcoded in runtime code.

**Status: reserved, empty. Implemented at v0.9.**

Intended contents (v0.9):
- `model.path` → `ai/model/` (the drop-in location).
- Runtime limits: max memory, max inference time, concurrency.
- Feature flags: which tools are enabled, which require confirmation.

The intent: dropping the supplied model into `ai/model/` and pointing this
config at it is the **only** activation step — no code changes.
