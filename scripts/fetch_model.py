#!/usr/bin/env python3
"""Provision the SUTRA model package into ai/model/ and prove its integrity.

A clean clone ships ai/model/MODEL_MANIFEST.json (the pinned release contract)
but NOT the ~1.2 GB payload. This fetches each required file from a
caller-supplied source and verifies its SHA256 against the manifest before it
is committed to ai/model/. It never invents a download location: the publisher
supplies the source via --from or $SUTRA_MODEL_URL, and the manifest hashes are
the guarantee (fail-closed — a byte that does not match is rejected).

  # from a local directory / mounted release
  python3 scripts/fetch_model.py --from /media/sutra-release/model

  # from a base URL (each file fetched as <base>/<name>)
  SUTRA_MODEL_URL=https://example.com/sutra/model python3 scripts/fetch_model.py

Already-present files that match the manifest are left untouched (idempotent);
files that exist but mismatch are refused unless --force. Downloads land in a
temp file and are renamed only after the hash verifies, so an interrupted or
corrupt fetch never leaves a half-written blob that would later pass as real.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import sys
import tempfile
import urllib.parse
import urllib.request
from pathlib import Path

REQUIRED_FILES = (
    "model.safetensors",
    "tokenizer.json",
    "tokenizer_config.json",
    "config.json",
    "generation_config.json",
    "chat_template.jinja",
)


def sha256_stream(reader) -> str:
    digest = hashlib.sha256()
    for chunk in iter(lambda: reader.read(1024 * 1024), b""):
        digest.update(chunk)
    return digest.hexdigest()


def sha256_file(path: Path) -> str:
    with path.open("rb") as stream:
        return sha256_stream(stream)


def open_source(source: str, name: str):
    """Return a binary stream for `name` under `source` (URL base or local dir)."""
    if source.startswith(("http://", "https://")):
        url = source.rstrip("/") + "/" + urllib.parse.quote(name)
        return urllib.request.urlopen(url)  # nosec: caller-supplied release URL
    src = Path(source) / name
    if not src.is_file():
        raise FileNotFoundError(f"source missing {name}: {src}")
    return src.open("rb")


def fetch_one(source: str, dest_dir: Path, name: str, want_hash: str,
              want_size: int, force: bool) -> str:
    """Materialize one file; return 'ok'/'skip'. Raises on any hash/size fault."""
    dest = dest_dir / name
    if dest.is_file():
        if dest.stat().st_size == want_size and sha256_file(dest) == want_hash:
            return "skip"
        if not force:
            raise ValueError(f"{name}: present but does not match manifest "
                             f"(use --force to overwrite)")

    fd, tmp_name = tempfile.mkstemp(dir=str(dest_dir), prefix=f".{name}.", suffix=".part")
    tmp = Path(tmp_name)
    try:
        digest = hashlib.sha256()
        size = 0
        with open_source(source, name) as src, os.fdopen(fd, "wb") as out:
            for chunk in iter(lambda: src.read(1024 * 1024), b""):
                digest.update(chunk)
                size += len(chunk)
                out.write(chunk)
        got = digest.hexdigest()
        if size != want_size:
            raise ValueError(f"{name}: size {size} != manifest {want_size}")
        if got != want_hash:
            raise ValueError(f"{name}: sha256 {got} != manifest {want_hash}")
        os.replace(tmp, dest)  # atomic: only a verified file ever appears
        return "ok"
    finally:
        if tmp.exists():
            tmp.unlink()


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--from", dest="source",
                        default=os.environ.get("SUTRA_MODEL_URL"),
                        help="source: a local directory or an http(s) base URL "
                             "(default: $SUTRA_MODEL_URL)")
    parser.add_argument("--package", type=Path, default=Path("ai/model"),
                        help="destination package dir (default: ai/model)")
    parser.add_argument("--force", action="store_true",
                        help="overwrite present-but-mismatched files")
    args = parser.parse_args()

    manifest_path = args.package / "MODEL_MANIFEST.json"
    if not manifest_path.is_file():
        print(f"ERROR: {manifest_path} not found — cannot verify without the "
              f"pinned contract", file=sys.stderr)
        return 2
    files = json.loads(manifest_path.read_text(encoding="utf-8")).get("files", {})

    if not args.source:
        print("ERROR: no source. Pass --from <dir|url> or set $SUTRA_MODEL_URL.",
              file=sys.stderr)
        return 2

    args.package.mkdir(parents=True, exist_ok=True)
    results = []
    for name in REQUIRED_FILES:
        entry = files.get(name)
        if not isinstance(entry, dict) or "sha256" not in entry:
            print(f"ERROR: manifest has no hash for {name}", file=sys.stderr)
            return 1
        try:
            state = fetch_one(args.source, args.package, name,
                              entry["sha256"], entry["size_bytes"], args.force)
        except Exception as exc:  # noqa: BLE001 — report source/hash faults plainly
            print(f"FAILED {name}: {exc}", file=sys.stderr)
            return 1
        results.append((name, state))
        print(f"  {state:4}  {name}")

    print("MODEL PACKAGE PROVISIONED — every file verified against "
          f"{manifest_path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
