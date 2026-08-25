# ai/permissions — RESERVED

The authorization gate every AI-requested tool call must pass. This is the
enforcement point of the project's standing invariant:

> **AI-generated intent is never itself authorization.**

**Status: reserved, empty. Implemented at v0.8–v0.9**, on top of the OS
capability system (roadmap v0.8).

Intended responsibilities:
- Map each requested tool (from [`../tools/`](../tools/)) to the capability
  it requires.
- Check that capability against the current user session's granted
  permissions.
- Deny, allow, or escalate-to-user-confirmation per policy.
- Audit-log every decision (allow *and* deny).

The AI runtime cannot approve its own actions; it has no path to execution
that does not pass through this gate. Buddy Platform / AI integrate as
capability-system **consumers**, never as a bypass.
