# SUTRA model package

This directory contains the local, integrity-pinned model package for SUTRA
OS. `MODEL_MANIFEST.json` is the package contract: a runtime must validate
every file hash, the safetensors header, tensor count, parameter count, dtype,
and model configuration before reporting the model as installed or loaded.

## Provisioning a clean clone

A fresh clone ships only `MODEL_MANIFEST.json` (the pinned contract), not the
~1.2 GB payload. `make test` runs fine without it — the validator reports the
package ABSENT and the tokenizer-table gate skips. To install the real payload,
point the fetcher at wherever the release publishes it (a local directory, a
mounted release, or an http(s) base URL). Each file is verified against the
manifest SHA256 and only a byte-exact match is committed (fail-closed):

```sh
python3 scripts/fetch_model.py --from /path/to/release/model
# or
SUTRA_MODEL_URL=https://host/sutra/model python3 scripts/fetch_model.py
```

The publisher supplies the source; the manifest is the guarantee. Then validate:

```sh
python3 scripts/validate_model_package.py
```

The package is a Qwen3 BF16 model with 596,049,920 parameters and
approximately 1.20 GB of files. It is not copied into the normal ISO or the
small regression disk. `scripts/run_model.sh vbox-bios` provisions a separate
1536 MiB model disk; the 4096 MiB and 6144 MiB VirtualBox profiles load the
weights fully resident in guest RAM.

The freestanding userspace service now executes the bounded production path:
guest tokenizer tables, 28-layer BF16 inference, streamed Chat/Terminal text,
and the shared capability-gated AI service. The real-model acceptance gate
requires the resident marker, non-empty generated answers, and the
`CHAT-AND-TERMINAL-IPC-PASS` marker. This proves the developer-preview path;
it does not claim broad answer quality or interactive latency.

## Phase 3 executable increment

The dependency-free host reference in `ai/native/reference.py` specifies BF16
conversion, matrix multiplication, RMSNorm, causal attention, and the SwiGLU
feed-forward path for one bounded Qwen-style layer. It also implements the
checked-in tokenizer's NFC, Unicode-aware pre-tokenizer, byte-level BPE,
added-token handling, decoding, and the simple chat-template path used by the
golden fixtures. `tokenizer_fixtures.json` pins IDs and decoded text for
representative ASCII, UTF-8, whitespace, special-token, and chat-template
inputs.
Run the measurable gate with:

```sh
python3 -m ai.tests.test_native_model
```

The host-only all-layer gate is opt-in because it reads the complete
1.19-GB safetensors payload:

```sh
RUN_QWEN3_FULL_GATE=1 python3 -m pytest ai/tests/test_native_model.py -q
```

`qwen3_host_generate` executes all 28 layers, final RMSNorm, and tied
embedding/lm-head logits using streamed BF16 chunks.  Its measured profile is
one prompt token plus one generated token (`max_context=2`,
`chunk_rows=256`); it generated token 8948 in about 2.8 seconds on the
development host and used about 18 MiB peak Python-tracked temporary memory
(the OS/Numpy allocator is additional).  The default bounded API rejects
contexts beyond eight tokens unless the caller explicitly raises
`max_context`; it recomputes the bounded prefix rather than claiming a KV
cache.  The gate compares the greedy token with local Transformers when that
dependency is installed.

This proves arithmetic and tokenizer compatibility against small fixtures; it
does **not** claim that the 596M-parameter model runs in the guest. The chat
renderer is intentionally limited to ordinary role/content messages and a
generation prompt; it is not a general Jinja evaluator. The freestanding
loader still stops after reading a real BF16 tensor prefix.
