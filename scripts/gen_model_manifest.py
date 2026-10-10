#!/usr/bin/env python3
"""Regenerate ai/model/MODEL_MANIFEST.json from the files actually on disk.

The manifest is the release contract that fetch_model.py and
validate_model_package.py enforce (fail-closed). When the model legitimately
changes — e.g. a new fine-tune swapped in — the pinned bytes change, so the
contract must be re-pinned to the NEW reality. This computes every field the
validator checks, straight from the 6 required files, so a subsequent
`validate_model_package.py` run is guaranteed consistent.

It is the inverse of validate_model_package.py and shares its safetensors
header parse. It pins truth; it does not judge it — architecture/behaviour is
proven separately by ai.tests.test_native_model and the in-OS eval.

  python3 scripts/gen_model_manifest.py                 # writes ai/model/MODEL_MANIFEST.json
  python3 scripts/gen_model_manifest.py --check         # print, do not write (diff aid)
"""

from __future__ import annotations

import argparse
import hashlib
import json
import struct
import sys
from pathlib import Path

# Same ordered contract as fetch_model.py / validate_model_package.py.
REQUIRED_FILES = (
    "model.safetensors",
    "tokenizer.json",
    "tokenizer_config.json",
    "config.json",
    "generation_config.json",
    "chat_template.jinja",
)

# config.json keys the validator compares against manifest.model_config. We copy
# them verbatim so generate->validate is self-consistent regardless of which
# dtype key (dtype/torch_dtype) the exporting transformers version wrote.
CONFIG_KEYS = ("model_type", "architectures", "hidden_size",
               "num_hidden_layers", "vocab_size", "dtype")


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def read_safetensors_header(path: Path) -> tuple[dict, int]:
    with path.open("rb") as stream:
        raw_len = stream.read(8)
        if len(raw_len) != 8:
            raise ValueError("safetensors header length is truncated")
        header_length = struct.unpack("<Q", raw_len)[0]
        if header_length > 64 * 1024 * 1024:
            raise ValueError("safetensors header is unreasonably large")
        raw = stream.read(header_length)
        if len(raw) != header_length:
            raise ValueError("safetensors header is truncated")
    header = json.loads(raw.decode("utf-8"))
    if not isinstance(header, dict):
        raise ValueError("safetensors header is not an object")
    return header, header_length


def safetensors_stats(path: Path) -> dict:
    header, header_length = read_safetensors_header(path)
    tensors = [k for k in header if k != "__metadata__"]
    parameters = 0
    data_end = 0
    dtypes: set[str] = set()
    for key in tensors:
        t = header[key]
        count = 1
        for dim in t["shape"]:
            count *= dim
        parameters += count
        data_end = max(data_end, t["data_offsets"][1])
        dtypes.add(t["dtype"])
    return {
        "header_bytes": header_length,
        "tensor_count": len(tensors),
        "parameters": parameters,
        "tensor_data_bytes": data_end,
        "dtypes": sorted(dtypes),
    }


def build_manifest(package: Path, model_id: str) -> dict:
    for name in REQUIRED_FILES:
        if not (package / name).is_file():
            raise FileNotFoundError(f"missing required file: {name} (place all "
                                    f"6 release files in {package} first)")

    files = {}
    package_size = 0
    for name in REQUIRED_FILES:
        p = package / name
        size = p.stat().st_size
        package_size += size
        files[name] = {"size_bytes": size, "sha256": sha256_file(p)}

    config = json.loads((package / "config.json").read_text(encoding="utf-8"))
    model_config = {k: config.get(k) for k in CONFIG_KEYS}

    return {
        "manifest_version": 1,
        "model_id": model_id,
        "package_size_bytes": package_size,
        "files": files,
        "safetensors": safetensors_stats(package / "model.safetensors"),
        "model_config": model_config,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("package", nargs="?", type=Path, default=Path("ai/model"))
    ap.add_argument("--model-id", default="local-qwen3-bf16",
                    help="model_id label to pin (default: local-qwen3-bf16)")
    ap.add_argument("--check", action="store_true",
                    help="print the manifest to stdout; do not write the file")
    args = ap.parse_args()

    try:
        manifest = build_manifest(args.package, args.model_id)
    except (OSError, ValueError, KeyError, json.JSONDecodeError) as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1

    text = json.dumps(manifest, indent=2) + "\n"
    if args.check:
        sys.stdout.write(text)
        return 0
    out = args.package / "MODEL_MANIFEST.json"
    out.write_text(text, encoding="utf-8")
    print(f"wrote {out}")
    print(f"  model.safetensors sha256 {manifest['files']['model.safetensors']['sha256']}")
    print(f"  parameters={manifest['safetensors']['parameters']} "
          f"tensors={manifest['safetensors']['tensor_count']} "
          f"dtypes={manifest['safetensors']['dtypes']}")
    print("Next: python3 scripts/validate_model_package.py")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
