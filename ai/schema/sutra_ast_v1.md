# SUTRA AST / wire schema — version 1 (`sutra-ast/1`)

Normative definition of the frame exchanged between the SUTRA AI service (in the
OS, ring 3) and the model runtime (host bridge). Versioned independently of any
model, any runtime, and any transport.

A frame is the **only** thing that can become an OS action. Free-form model text
never reaches a tool.

## 1. Frame layout

All integers little-endian, unaligned-safe (decoded byte-wise).

```
 off  size  field
   0     4  magic      'S' 'U' 'T' 'A'
   4     2  schema_ver must be 1
   6     2  kind       see §2
   8     4  seq        monotonic per session, echoed in the reply
  12     4  body_len   bytes of body; 0 <= body_len <= AI_BODY_MAX
  16     4  crc32      IEEE 802.3 (reflected, poly 0xEDB88320) over body only
  20  body_len  body
```

`AI_FRAME_MAX = 4096`, so `AI_BODY_MAX = 4076`. A frame never spans a page.

## 2. Kinds

| kind | name | direction | body |
|---|---|---|---|
| 1 | `session_hello` | host → OS | contract version + prompt hash |
| 2 | `tool_list` | OS → host | the OS's authoritative tool registry |
| 3 | `user_request` | host → OS | operator text (untrusted data) |
| 4 | `model_action` | host → OS | **one** validated tool invocation |
| 5 | `tool_result` | OS → host | real result of executing it |
| 6 | `error` | either | typed error code + reason |
| 7 | `cancel` | either | abort the in-flight request |
| 8 | `approval` | host → OS | authenticate one confirmation-required action |

Any other value is rejected (`AI_REJ_KIND`). There are no reserved-for-future
kinds that decode leniently.

The `session_hello` banner includes a decimal `challenge=<u64>` value. The
challenge is per service session and is part of the approval MAC input; it is
not an action authorization by itself.

## 3. Body: argument encoding

**Every** kind uses the same body form, so decoding is uniform and no kind gets a
special-cased parser. A body is never shorter than 4 bytes.

```
 off  size  field
   0     2  opcode     tool opcode (kind 4), else message-specific code
   2     2  n_args     0 <= n_args <= AI_ARG_MAX (7)
   4   ...  args, packed back-to-back
```

Each argument:

```
   0     2  type       see below
   2     2  len        payload bytes; 0 <= len <= AI_STR_MAX (255)
   4   len  data
```

| type | name | encoding | constraints |
|---|---|---|---|
| 1 | `str` | ASCII bytes, no NUL terminator | every byte 0x20..0x7E |
| 2 | `u64` | 8 bytes LE | `len` must be exactly 8 |
| 3 | `i64` | 8 bytes LE, two's complement | `len` must be exactly 8 |
| 4 | `bool` | 1 byte, 0 or 1 | `len` must be exactly 1 |
| 5 | `path` | ASCII, as `str` | additionally §4 |

No nesting, no arrays, no floats, no NUL bytes, no UTF-8, no length-implicit
fields. A `str`/`path` of length 0 is rejected (`AI_REJ_ARGLEN`); a `bool` payload
other than 0 or 1 is rejected (`AI_REJ_ARGTYPE`). Every byte of a frame is
accounted for: leftover bytes after `n_args` arguments are a rejection
(`AI_REJ_TRAILING`).

`AI_ARG_MAX` was 4 while the registry was published as
`name, implemented, required_caps, summary`; it is 7 so that a `tools` frame can
also publish the tool's **input schema** (`ai_argspec()`), which the model needs in
order to emit an action the validator will accept, and its **output/failure/
verification contract** (`ai_contract_word()` — see §3.1), and its packed
mutation/resource policy (`ai_policy_word()` — see §3.2). This is a widening of an
unreleased schema: every frame that was valid at 4 decodes byte-identically and
means the same thing, no field moved, and no previously-rejected frame silently
becomes an action — so `AI_SCHEMA_VER` stays 1. A change that altered the meaning
or layout of an existing field would require version 2 instead.

### 3.1 The tool contract word (`tools` frame, argument 5)

A `u64` carrying the three registry contract fields that are enumerations rather
than prose, so the host learns them from the OS instead of hardcoding them.
Packed rather than spread over three more arguments because widening the frame is
a schema decision and this is not worth one:

| bits | field | meaning |
|---|---|---|
| 0–15 | `verify_op` | opcode of the tool that independently confirms this one's effect; `0` = nothing to verify (the tool is itself an observation) |
| 16–23 | `out_shape` | `0` none, `1` free-form printable text, `2` leading `key=value` |
| 24–55 | `err_mask` | bit *n* set = this tool can really return `AI_E_*` code *n*; `AI_E_OK` (bit 0) is never set |
| 56–59 | `risk_class` | `0` read-only, `1` reversible workspace, `2` irreversible workspace, `3` system mutation, `4` network operation, `5` security-policy change |
| 60 | `requires_confirmation` | `1` means the host must obtain explicit operator approval before sending an action; `0` means no confirmation is required |

`err_mask` and `out_shape` are declarations the OS **enforces against itself**:
`user/ai_service.c` compares every real handler result with them and counts a
mismatch as a contract violation, which fails the session. A tool cannot quietly
return an error it never declared, and the model is never told a result shape the
OS does not produce.

### 3.2 The tool policy word (`tools` frame, argument 6)

A second `u64` carries bounded resource metadata. It is separate from the result
contract so policy values cannot consume failure-code bits.

| bits | field | meaning |
|---|---|---|
| 0–7 | `risk_class` | duplicated for simple host-side policy inspection; it must match §3.1 |
| 8 | `requires_confirmation` | duplicated confirmation bit; it must match §3.1 |
| 16–31 | `max_bytes` | maximum input or mutation payload in bytes; `0` means no byte ceiling is declared |
| 32–47 | `timeout_ms` | maximum host-side wait for the action result; `0` means the tool supplies no additional deadline |

The host bridge rejects a policy word that is malformed or inconsistent with the
contract word. These values are ceilings, not permission: the guest handler and
kernel remain authoritative and enforce their own bounds. A timeout limits the
bridge wait; it does not claim that a blocking guest process can already be
cancelled safely.

### 3.3 Authenticated operator approval (`approval` frame)

Before sending an action whose policy requires confirmation, the host bridge
sends a kind-8 frame and then the exact action frame. The approval body is:

| argument | type | meaning |
|---|---|---|
| 0 | `u64` | sequence number of the action being approved |
| 1 | `u64` | opcode of the action being approved |
| 2 | `str` | 64 lowercase hexadecimal characters containing HMAC-SHA-256 |

The approval MAC is:

```text
HMAC-SHA-256(provisioned approval key,
             little_endian(session_challenge) || exact_action_frame_bytes)
```

The guest binds the approval to the exact sequence, opcode, and encoded
arguments. It consumes a valid approval once and rejects replayed sequence
numbers, wrong keys, changed arguments, malformed tokens, and mismatched
sequence/opcode values. Authentication failures use the typed error-frame
policy refusal (`AI_REJ_NOCAPS`) and are audited separately from capability
denials.

The approval key is provisioned externally as exactly 32 random bytes. The
image author copies it to the root-directory file `AI_KEY.BIN` only when
`SUTRA_APPROVAL_KEY_FILE` (or the explicit CI-only
`SUTRA_APPROVAL_KEY_HEX`) is supplied. The host bridge reads the same file
through `SUTRA_APPROVAL_KEY_FILE`; with no key configured both sides fail
closed. `AI_KEY.BIN` must not be committed or shipped as a reusable fixture.
The session challenge is protocol replay protection, not hardware-backed
entropy.


## 4. `path` semantics

A `path` argument must satisfy **all** of:

1. begins with `/`;
2. contains no further `/` — SUTRA's FAT16 is root-directory-only, so this rule
   makes directory traversal (`..`, `../..`, absolute escapes) unrepresentable
   rather than merely filtered;
3. the remainder is a valid 8.3 short name: base 1-8 characters, optional single
   `.` followed by 1-3 extension characters;
4. every character is drawn from `A-Z a-z 0-9 _ - ~`;
5. total length ≤ 13 (`/` + 8 + `.` + 3).

The validator is deliberately **stricter than the kernel**. `fat_pack_83()`
performs no character-class check and would accept control bytes, wildcards, and
spaces. The set a model can express is a strict subset of what the filesystem
accepts — never a superset. Names are canonicalised to upper case for comparison,
matching the case-insensitive FAT16 lookup.

## 5. Rejection reasons

Validation is layered, and the reason code says which layer refused. Every reason
is reported back as a `kind=6` error frame and logged.

| code | name | layer |
|---|---|---|
| 0 | `AI_REJ_OK` | — |
| 1 | `AI_REJ_SHORT` | framing: shorter than a header |
| 2 | `AI_REJ_MAGIC` | framing |
| 3 | `AI_REJ_VERSION` | framing: schema version mismatch |
| 4 | `AI_REJ_KIND` | framing: unknown kind |
| 5 | `AI_REJ_LENGTH` | framing: `body_len` overruns the buffer or the max |
| 6 | `AI_REJ_CRC` | framing: integrity |
| 7 | `AI_REJ_OPCODE` | schema: unknown tool |
| 8 | `AI_REJ_ARGC` | schema: wrong argument count for this tool |
| 9 | `AI_REJ_ARGTYPE` | type: argument type not what the tool declares |
| 10 | `AI_REJ_ARGLEN` | type: argument length illegal or overruns the body |
| 11 | `AI_REJ_NONASCII` | type: byte outside 0x20..0x7E in a text argument |
| 12 | `AI_REJ_PATH` | semantic: §4 violated |
| 13 | `AI_REJ_TRAILING` | schema: unconsumed bytes after the last argument |
| 14 | `AI_REJ_NOCAPS` | policy: the tool needs a capability the service lacks |

`AI_REJ_NOCAPS` is an early, advisory refusal that saves a doomed syscall. It is
**not** the authorization decision: the kernel re-checks capabilities at
`syscall_dispatch` when the tool actually runs, and that check is the only one
that authorizes anything.

## 6. Compatibility rules

- `schema_ver` is bumped for any change to layout, kind meanings, argument types,
  or path semantics. Version 1 decoders reject version 2 frames outright rather
  than best-effort parsing them.
- Tool opcodes are stable once published; a removed tool's opcode is retired, not
  reused.
- Adding a tool does not bump the schema version — the registry is discovered at
  runtime (`kind=2`), so the wire format is unchanged.
- The decoder never allocates and never trusts a length before bounds-checking it.
