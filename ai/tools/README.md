# ai/tools — RESERVED

The **tool registry**: the closed, explicit set of actions the AI is ever
allowed to *request*. Each tool is a typed, documented, audited capability
(e.g. `create_folder`, `run_tests`, `search_files`) with declared inputs,
declared side effects, and a required permission.

**Status: reserved, empty. Implemented at v0.8–v0.9.**

Design rules (enforced when built):
- The AI can only ever invoke tools in this registry — never arbitrary
  syscalls or shell strings.
- Every tool declares the permission it needs; invocation is checked by
  [`../permissions/`](../permissions/) **before** execution.
- Every invocation is audit-logged.
- Adding a capability = adding a reviewed tool here, not widening AI access.
