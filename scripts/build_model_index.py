#!/usr/bin/env python3
"""Build a compact safetensors tensor index for the native SUTRA runtime.

Only the safetensors header is read. The tensor payload is never materialized.
The resulting index is intentionally small enough for the FAT16 runtime disk
and lets a freestanding userspace service locate tensors without implementing a
JSON parser.
"""

from __future__ import annotations

import argparse
import json
import struct
from pathlib import Path


MAGIC = b"SUTIDX1\0"
VERSION = 1
MAX_RANK = 4
DTYPE_BF16 = 1
MAX_U32 = (1 << 32) - 1
RECORD_BYTES = 36
MAX_INDEX_BYTES = 65536


def read_header(path: Path) -> dict:
    with path.open("rb") as stream:
        raw = stream.read(8)
        if len(raw) != 8:
            raise ValueError("safetensors header length is truncated")
        header_len = struct.unpack("<Q", raw)[0]
        header = stream.read(header_len)
        if len(header) != header_len:
            raise ValueError("safetensors header is truncated")
    value = json.loads(header.decode("utf-8"))
    if not isinstance(value, dict):
        raise ValueError("safetensors header is not an object")
    return value


def build(model: Path, output: Path) -> int:
    header = read_header(model)
    records = []
    for name in sorted(key for key in header if key != "__metadata__"):
        tensor = header[name]
        if tensor.get("dtype") != "BF16":
            raise ValueError(f"{name}: only BF16 tensors are supported")
        shape = tensor.get("shape")
        offsets = tensor.get("data_offsets")
        if not isinstance(shape, list) or not isinstance(offsets, list):
            raise ValueError(f"{name}: malformed tensor metadata")
        if len(shape) > MAX_RANK:
            raise ValueError(f"{name}: rank exceeds index capacity")
        if len(offsets) != 2 or any(
                not isinstance(value, int) or value < 0 or value > MAX_U32
                for value in offsets):
            raise ValueError(f"{name}: data_offsets must be two uint32 values")
        if offsets[1] < offsets[0]:
            raise ValueError(f"{name}: data_offsets are reversed")
        if any(not isinstance(dim, int) or dim < 0 or dim > MAX_U32
               for dim in shape):
            raise ValueError(f"{name}: shape dimensions must be uint32 values")
        records.append((name, shape, offsets))

    if len(records) > MAX_U32:
        raise ValueError("tensor count exceeds index capacity")
    index_size = 16 + sum(RECORD_BYTES + len(name.encode("ascii"))
                          for name, _, _ in records)
    if index_size > MAX_INDEX_BYTES:
        raise ValueError("generated index exceeds guest bounded read capacity")

    with output.open("wb") as stream:
        stream.write(MAGIC)
        stream.write(struct.pack("<II", VERSION, len(records)))
        for name, shape, offsets in records:
            encoded = name.encode("ascii")
            if not encoded or len(encoded) > 255:
                raise ValueError(f"{name}: tensor name is too long")
            dims = list(shape) + [0] * (MAX_RANK - len(shape))
            stream.write(struct.pack("<HBBQQIIII", len(encoded), len(shape),
                                     DTYPE_BF16, offsets[0], offsets[1] - offsets[0],
                                     *dims))
            stream.write(encoded)
    return len(records)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("model", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    count = build(args.model, args.output)
    print(f"MODEL INDEX VALID: {count} tensors")
    print(f"output={args.output}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
