#!/usr/bin/env python3
"""Validate the local SUTRA model package without loading tensor payloads.

The validator reads the safetensors header, metadata JSON, and tokenizer
artifacts. Tensor bytes are only hashed for integrity; they are never
materialized in memory. The checked-in manifest is the release contract for a
model package and must match the files on disk before a runtime may activate it.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import struct
import sys
from pathlib import Path


REQUIRED_FILES = (
    "model.safetensors",
    "tokenizer.json",
    "tokenizer_config.json",
    "config.json",
    "generation_config.json",
    "chat_template.jinja",
)


def sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def read_safetensors_header(path: Path) -> tuple[dict, int]:
    with path.open("rb") as stream:
        raw_length = stream.read(8)
        if len(raw_length) != 8:
            raise ValueError("safetensors header length is truncated")
        header_length = struct.unpack("<Q", raw_length)[0]
        if header_length > 64 * 1024 * 1024:
            raise ValueError("safetensors header is unreasonably large")
        raw_header = stream.read(header_length)
        if len(raw_header) != header_length:
            raise ValueError("safetensors header is truncated")
    header = json.loads(raw_header.decode("utf-8"))
    if not isinstance(header, dict):
        raise ValueError("safetensors header is not an object")
    return header, header_length


def load_json(path: Path) -> dict:
    value = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(value, dict):
        raise ValueError(f"{path.name} must contain a JSON object")
    return value


def validate(package: Path, manifest_path: Path) -> list[str]:
    manifest = load_json(manifest_path)
    errors: list[str] = []
    files = manifest.get("files")
    if not isinstance(files, dict):
        return ["manifest.files must be an object"]

    for name in REQUIRED_FILES:
        path = package / name
        entry = files.get(name)
        if not path.is_file():
            errors.append(f"missing required file: {name}")
            continue
        if not isinstance(entry, dict):
            errors.append(f"manifest entry missing: {name}")
            continue
        actual_size = path.stat().st_size
        actual_hash = sha256(path)
        if entry.get("size_bytes") != actual_size:
            errors.append(f"{name}: size mismatch")
        if entry.get("sha256") != actual_hash:
            errors.append(f"{name}: sha256 mismatch")

    model_path = package / "model.safetensors"
    if model_path.is_file():
        try:
            header, header_length = read_safetensors_header(model_path)
            tensors = [key for key in header if key != "__metadata__"]
            expected = manifest.get("safetensors", {})
            if header_length != expected.get("header_bytes"):
                errors.append("model.safetensors: header size mismatch")
            if len(tensors) != expected.get("tensor_count"):
                errors.append("model.safetensors: tensor count mismatch")
            parameters = 0
            data_end = 0
            dtypes: set[str] = set()
            for key in tensors:
                tensor = header[key]
                shape = tensor.get("shape")
                offsets = tensor.get("data_offsets")
                dtype = tensor.get("dtype")
                if not isinstance(shape, list) or not isinstance(offsets, list):
                    errors.append(f"model.safetensors: malformed tensor {key}")
                    continue
                count = 1
                for dimension in shape:
                    count *= dimension
                parameters += count
                data_end = max(data_end, offsets[1])
                dtypes.add(dtype)
            if parameters != expected.get("parameters"):
                errors.append("model.safetensors: parameter count mismatch")
            if data_end != expected.get("tensor_data_bytes"):
                errors.append("model.safetensors: tensor data size mismatch")
            if dtypes != set(expected.get("dtypes", [])):
                errors.append("model.safetensors: dtype set mismatch")
        except (OSError, UnicodeError, ValueError, json.JSONDecodeError) as exc:
            errors.append(f"model.safetensors: {exc}")

    config_path = package / "config.json"
    if config_path.is_file():
        try:
            config = load_json(config_path)
            expected = manifest.get("model_config", {})
            for key in ("model_type", "architectures", "hidden_size",
                        "num_hidden_layers", "vocab_size", "dtype"):
                if config.get(key) != expected.get(key):
                    errors.append(f"config.json: {key} mismatch")
        except (OSError, UnicodeError, ValueError, json.JSONDecodeError) as exc:
            errors.append(f"config.json: {exc}")

    package_size = sum((package / name).stat().st_size
                       for name in REQUIRED_FILES if (package / name).is_file())
    if package_size != manifest.get("package_size_bytes"):
        errors.append("package size mismatch")
    return errors


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("package", nargs="?", type=Path, default=Path("ai/model"))
    parser.add_argument("--manifest", type=Path)
    args = parser.parse_args()
    manifest = args.manifest or args.package / "MODEL_MANIFEST.json"
    # A clean checkout ships the manifest but not the multi-GB payload. Treat a
    # wholly-absent package as SKIP (not provisioned yet) so `make test` runs on
    # a fresh clone; a PARTIAL or corrupt package still fails below (fail-closed).
    if not any((args.package / name).is_file() for name in REQUIRED_FILES):
        print("MODEL PACKAGE ABSENT (clean checkout — not provisioned; "
              "run scripts/fetch_model.py to install it)")
        return 0
    try:
        errors = validate(args.package, manifest)
    except (OSError, UnicodeError, ValueError, json.JSONDecodeError) as exc:
        print(f"MODEL PACKAGE INVALID: {exc}", file=sys.stderr)
        return 1
    if errors:
        print("MODEL PACKAGE INVALID")
        for error in errors:
            print(f"- {error}")
        return 1
    print("MODEL PACKAGE VALID")
    print(f"package={args.package}")
    print(f"manifest={manifest}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
