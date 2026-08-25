# ADR-0005: Python-First Boundary

## Status
Accepted. Establishes a standing constraint for all future milestones, not
just v0.1.

## Context
Buddy OS's long-term vision is a Python-first userspace. Left unstated, this
could be read as "Python should run as early and as low as possible,"
including inside the kernel. That reading is technically unsound and needs
to be explicitly rejected before any userspace/runtime work begins, even
though that work is milestones away.

## Decision
"Python-first" describes the **userspace and system-service layer**
(Buddy Runtime, v0.7+), not the kernel. Specifically:
- CPython (or any Python runtime) is never embedded in kernel space, at any
  version.
- The kernel and its bootstrap path use only what's technically required at
  that level: assembly for the entry stub / mode transition glue, C for the
  kernel proper.
- The boundary between "native kernel" and "Python-first userspace" is the
  eventual syscall/IPC interface (roadmap v0.4), not a language runtime
  living in ring 0.

## Consequences
- No milestone between v0.1 and v0.6 should introduce Python execution
  anywhere in kernel space, even experimentally.
- When Buddy Runtime design starts (v0.7), it designs against a defined
  syscall surface from userspace — it does not get special kernel hooks to
  make Python "faster" by running closer to ring 0.
- This ADR is the canonical answer if a future design conversation proposes
  shortcuts like "just embed a small Python interpreter in the kernel for
  the intent parser" — that proposal is out of bounds per this decision
  unless a new ADR explicitly supersedes this one with a technical
  justification.

## Alternatives considered
- **Embed a minimal Python/MicroPython interpreter in-kernel for early
  scripting:** rejected — ring-0 code with a language runtime's attack
  surface and non-trivial memory/exception behavior is a security and
  stability liability precisely in the place where mistakes are most
  expensive. The spec's own security invariant (no AI/agent logic below the
  policy/capability boundary) argues the same direction for language
  runtimes generally.
