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
