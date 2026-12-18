# Target toolchain

The preferred target profile is a real `x86_64-elf` GCC/binutils pair. Build
and install it using the process in
`docs/development/development-environment.md`, then verify:

```sh
make TARGET_TOOLCHAIN=cross check-target-toolchain
```

The repository also supports Option B, an explicit host-GCC target profile for
environments where the cross-compiler is unavailable:

```sh
make TARGET_TOOLCHAIN=host all
```

Option B retains the freestanding/no-SSE build flags and is suitable for the
current x86_64/QEMU workflow, but it is not a true cross build and should not
be treated as a portability or release-toolchain guarantee.

`HOST_CC` is reserved for native regression tests. Target recipes use
`TARGET_CC`, `TARGET_LD`, `TARGET_OBJCOPY`, and `TARGET_AS`; keeping these
variables separate prevents a host test compiler from being accidentally used
as an undocumented kernel toolchain. The release contract is `toolchain/manifest.json`. It records the target
triple and exact GCC/binutils versions used by the VM release gate. The
checker verifies `-dumpmachine` and version output; it never treats a host
compiler as a cross compiler and never installs or fabricates one.

Release workflow:

```sh
make RELEASE=1 check-release-toolchain
make RELEASE=1 clean-build-verify
make RELEASE=1 vm-release-validate
# or all gates:
make release
```

`make release` is fail-closed. It requires the manifest-matching
`x86_64-elf-*` tools and a real QEMU run reaching `INIT DONE`; use the host
profile only for development and native tests. `build/build-metadata.json`
records the manifest hash, commit, target, compiler identity, and
`SOURCE_DATE_EPOCH`.

### Building the toolchain: path requirements

`scripts/build_toolchain.sh` builds in the current working directory, so it
inherits your path — and two properties of that path matter:

1. **No spaces.** binutils' own build system embeds the source path unquoted
   in generated Makefiles; a path like `/mnt/c/My projects/...` breaks every
   sub-configure (`/bin/bash: /mnt/c/My: No such file or directory`).
2. **Prefer a native Linux filesystem over `/mnt/c`.** DrvFs/9P is
   dramatically slower for the thousands of small compiles binutils and GCC
   perform.

Recommended:

```sh
mkdir -p ~/sutra-toolchain-build/src
cp <repo>/src/*.tar.gz ~/sutra-toolchain-build/src/   # reuse downloaded tarballs
cd ~/sutra-toolchain-build
bash <repo>/scripts/build_toolchain.sh
export PATH="$HOME/sutra-toolchain-build/cross-toolchain/bin:$PATH"
make RELEASE=1 check-release-toolchain
```

The release gates were validated end-to-end with GCC 14.2.0 / binutils 2.43.1
built exactly this way (see `build/build-metadata.json` in a release build).
