# Buddy OS — AI Integration Layer (RESERVED)

This tree is the **clean integration surface** for the Buddy AI model. The
model itself is developed **separately** and will be dropped into
[`model/`](model/) later. **Nothing in this tree trains, downloads, or
substitutes a model.**

> **Status: RESERVED / SCAFFOLDING ONLY (as of v0.4).**
> The functional integration layer is a **v0.9** deliverable per
> [`docs/roadmap/roadmap.md`](../docs/roadmap/roadmap.md). Today these
> directories exist only to reserve the namespace and record the intended
> contract, so that when v0.9 implements them — and the model is later
> supplied — no architectural reshuffle is required.

## Directory contract

| Dir | Purpose | Populated at |
|---|---|---|
| `model/` | **EMPTY, reserved.** The supplied Buddy model artifacts go here. Do not populate. | supplied externally |
| `tokenizer/` | Tokenizer assets/config that ship with the model. | with the model |
| `runtime/` | Python inference/runtime host that loads `model/` and exposes a local API. | v0.9 |
| `config/` | Declarative config: model path, runtime limits, feature flags. | v0.9 |
| `integration/` | The bridge between the OS (Buddy Terminal, services) and the runtime. | v0.8–v0.9 |
| `tools/` | Tool registry: the *only* actions the AI may request, each a typed, audited capability. | v0.8–v0.9 |
| `permissions/` | Permission/policy checks every AI-requested tool call passes through. | v0.8–v0.9 |

## Standing security invariant (non-negotiable, project-wide)

**AI-generated intent is never itself authorization.** The pipeline is
always:

```
user → Buddy AI → intent → tool selection → PERMISSION CHECK → OS execution → result
```

The AI proposes; the permission/capability layer (`permissions/`, enforced
by the OS capability system, roadmap v0.8) disposes. The AI never has
unmediated OS access. This is designed for from the start and enforced
once the capability system exists — see
[`docs/architecture/buddy-os-architecture.md`](../docs/architecture/buddy-os-architecture.md).

## Language boundary

Everything in this tree is **Python-first userspace** (ADR-0005). No part
of it runs in the kernel, ever.
