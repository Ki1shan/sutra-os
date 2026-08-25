# boot/limine

Owns: Limine bootloader configuration (`limine.conf`) and ISO-staging
layout for `build/buddy-os.iso`. Does NOT own kernel-side boot entry
code — that lives in `kernel/arch/x86_64/boot/`. See ADR-0002.

## Pinned version

**Limine v12.5.1** (verified via web search on 2026-08-12 — the specific
patch tag was not trusted from training memory; see ADR-0006 for the
lookup).

## Vendoring (not done in this repo yet)

This sandbox has no network access, so the actual Limine binaries/headers
are NOT present in this repository. Before the build will work, vendor
them on your own machine:

```sh
git clone https://github.com/Limine-Bootloader/Limine.git \
    --branch=v12.x-branch-binary --depth=1 boot/limine/vendor
```

This should produce, at minimum, the following files the Makefile expects
under `boot/limine/vendor/`:
- `limine-bios.sys`
- `limine-bios-cd.bin`
- `limine-uefi-cd.bin`
- `BOOTX64.EFI`
- `limine` (the host-side deploy/install utility)
- `limine.h` — **replace `kernel/include/limine.h` with this official
  version** before trusting a real build. See the warning at the top of
  that file for why.

If `v12.x-branch-binary` no longer exists by the time you read this
(Limine may have moved to a newer major series), check
https://github.com/Limine-Bootloader/Limine/releases for the current
latest stable tag and update this file plus ADR-0006 accordingly — don't
silently substitute a different version without recording it.

## Ownership boundary

`limine.conf` here configures the bootloader. `kernel/arch/x86_64/boot/`
contains the kernel's own entry stub. Neither directory should gain a copy
of the other's files.
