# ai/integration — RESERVED

The bridge between the OS and the AI runtime: it receives a natural-English
request from **Buddy Terminal**, gathers the relevant OS/knowledge context,
asks [`../runtime/`](../runtime/) for a proposed action, and routes that
proposal into the tool + permission pipeline.

**Status: reserved, empty. Implemented at v0.8–v0.9.**

Pipeline this layer orchestrates (never bypassed):

```
user (natural English)
  → integration: build intent context (+ knowledge retrieval)
  → runtime: propose action
  → tools: map proposal to a typed tool call
  → permissions: authorize (or deny/prompt)
  → OS: execute
  → integration: return result to the user
```

The AI's proposal is **advisory**; `permissions/` is authoritative. Python
userspace only.
