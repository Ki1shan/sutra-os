# SUTRA OS

SUTRA OS is a native x86_64 operating-system project with a kernel,
userspace, capability security, filesystem support, and an OS-side AI
bridge.

## Project structure

- `kernel/` - kernel memory management, scheduling, SMP, IPC, devices, and networking.
- `user/` - freestanding userspace programs and AI services.
- `ai/` - host-side AI protocol, runtime boundary, configuration, and model assets.
- `boot/` - Limine bootloader configuration and vendored boot files.
- `tests/` - host regression tests and QEMU integration tests.
- `docs/` - architecture, development, and release documentation.

## Build and test

Build the kernel and userspace:

```sh
make all
```

Generate the bootable ISO:

```sh
make iso
```

Run the host regression suite:

```sh
make test
```

The current AI developer-preview release baseline is documented in
`docs/release/sutra-ai-developer-preview.md`. It is intended for VirtualBox
and other supported virtual machines only; no bare-metal installation is
required.
