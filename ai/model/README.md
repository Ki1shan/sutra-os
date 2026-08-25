# ai/model — RESERVED / EMPTY

**Do not populate this directory.**

The Buddy AI model is developed and validated **separately** and will be
supplied later. When it is, its artifacts are dropped **here**, unchanged,
and the v0.9 runtime in [`../runtime/`](../runtime/) loads them via the
path declared in [`../config/`](../config/).

This directory is intentionally empty (this README is the only file). Per
the mission constraints, Buddy OS must:

- **NOT** build, train, fine-tune, or download any model.
- **NOT** substitute a placeholder or stand-in model.
- **NOT** invent datasets.

Keeping this directory empty and clean is a hard requirement. The rest of
the `ai/` tree is built so that dropping the real model here is the only
step needed to activate AI features — no architectural change.
