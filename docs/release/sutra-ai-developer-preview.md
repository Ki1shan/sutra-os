# SUTRA OS v0.8 AI Developer Preview

This is the virtualization-first AI-native developer preview. It is a bounded
technical preview, not a Linux or Windows replacement and not a bare-metal
hardware claim.

## Release profile

- VirtualBox BIOS
- 4 virtual CPUs
- 4096 MiB primary resident profile
- 6144 MiB RAM comparison profile
- `VBoxVGA` graphics, IDE-attached ISO and model disk
- PCnet (`Am79C970A`) NAT networking

The normal ISO and the model runtime disk are separate artifacts. The model disk
contains the integrity-pinned Qwen3 BF16 package, generated tokenizer/index
tables, the real AI service, the approval key supplied for that evaluation run,
and the Chat/Terminal acceptance probe.

## Demonstrated AI path

The accepted path is:

```text
real guest model -> shared AI service -> Chat/Terminal IPC
                  -> capability policy -> approval/observation -> verified result
```

The Chat and Terminal surfaces use the same guest service and the same model
runtime. The service does not synthesize answers when the model, tokenizer,
transport, or execution path fails. Mutating actions remain capability-gated,
approval-controlled, observed, and verified. Terminal requests can now continue
through a bounded sequence of eight verified tool actions, enough for a directory
plus several source files; the desktop shows the named action and asks for each
mutation separately.

## Acceptance matrix

The matrix holds firmware, vCPU count, model package, prompts, build toolchain,
and model disk size constant. Only guest RAM changes.

| RAM | vCPUs | Chat reply | Terminal reply | Result |
|---:|---:|---:|---:|---|
| 4096 MiB | 4 | 49.2 s | 69.3 s | PASS |
| 6144 MiB | 4 | 53.4 s | 73.4 s | PASS (repeat) |

The 4096 MiB result was produced by the clean Kali WSL build profile using GCC
15.3.0, NASM 3.01, mtools 4.0.49, and the real VirtualBox 7.2.16 guest. It
reported all four CPUs online, returned “The correct answer to your question is
four.” for Chat, returned “Four.” for Terminal, and emitted
`CHAT-AND-TERMINAL-IPC-PASS`.

The clean 6144 MiB repeat also reported all four CPUs online, returned the same
accepted Chat and Terminal answers, and emitted `CHAT-AND-TERMINAL-IPC-PASS`.
Its host wall times were 53.4 seconds to Chat and 73.4 seconds to Terminal.
One earlier run with the same 6144 MiB profile stalled at the first Terminal
decode layer for 600 seconds; that run is recorded as a stability failure, not
as a timing result. The passing repeat is the result used in the matrix above.

An earlier Ubuntu/GCC 11 preparation was excluded from the matrix after Chat
passed but Terminal made no serial progress. It is retained as diagnostic
evidence, not as a release result. The acceptance harness now has a serial-log
stall watchdog so a repeatable failure is reported instead of waiting for the
full timeout.

## Artifact preparation

The model package is not committed to the source repository. Validate and
provision it before preparing a model disk:

```sh
python3 scripts/validate_model_package.py ai/model
export SUTRA_APPROVAL_KEY_HEX="$(python3 -c 'import secrets; print(secrets.token_hex(32))')"
export SUTRA_MODEL_CPUS=4
export SUTRA_MODEL_RAM_MB=4096
export SUTRA_MODEL_INIT_ELF=user/ai_chat_probe.elf
scripts/run_model.sh vbox-bios --prepare-only
```

Use `SUTRA_MODEL_RAM_MB=6144` and separate disk/VM/log names for the comparison
profile. The launcher defaults VirtualBox to 4 vCPUs and 4096 MiB, validates RAM
and disk inputs, and supports artifact-only QEMU preparation without requiring
QEMU to launch.

## Honest boundaries

- The arithmetic prompts are bounded functional acceptance, not broad answer-
  quality or coding evaluation.
- CPU-only inference remains slower than an interactive commercial assistant.
- Guest timing markers are diagnostic; host wall time is the benchmark value.
- The guest supports controlled VM power-off rather than a complete ACPI
  shutdown workflow.
- Wi-Fi, Bluetooth, audio, bare-metal installation, VMware, and broad desktop
  application compatibility are outside this preview.
- The strict production release gate still requires the manifest-matching
  `x86_64-elf` cross compiler and binutils. Host GCC is an explicit development
  profile and must not be described as the production cross-toolchain.

## Source and evaluation boundary

The initial public-source plan is limited to the kernel and its separately
documented open-source terms. The desktop/UI, AI service, tool registry,
release system, and model distribution remain evaluation-preview components
until their beta evaluation and redistribution terms are finalized. The model
also remains subject to its upstream license and package manifest.

The exact artifact checksums for the accepted build are recorded in
`docs/release/v0.8-ai-developer-preview.sha256`. The final licensing files must
still be reviewed before publication.
