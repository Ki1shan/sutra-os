# ai/permissions — PHASE 5 POLICY BOUNDARY

The authorization gate every AI-requested tool call must pass. The standing
invariant remains:

> **AI-generated intent is never itself authorization.**

The Phase 5 policy boundary is wired through the registry, host bridge, guest
service, and kernel capability layer. It is not a complete authenticated
multi-user authorization service yet; that remains a later security milestone.

Current responsibilities:

- Publish each tool's required capability, risk class, confirmation
  requirement, byte ceiling, and action deadline from the same registry the
  guest validates.
- Check the advisory registry capability before dispatch, with the kernel
  syscall capability check remaining authoritative.
- Deny risky actions by default in non-interactive host sessions, or require
  explicit operator approval in interactive sessions.
- Audit every guest-side mutation handler attempt, including failed and
  unsupported results; kernel capability denials are audited separately.
- Track before/after SHA-256 hashes for filesystem mutations and refuse rollback
  when the current file no longer matches the verified result.
- Persist the previous file and journal metadata in reserved FAT16 files
  (`/SUTRA.BAK` and `/SUTRA.JRN`) so rollback survives an AI-service restart.
- Authenticate confirmation-required actions with a per-session challenge and
  HMAC-SHA-256 bound to the exact encoded action frame.
- Cancel child processes through the parent-authorized, capability-checked
  `SYS_PROC_KILL` path; cancellation is completed at a safe scheduling boundary.

Current mutation classes:

| Class | Meaning | Current examples |
|---|---|---|
| Read-only | No workspace/system mutation | reads, listing, diagnostics, context |
| Reversible workspace | Bounded replacement with session rollback | `fs.edit`, `fs.patch`, `fs.rollback` |
| Irreversible workspace | A new file is created without delete rollback | `fs.write` |
| System mutation | Process/build or guest state change | build/test/process tools |
| Network operation | External network access | registered web tools, currently unsupported |
| Security-policy change | Package/policy changes | registered package tools, currently unsupported |

The host approval decision is outside model output. A model-generated string
cannot approve its own action. `--approve-mutations` is reserved for a
controlled non-interactive harness and must not be treated as an end-user
authorization mechanism. The guest additionally authenticates the resulting
approval frame; transport access alone cannot forge one without the provisioned
approval key.

The current shared development key is suitable for protocol testing only. It is
not secure key provisioning because a key embedded in a guest image can be
extracted. Production deployment must provision the secret externally or use a
guest-trusted asymmetric public key.

The AI runtime cannot approve its own actions; it has no path to execution
that does not pass through this gate. Buddy Platform / AI integrate as
capability-system **consumers**, never as a bypass.
