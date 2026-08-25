# Buddy OS — System Architecture (directional)

## Status
This is the long-term system picture. It exists for context; it is not an
implementation plan. Only `buddy-kernel-architecture.md` and the roadmap's
current milestone govern what actually gets built next.

## Layering (target end state)
```
┌─────────────────────────────────────────────┐
│ Buddy Desktop / Buddy Platform integration   │  v1.0
├─────────────────────────────────────────────┤
│ Buddy Terminal (natural language) +          │  v0.9
│ Buddy Local Intelligence                     │
├─────────────────────────────────────────────┤
│ Capability system / Policy engine / Sandbox  │  v0.8
│ / Audit logging                              │
├─────────────────────────────────────────────┤
│ Buddy Runtime (Python-first userspace)       │  v0.7
├─────────────────────────────────────────────┤
│ Init, shell, core system services            │  v0.6
├─────────────────────────────────────────────┤
│ Storage, filesystem, drivers, networking      │  v0.5
├─────────────────────────────────────────────┤
│ Syscalls, IPC, kernel/user separation         │  v0.4
├─────────────────────────────────────────────┤
│ Threads, processes, scheduler                 │  v0.3
├─────────────────────────────────────────────┤
│ Physical/virtual memory, kernel heap          │  v0.2
├─────────────────────────────────────────────┤
│ Buddy Kernel v0.1 — boot + console + halt     │  ← we are here
└─────────────────────────────────────────────┘
```

## Standing invariants (apply at every layer, forever)
1. **AI-generated intent is never authorization.** Every action an agent or
   the local model proposes goes through: capability request → policy engine
   → permission check → sandbox → execution → audit log. This is enforced
   below the model, not by the model.
2. **Python-first is a userspace property, not a kernel property.** The
   kernel and its immediate bootstrap are the minimum native code required;
   CPython is never embedded in kernel space. See ADR-0005.
3. **Buddy Platform sits above the OS security boundary, not beside it.**
   When Buddy Platform integrates (v1.0 direction), it is a consumer of the
   capability system like any other agent — it does not get a bypass.

## Why the kernel work doesn't reference any of this yet
Everything above the memory-management layer (v0.2+) is explicitly out of
scope until its milestone starts, per the project's incremental-subsystem
philosophy. This document is kept so design choices in v0.1 (e.g. leaving
room for a syscall boundary later) aren't made blind to where the system is
headed — not so v0.1 starts building toward it.
