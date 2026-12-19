# Third-party notices and license compatibility

SUTRA OS is licensed under **GPL-3.0-or-later** (see `LICENSE`). This file
records every third-party component in the tree, its license, and the
compatibility analysis that made GPL-3.0-or-later a safe choice — so the next
person who adds a dependency can update it instead of guessing.

## 1. Limine bootloader (vendored binaries)

| | |
|---|---|
| Component | Limine bootloader, v12.5.1 (binary branch `v12.x-branch-binary`) |
| Files | `boot/limine/vendor/limine-bios.sys`, `limine-bios-cd.bin`, `limine-uefi-cd.bin`, `BOOTX64.EFI`, `limine` (host deploy utility) |
| License | BSD-2-Clause (Limine's own COPYING, upstream: <https://github.com/limine-bootloader/limine>) |
| GPL-3.0 compatible? | **Yes.** BSD-2-Clause is a permissive license explicitly listed as GPL-compatible by the FSF. |
| Modification status | Unmodified upstream binaries, pinned per ADR-0006. |
| Why the license text is not vendored | The vendor step (documented in `boot/limine/README.md`) pulls the binary branch only; the complete license and source are one `git clone` away from the pinned tag. This notice serves as the attribution the BSD-2-Clause requires. |

## 2. Qwen3-0.6B model package (weights + tokenizer + chat template)

| | |
|---|---|
| Component | Qwen3 language model, BF16, 596,049,920 parameters, 28 layers (`Qwen3ForCausalLM`) |
| Files | `ai/model/model.safetensors`, `tokenizer.json`, `tokenizer_config.json`, `config.json`, `generation_config.json`, `chat_template.jinja` |
| License | Apache License 2.0 (Qwen3 release, Alibaba Cloud / Qwen team) |
| GPL-3.0 compatible? | **Yes.** The FSF classifies Apache-2.0 as compatible with GPL-3.0. |
| Shipped how | A clean clone contains only `MODEL_MANIFEST.json` — the integrity-pinned contract (SHA-256 per file). The ~1.2 GB payload is fetched separately (`scripts/fetch_model.py`) and admitted only on byte-exact hash match, fail-closed. See `ai/model/README.md`. |
| Post-processing note | `config.json` records `unsloth_fixed: true` — the weights were prepared with the Unsloth toolchain (Apache-2.0). The model package is redistributed as received from that pipeline; its terms are Apache-2.0. |

## 3. AI-generated image assets

| | |
|---|---|
| Component | Desktop wallpaper, SUTRA hex-S logo, boot splash, icons, glyphs |
| Files | `user/wallpaper_src.webp`, `user/logo_s.png`, `user/splash.bgra`, `user/bootlogo.bgra`, dock/status-glyph sources and their build scripts under `scripts/gen_*.py` |
| Provenance | Generated with AI image tools **at the project owner's direction** (owner-authored prompts and composition guidance). |
| License | **GPL-3.0-or-later, to the extent copyright subsists.** Purely machine-generated images have uncertain copyright status in several jurisdictions. Where no copyright subsists, the assets are simply freely redistributable — which is consistent with, not in conflict with, this project's GPL. This statement is made rather than left implied. |

## 4. Everything else: original work

- `kernel/`, `user/`, `ai/` (runtime, schema, tools), `scripts/`, `tests/`, and the
  documentation are original work, licensed GPL-3.0-or-later.
- The crypto/TLS code (`user/tls_crypto.h`, `user/tls.h`, `user/tls_ec.h`,
  `user/tls_x509.h`) implements published standards (FIPS 180-4, RFC 2104,
  RFC 5869, RFC 8439, RFC 8446, RFC 8032/5480 parsing) as original freestanding C,
  machine-checked against the published RFC test vectors. Implementing a standard
  from its spec creates no third-party license obligation.
- Fonts, wallpapers and icons are generated procedurally by scripts in `scripts/`
  from parameters in the repo — no third-party font or image source.
- Python tooling uses only the standard library; no third-party Python packages
  are imported by build, test or release scripts.

## 5. Adding a dependency — the rule

Before vendoring or fetching anything new: identify its license, add a row here,
and only proceed if it is GPL-3.0-compatible (or you own it). "It compiles" is
not a compatibility argument. If a dependency is Apache-2.0/MIT/BSD, this file
must name it before the release that ships it.
