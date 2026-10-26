# Production native inference acceptance

`qwen_fixture_test.py` and `ai_service_fixture_test.py` prove only the small,
deterministic `QWENFIX.BF1` fixture. They must never be reported as model
inference. Production acceptance is a separate, proof-gated run:

```sh
export SUTRA_APPROVAL_KEY_HEX="$(python3 -c 'import secrets; print(secrets.token_hex(32))')"
scripts/run_model.sh qemu --prepare-only # builds ISO and model disk
scripts/run_model.sh qemu                # launches and captures serial output
python3 tests/integration/production_inference_acceptance_test.py --target qemu
python3 tests/integration/production_inference_acceptance_test.py \
  --target virtualbox-bios
python3 tests/integration/production_inference_acceptance_test.py \
  --target virtualbox-uefi
```

The gate uses the production profile (2048 MiB RAM and a 1536 MiB model disk)
and checks that the checked-in model package exists before starting the VM.
Provisioning runs `validate_model_package.py`, which checks every package
size/SHA-256 entry in `MODEL_MANIFEST.json`; the launcher prints SHA-256
hashes for the ISO and model disk as reproducibility evidence. A pass requires
all of these serial markers:

* `[ai-svc] startup`
* `[ai-svc] model package present`
* `[qwen] LOAD SELF-TEST OK`

The service readiness check requires the `HELLO` tool count to match the
`published N of N` count; that count is not fixed across service versions.

The harness opens the guest COM2 socket and sends an `SUTN` v1 request inside
the normal `SUTA` transport envelope (one production token ID, one to eight
generated tokens). It independently decodes the raw native response stream.
A native pass requires `NATIVE INFERENCE START`, a matching DONE response with
status `ok`, `NATIVE INFERENCE PASS`, and either a matching `NATIVE TOKEN`
response or an explicit EOS result. Token responses are emitted by the runtime
callback; the service never synthesizes a token when the model package or a
required tensor is unavailable. Requests outside the bounded runtime contract
receive an explicit invalid/unavailable status. Runtime shape limits are
reported as OOM, transport loss as a fatal bridge error, and a queued CANCEL
is reported as cancelled rather than as a successful generation.

Fixture markers cause an immediate failure. Missing QEMU, `VBoxManage`, the
ISO, model disk, or model package is reported as `UNAVAILABLE` (exit status
2), rather than as a failed inference result. A bounded timeout terminates the
VM and reports the missing markers. `--cancel-after N` exercises host
cancellation and returns status 124; cancellation is not a production pass.

QEMU and VirtualBox are independent evidence. QEMU success does not prove
VirtualBox BIOS or UEFI acceptance. VirtualBox verifies launch, firmware,
model-disk attachment, and COM1 serial/package markers, and the launcher also
configures COM2 as a localhost TCP server. BIOS and UEFI therefore require the
same native response proof as QEMU; if COM2 is not configured, the result is
`UNAVAILABLE`, never a package/serial-only pass.

Run `scripts/run_model.sh TARGET --check` before a release run to verify the
target compiler, NASM/mtools, and QEMU or VirtualBox. Missing prerequisites are
reported as `UNAVAILABLE` (status 2), rather than being silently substituted.
Exit status 0 means native production proof passed, 1 means the VM ran but
proof failed, 2 means an environment/artifact was unavailable, and 124 means
the host explicitly cancelled the run. A timeout, missing marker, failed hash,
or unavailable COM2 socket is never converted into a production pass.

## Phase 3 evidence boundaries

The host reference has been run through all 28 layers, final RMSNorm, and the
complete 151,936-row tied vocabulary. Its measured one-token gate is the
`RUN_QWEN3_FULL_GATE=1` test in `ai/tests/test_native_model.py`; this is host
evidence only. A guest numerical match is a separate gate and requires
`QWEN3_GUEST_OBSERVATION` containing the captured `hidden_q16` (1024 values)
and `logits_q16` (151,936 values). Without that full-vector observation the
test reports a skip, not a pass, and no fixture or argmax-only result is
accepted as a numerical comparison.

Tokenizer proof has two distinct boundaries. The host `ByteBpeTokenizer` is
compared with Hugging Face's independent `tokenizers` implementation over
Unicode, whitespace, newline, contraction, and special-token inputs. The
freestanding guest executes byte-level BPE only when generated tables and all
four required flags are supplied; it does not parse `tokenizer.json`, perform
NFC normalization, or run the Qwen regex pre-tokenizer. An unprovisioned guest
therefore returns `QWEN_STREAM_UNSUPPORTED`, never a claimed success.

The native service streams every vocabulary row to bounded top-k selection,
uses Qwen's EOS token (`151645`, `<|im_end|>`), emits only selected `TOKEN`
packets, and sends exactly one final `DONE`. A zero-token completion is valid
only when the final detail explicitly says `EOS`; cancellation, timeout,
transport failure, or a runtime error is not a successful `DONE`. Full-layer
execution checks the active deadline and cancellation between bounded
projection/FFN blocks, then resets resident/index/tokenizer state so a later
request can perform a fresh load.

The desktop text-generation path uses a separate 2,048-token KV-cache bound.
This accommodates the current agent/tool preamble and a 256-token generation
budget while keeping the maximum K/V backing store demand-paged in the 2 GiB
chunked-model VM profile. The service rejects a prompt plus generation budget
that exceeds this bound before starting model prefill; this is a context-window
limit, not an inference success.

For a higher-memory local Chat test, build the 4 GiB resident profile and run
the UI harness with the same guest memory:

```sh
export SUTRA_APPROVAL_KEY_HEX="$(python3 -c 'import secrets; print(secrets.token_hex(32))')"
export SUTRA_MODEL_RAM_MB=4096
scripts/run_model.sh qemu --prepare-only
python3 tests/integration/production_chat_reply_acceptance_test.py \
  --ram-mb 4096 --timeout 900
```

The resident profile avoids repeatedly streaming model weights from the model
disk during transformer execution. The Chat harness defaults to a 4 GiB guest;
use `--ram-mb 2048` only with a matching chunked-profile build.

To preserve the default model disk and VM, use isolated artifact names for a
real Chat-and-terminal IPC probe:

```sh
export SUTRA_APPROVAL_KEY_HEX="$(python3 -c 'import secrets; print(secrets.token_hex(32))')"
export SUTRA_MODEL_RAM_MB=4096
export SUTRA_MODEL_DISK=build/model-disk-rope-test.img
export SUTRA_MODEL_VM=sutra-os-model-bios-rope-test
export SUTRA_MODEL_INIT_ELF=user/ai_chat_probe.elf
scripts/run_model.sh vbox-bios --prepare-only
python3 tests/integration/production_chat_ipc_acceptance_test.py --timeout 5400
```

The build helper and IPC harness use the same disk, VM, and serial-log
overrides, leaving the default `model-disk.img` and `sutra-os-model-bios`
configuration untouched.

## QEMU acceptance observations

The earlier native run logged a generated token but the host did not receive
its `TOKEN` packet before `DONE`; that run was not a gate pass. After fixing the
fragmented-frame parser and rebuilding the production image, the native QEMU
gate passed with the real model (`token_id=0`, one generated token, matching
`TOKEN`/`DONE` transport).

A separate desktop acceptance run submitted the Chat prompt and tokenized its
agent/tool preamble to 1,446 tokens. With the 2,048-token KV bound, it entered
prefill, but the software-emulated QEMU run did not complete transformer layer
0 within the 900-second Chat timeout. Therefore **neither Chat nor the standard
terminal has a verified user-visible production-model reply yet**. The
one-token native pass is only compute/transport evidence; it does not prove
useful text generation, full-context prefill performance, or UI rendering.
Repeat the desktop acceptance on a VM host with hardware acceleration, or
optimize prefill before treating the user-facing inference path as accepted.

## VirtualBox acceptance (2026-10-23)

The BF16 model package passed manifest/hash validation. Fresh 4 GiB resident
profiles passed the native production inference gate in both VirtualBox BIOS
and UEFI on an Intel i5-11260H host with hardware virtualization enabled. Each
run completed all 28 layers, processed all 151,936 vocabulary rows, and
delivered one model-generated token through COM2 with a matching DONE response.

These are native inference/firmware/model-disk checks, not desktop-chat proof.
Neither Chat nor the standard terminal has yet been accepted with a
user-visible production-model reply. The build used the repository's host-GCC
fallback, not the x86_64 cross-compiler.

Explicit OS/project-action prompts retain every implemented tool name,
argument schema, and approval marker while including only the first complete
sentence of each tool description. Ordinary chat prompts instead use a compact
tool-free system context; any attempted tool directive in that mode is refused.
This keeps the action registry out of routine conversational prefill without
allowing unenabled actions. `production_chat_ipc_acceptance_test.py` boots the
production service with the real-model IPC probe and requires non-empty,
model-generated answers to two arithmetic prompts through the same request and
response IPC path used by both desktop Chat and the standard terminal:

```sh
export SUTRA_APPROVAL_KEY_HEX="$(python3 -c 'import secrets; print(secrets.token_hex(32))')"
export SUTRA_MODEL_RAM_MB=4096
export SUTRA_MODEL_INIT_ELF=user/ai_chat_probe.elf
scripts/run_model.sh vbox-bios --prepare-only
python3 tests/integration/production_chat_ipc_acceptance_test.py --timeout 1200
```

An earlier attempt did not pass: the first arithmetic prompt tokenized to 86
tokens in chat-only mode (previously 1,089 with the tool registry), but the
20-minute run completed transformer layer 0 and entered layer 1 without
delivering either reply. The test VM was powered off and the production
`INIT.ELF` was restored to the model disk. The inference path is therefore
still too slow for an accepted user-facing reply on this host. A passing IPC
probe would validate the shared service path, but not visual desktop-widget
rendering, which remains a separate acceptance check.

### Mouse-tested VirtualBox BIOS probe (2026-10-23)

The `sutra_mouse_test` VM was kept at 4096 MiB, one CPU, USB tablet, and xHCI.
The first updated boot exposed a performance problem in demand paging:
`leaf_entry()` printed `PT NULL` for expected unmapped BSS pages while the
1.19 GB resident model was being loaded. Those lookups now return quietly;
allocation failures still fail the user-range check. Per-token projection and
attention-row progress messages were also limited to the first prefill
position, while layer progress and error diagnostics remain.

On the next boot, the serial log contained no `PT NULL` storm, confirmed the
full 1,192,135,096-byte model resident in RAM, and completed all 28 layers of
the 64-token chat prompt prefill. At approximately 43 minutes from VM start,
the model was still decoding and no answer or `CHAT_PROMPT_PASS` marker had
been captured. The probe was stopped for further changes. This is evidence
that the full-model path runs, not evidence of an accepted useful reply; local
VirtualBox Chat/terminal inference remains too slow for release.

Ordinary chat and terminal turns now have a 64-token generation ceiling to
bound replies when the model does not emit EOS. Tool-enabled turns retain the
256-token budget so structured tool directives are not prematurely clipped.
The cap is covered by the focused source-contract test, but has not yet passed
the real-model IPC acceptance probe. Native production inference and visual
Chat rendering are still separate acceptance gates.

The final production disk was then booted in the visible `sutra_mouse_test`
VM with the bounded chat service. Serial confirmed `INIT DONE`, the complete
model resident in RAM, and tokenizer tables loaded. This verifies service
startup and model availability only; a useful Chat/terminal answer has not
been captured, so the user-facing inference release gate remains open.

### Sampler and guest IPC follow-up (2026-10-24)

The bounded fixed-point `exp(-x)` sampler regression, full `make test` suite,
and focused Python tests passed. A fresh isolated model disk was then booted
on the preserved `sutra_mouse_test` BIOS/USB-tablet profile. The 40-token Chat
prompt completed prefill in 96,240 ms; the full text-inference pass, including
eight generated tokens, took 118,100 ms according to the service. The real
Chat IPC response was non-empty but not meaningful (escaped Cyrillic bytes and
punctuation); the probe reported `CHAT_PROMPT_FAIL` after 176,900 ms. It
stopped before submitting the terminal prompt, so terminal inference was not
tested in this run. See
`../../build/sutra_mouse_test-chat-exp.serial.log`.

A separate top-k=1 diagnostic was attempted on another isolated disk, but
timed out at 20 minutes before completing prefill (the last recorded progress
was transformer layer 12). This does not distinguish sampler behavior from
guest logits/model arithmetic. See
`../../build/sutra_mouse_test-chat-greedy.serial.log`. The diagnostic-only
top-k override was reverted; the production sampler remains top-k 20. Useful
user-facing model inference and acceptable response latency remain unverified,
so the release gate is still open.

### Fixed-point activation and optimized Chat IPC follow-up (2026-10-25)

Layer-by-layer comparison against the local Transformers BF16 reference showed
that the former linear guest SiLU approximation was inaccurate. Replacing it
with a Q16 exponential sigmoid reduced one-token final-hidden mean absolute
error from 0.7535 to 0.0830 (Q16 values converted to real units); 837 of 1,024
elements were within 0.125. The guest hidden vector and host reference selected
the same greedy next token, `126591`. The numerical trace used an isolated
diagnostic disk and the preserved 4096 MiB BIOS/VBoxVGA/USB-tablet VM profile.
It does not establish full-context correctness.

To avoid a general-purpose division in the activation hot path, the final
runtime uses three fixed-point reciprocal-refinement steps. The
sanitizer-backed Qwen regression checks nine activation values within 16 Q16
units. The optimized service and Chat IPC probe compiled with the repository's
host-GCC fallback; focused Python native-protocol/reference tests reported
12 passed and 2 skipped.

The optimized service was then run from a cloned diagnostic disk through the
real Chat IPC request path. It loaded the model fully resident and tokenized
the arithmetic prompt to 40 tokens. The guest reported a 671,400 ms prefill
and roughly 10-15 seconds for each decode step. The Chat probe reached eight
generated tokens, then its fixed polling-loop limit expired before a final
reply arrived (`reply_bytes=0`, `CHAT_PROMPT_FAIL`, elapsed guest time
937,740 ms). The test VM was powered off; the terminal prompt was not sent.
This is a failed/incomplete user-facing acceptance run, not evidence of a
meaningful answer. See
`../../build/sutra_mouse_test-chat-fast-retest.serial.log` and the one-token
trace `../../build/sutra_mouse_test-silu.serial.log`.

The SiLU correction materially improves the one-token host/guest comparison,
but multi-token answer quality and interactive latency remain open. The
production disk was not changed; all new VirtualBox runs used isolated disk
clones.

### Direct-buffer resident streaming and native completion (2026-10-25)

In full-resident mode, the weight-stream callback now reads directly from the
resident model buffer instead of copying the requested values through
intermediate buffers. Chunked mode continues to read from its resident window.
The callback remains synchronous and does not retain the supplied pointer.

On the isolated `sutra_mouse_test-zerocopy.vdi` disk, a fresh one-token native
request completed all transformer layers, emitted model token `64604`, and
returned a final DONE with status `ok` and one emitted token. The end-to-end
request took 85.91 seconds with the VM already running. This confirms the
native compute and response-completion path after the buffer change; it does
not establish full-context numerical correctness, useful Chat text, or
interactive latency. The earlier 40-token Chat measurement was taken before
this change, so there is no controlled before/after performance comparison.
See `../../build/sutra_mouse_test-zerocopy.serial.log`.

After the run, the diagnostic VM was powered off and restored to its prior
`chat-samplerfix.vdi` attachment, COM1 log, and disconnected COM2 setting. Its
4096 MiB BIOS/VBoxVGA/USB-tablet/xHCI profile was preserved.

### Full-context zero-copy Chat IPC follow-up (2026-10-25)

The model-image builder now honors `SUTRA_MODEL_INIT_ELF` for `--model` disks
and rejects a configured path that does not exist. This allows the documented
Chat probe to replace `/INIT.ELF`; the acceptance script verifies that the
disk copy matches `user/ai_chat_probe.elf` before launching the VM. The Chat
probe's wait is now based on a 45-minute guest-time deadline rather than a
fixed number of polling iterations.

The zero-copy build completed the real 40-token Chat prefill
(`prefill_ms=410320`) and generated the configured 64 tokens. The service
reported `elapsed_ms=1251660`; decode steps took 7,480-12,120 guest ms and
logit selection took 1,920-4,320 guest ms per token. The response contained
230 bytes and `err=0`, but was garbled (including repeated asterisks and
unrelated text) and did not contain the expected answer `four`. The probe
reported `CHAT_PROMPT_FAIL`; the terminal prompt was not submitted. The
host-side one-hour supervisor was stopped while the guest was still running
so it would not power off the VM before the actual response was available;
the serial log then captured the completed request and its failure.

The measured 40-token prefill is about 39% lower than the earlier
671,400 ms prefill, but this was not a controlled A/B run because it used a
separate VirtualBox VM. The complete Chat request took about 88 minutes
wall-clock from prompt submission to reply. The improvement does not make
inference interactive, and full-context numerical correctness and answer
quality remain unresolved. See
`../../build/sutra-os-model-bios-serial.log`.

After the probe failed, a separate 127-token text-inference request appeared
without a corresponding Chat-probe terminal prompt marker. It was not counted
as terminal acceptance and was stopped after layer 1. The test VM was powered
off, and the dedicated BIOS model disk was restored to the normal
`user/init.elf` entry point and verified by SHA-256. The mouse-tested VM
remains powered off with its prior disk and serial configuration restored.

### Full-context RoPE correction (2026-10-26)

The full-context review found a concrete issue in the guest's fixed-point RoPE
trigonometry: its sine and cosine Taylor polynomials were evaluated directly
over angles in `[-pi, pi]`, where the low-order approximation has large error.
The runtime now range-reduces into `[-pi/2, pi/2]` before evaluating extended
polynomials. A sanitizer-backed C regression covers positive and negative
angles across quadrants, including `pi/2` and `pi`, and passed all 6 checks.
The focused Python model/protocol tests also passed (12 passed, 2 skipped).
The exact prompt also produces the coherent greedy Hugging Face reference
reply `Two plus two is four.` The diagnostic-only
`QWEN_GUEST_HIDDEN_DUMP` instrumentation emits the last prefilled token's Q16
hidden vector after every layer; it was used for the pre-fix trace and is not
included in the normal production build. A post-fix numerical comparison
remains a separate verification item.

The 40-token guest Chat probe was rerun after the trigonometric correction.
It completed 64 decode steps but returned gibberish (`reply_bytes=202`) and
failed the expected-answer check; the service reported 143,300 ms and the
probe 224,000 ms. Thus the polynomial correction alone did not fix full-context
inference, and no terminal prompt was accepted.

The subsequent diagnostic capture compared the last prompt token after every
guest transformer layer with the local Transformers BF16 reference. Error
grew through the network: layer 10 had MAE about 0.633 and cosine similarity
about 0.691; layer 11 had MAE about 2.037 and cosine about 0.333. At layer 11,
the guest/reference attention-output vectors had MAE about 0.510 and cosine
about 0.054, before the MLP. The MLP activation also diverged substantially
(MAE about 0.300, cosine about -0.006; guest peak about 89.7 versus host about
3.43). These BF16-versus-Q16 observations identify disagreement, not by
themselves its cause.

The trace prompted a direct check of the guest's hardcoded inverse-frequency
table against `ai/model/config.json` and the host reference formula
`theta^(-2*i/head_dim)`. The old table did not match: for example, its Q16
entry 1 was 62,171 while the configured Qwen3 formula gives 52,812; entry 2
was 58,978 instead of 42,558. A first corrected Q16 table was then stopped
before acceptance when a precision check showed that its smallest
frequencies round to zero, causing up to about 0.25 radians of phase error
near the guest's maximum position.

The runtime now stores all 64 inverse frequencies in Q32.32 and converts
position-frequency products to Q16 angles with 64-bit arithmetic. This
preserves the low frequencies while retaining the existing fixed-point
trigonometric path. A host regression derives and checks the entire table
against the model config and passes. The first corrected Q16 test VM was
powered off without acceptance after its remaining long-position precision
limit was found.

### Q32 RoPE guest acceptance (2026-10-26)

The normal full-resident service and isolated 4096 MiB VirtualBox BIOS image
were rebuilt with the Q32.32 table. The real-model Chat-and-terminal IPC gate
passed both prompts through the production service:

| Surface | Prompt tokens | Prefill | Generated tokens | Inference time | Reply |
|---|---:|---:|---:|---:|---|
| Chat | 40 | 374,040 ms | 9 | 494,900 ms | “The correct answer to your question is four.” |
| Terminal | 38 | 349,380 ms | 2 | 380,740 ms | “Four.” |

The harness recorded `CHAT_PROMPT_PASS`, `TERMINAL_PROMPT_PASS`, and
`CHAT-AND-TERMINAL-IPC-PASS`; total host wall-clock was 3,797.9 seconds.
Decode steps took about 7,940-11,200 ms each, not including logits selection.
The VM was powered off after the gate passed; the original model disk and VM
were not modified. The serial evidence is
`../../build/sutra-os-model-bios-rope-frequency-serial.log`.

This is a meaningful milestone for two short arithmetic prompts, not general
Chat/code-quality acceptance. Latency remains unacceptable for interactive
use, visual desktop rendering was not tested, and a post-fix guest-versus-host
activation/logit comparison is still required before claiming numerical
agreement. The final host validation also passed: `make test` exited 0, the
Qwen sampler/runtime regression reported 6 checks with no failures, and
`python -m pytest ai/tests/test_native_model.py -q` reported 11 passed and
2 skipped.

### Scalar dot-accumulator speed experiment (2026-10-26)

The projection, FFN, output-logit, and causal-attention inner loops accumulated
already-saturated `int32` terms through a general `int64` saturating-add helper
on every multiply-accumulate. Since every dot is bounded to at most 32,768
terms, the sum cannot overflow `int64`; the runtime now uses ordinary `int64`
addition in those loops. This preserves each term's Q16 rounding and final
`int32` saturation while removing the redundant overflow branches.

The normal full-resident guest image rebuilt successfully, and host tests
passed (`make test`; native-model/protocol Python tests: 13 passed, 2 skipped).
The isolated real-model Chat-and-terminal acceptance run passed both prompts.
Its measurements versus the earlier Q32.32 run were:

| Surface | Prompt tokens | Q32.32 prefill / inference | Accumulator-change prefill / inference | Generated tokens | Reply |
|---|---:|---:|---:|---:|---|
| Chat | 40 | 374,040 / 494,900 ms | 344,740 / 410,860 ms | 9 | “The correct answer to your question is four.” |
| Terminal | 38 | 349,380 / 380,740 ms | 200,500 / 214,640 ms | 2 | “Four.” |

The updated run recorded `CHAT_PROMPT_PASS`, `TERMINAL_PROMPT_PASS`, and
`CHAT-AND-TERMINAL-IPC-PASS`; total harness wall-clock was 3,045.5 seconds.
Measured decode steps were about 4,660-7,080 ms, before logits selection.
These are encouraging single-run improvements, not a controlled, repeated
benchmark and not evidence of interactive latency. The isolated VM was powered
off after the run; the original VM and model disk were not modified. Serial
evidence is `../../build/sutra-os-model-bios-dotopt-test-serial.log`.

The build intentionally disables SSE/MMX/x87 code generation, and the current
thread context contains no FPU/SSE state. The next potentially large speedup
from SIMD therefore requires explicit CPU-state initialization and
per-thread FPU/SSE state preservation across scheduler switches; simply
removing the compiler flags would risk corrupting state or faulting.
