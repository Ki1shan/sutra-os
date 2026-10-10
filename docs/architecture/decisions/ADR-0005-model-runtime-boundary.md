# ADR-0005: Model runtime boundary and Phase 3 readiness gate

- **Status:** Accepted
- **Date:** 2025-02-20

## Context

The SUTRA model package is a Qwen3 BF16 package containing 596,049,920
parameters and approximately 1.20 GB of files. The package is now present in
`ai/model/` and is protected by `MODEL_MANIFEST.json`. The validator checks all
file hashes and sizes, the safetensors header, tensor count, parameter count,
dtype, and model configuration without materializing the weights.

The current boot profile has a 16 MiB FAT16 runtime disk and 256 MiB of RAM.
Those limits cannot hold or execute this model. The kernel also must not
contain model-specific inference code.

## Decision

The model runtime boundary remains a userspace service. The kernel provides
transport, memory, scheduling, capabilities, and device access; it does not
load safetensors files or execute tensor operations.

The package validator is a mandatory pre-activation gate. A runtime may not
report the model as installed or loaded until validation succeeds.

The current Python environment has a real host-side feasibility path:
Transformers 5.5.4, PyTorch 2.11.0+cpu, safetensors 0.7.0, and tokenizers
0.22.2 loaded the pinned package and generated output locally. This is a
feasibility result only. It is not claimed as in-OS inference because the
bootable image does not yet contain a userspace Python/runtime environment,
the model package is not yet copied to the runtime disk, and the image does
not provide the required memory budget.

## Consequences

- `make test` validates the model package before running the existing host
  regression tests.
- The default bridge remains honest and does not activate a nonexistent
  backend.
- Full Phase 3 completion still requires a bounded implementation of the
  userspace inference service, a larger runtime disk, a larger memory profile,
  model-file installation into that disk, and an in-boot generation test that
  records real output plus timeout and out-of-memory failures.
- VMware remains outside this acceptance scope.
