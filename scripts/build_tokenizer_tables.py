#!/usr/bin/env python3
"""Compile tokenizer.json into a compact, freestanding-loadable table (SUTOK1).

The guest AI service does not parse tokenizer.json (11 MB, needs a JSON parser and
malloc). Instead this host tool emits a flat binary the guest loads into
`struct qwen_runtime_tokenizer` with pointer fixups only — no parsing, no
allocation, rejectable before any token is emitted.

Symbol representation (verified against qwen_byte_symbol in qwen_runtime.c):
the GPT-2/Qwen reversible byte alphabet maps each byte 0..255 to a unicode
codepoint in [33..323], and that codepoint IS the guest "byte-symbol". So each
character of a vocab/merge string maps directly to its unicode codepoint as a
uint16 symbol. Added-token content matches raw input bytes, so its symbols are
the byte-symbols of the token's literal UTF-8 bytes.

Binary layout (all little-endian):
    magic[8]   = "SUTOK1\0\0"
    u32 version           = 1
    u32 flags             = QWEN_RUNTIME_TOKENIZER_REQUIRED_FLAGS (0x0F)
    u32 vocab_count
    u32 merge_count
    u32 added_count
    u32 pool_len          (total uint16 symbols in the pool)
    u16 pool[pool_len]
    vocab_count  x { u32 token_id, u32 sym_off, u16 sym_len }
    added_count  x { u32 token_id, u32 sym_off, u16 sym_len }
    merge_count  x { u32 rank, u32 left_off, u16 left_len, u32 right_off, u16 right_len }
"""

from __future__ import annotations

import argparse
import json
import struct
import sys
from pathlib import Path

MAGIC = b"SUTOK1\0\0"
VERSION = 1
# Mirror QWEN_RUNTIME_TOKENIZER_* in qwen_runtime.h.
FLAG_TABLES_GENERATED = 0x01
FLAG_BYTE_BPE = 0x02
FLAG_INPUT_NFC = 0x04
FLAG_INPUT_PRETOKENIZED = 0x08
REQUIRED_FLAGS = (FLAG_TABLES_GENERATED | FLAG_BYTE_BPE |
                  FLAG_INPUT_NFC | FLAG_INPUT_PRETOKENIZED)

# Guest static-table ceilings (QWEN_RUNTIME_MAX_BPE_* in qwen_runtime.h).
MAX_VOCAB = 151936
MAX_MERGES = 151387
MAX_SYMBOL = 511
MAX_PIECE = 8192  # QWEN_RUNTIME_MAX_BPE_SYMBOLS


def gpt2_byte_to_codepoint() -> dict[int, int]:
    """GPT-2 bytes_to_unicode: byte -> codepoint, identical to qwen_byte_symbol."""
    printable = (list(range(33, 127)) + list(range(161, 173)) +
                 list(range(174, 256)))
    mapping = {b: b for b in printable}
    extension = 0
    for b in range(256):
        if b not in mapping:
            mapping[b] = 256 + extension
            extension += 1
    return mapping


def piece_to_symbols(piece: str) -> list[int]:
    """A vocab/merge string is already in the GPT-2 alphabet; each char's
    codepoint is its byte-symbol. Reject anything outside the guest range."""
    symbols = [ord(ch) for ch in piece]
    for value in symbols:
        if value > MAX_SYMBOL:
            raise ValueError("symbol %d outside guest range (piece %r)"
                             % (value, piece))
    return symbols


def added_content_to_symbols(content: str, b2c: dict[int, int]) -> list[int]:
    """Added tokens match raw input bytes: encode content to UTF-8 and map each
    byte through the byte-symbol table."""
    return [b2c[b] for b in content.encode("utf-8")]


def build(tokenizer_path: Path, output: Path) -> tuple[int, int, int]:
    data = json.loads(tokenizer_path.read_text(encoding="utf-8"))
    model = data.get("model")
    if not isinstance(model, dict) or model.get("type") != "BPE":
        raise ValueError("tokenizer.json is not a BPE model")
    vocab = model.get("vocab")
    merges = model.get("merges")
    if not isinstance(vocab, dict) or not isinstance(merges, list):
        raise ValueError("tokenizer.json missing model.vocab/model.merges")
    b2c = gpt2_byte_to_codepoint()

    pool: list[int] = []
    pool_index: dict[tuple[int, ...], int] = {}

    def intern(symbols: list[int]) -> tuple[int, int]:
        key = tuple(symbols)
        if len(symbols) > MAX_PIECE:
            raise ValueError("piece longer than guest maximum")
        off = pool_index.get(key)
        if off is None:
            off = len(pool)
            pool.extend(symbols)
            pool_index[key] = off
        return off, len(symbols)

    # ----- vocab: token string -> id (sorted by id for deterministic output) --
    vocab_records = []
    for token, token_id in sorted(vocab.items(), key=lambda kv: kv[1]):
        if not isinstance(token_id, int) or not 0 <= token_id < MAX_VOCAB:
            raise ValueError("token id %r out of range" % (token_id,))
        symbols = piece_to_symbols(token)
        if not symbols:
            raise ValueError("empty vocab token for id %d" % token_id)
        off, length = intern(symbols)
        vocab_records.append((token_id, off, length))
    if len(vocab_records) > MAX_VOCAB:
        raise ValueError("vocab exceeds guest capacity")

    # ----- merges: "left right" with rank = list order -----------------------
    merge_records = []
    for rank, entry in enumerate(merges):
        if isinstance(entry, list) and len(entry) == 2:
            left_s, right_s = entry
        elif isinstance(entry, str):
            left_s, right_s = entry.split(" ", 1)
        else:
            raise ValueError("merge %d is malformed" % rank)
        left = piece_to_symbols(left_s)
        right = piece_to_symbols(right_s)
        if not left or not right:
            raise ValueError("merge %d has an empty side" % rank)
        loff, llen = intern(left)
        roff, rlen = intern(right)
        merge_records.append((rank, loff, llen, roff, rlen))
    if len(merge_records) > MAX_MERGES:
        raise ValueError("merge table exceeds guest capacity")

    # ----- added / special tokens --------------------------------------------
    added_records = []
    for entry in data.get("added_tokens", []):
        content = entry.get("content")
        token_id = entry.get("id")
        if not isinstance(content, str) or not isinstance(token_id, int):
            raise ValueError("malformed added_token entry")
        if not 0 <= token_id < MAX_VOCAB:
            raise ValueError("added token id %r out of range" % (token_id,))
        symbols = added_content_to_symbols(content, b2c)
        if not symbols:
            raise ValueError("empty added token content for id %d" % token_id)
        off, length = intern(symbols)
        added_records.append((token_id, off, length))

    if len(pool) > 0xFFFFFFFF:
        raise ValueError("symbol pool too large for a u32 offset")

    with output.open("wb") as stream:
        stream.write(MAGIC)
        stream.write(struct.pack("<IIIII", VERSION, REQUIRED_FLAGS,
                                 len(vocab_records), len(merge_records),
                                 len(added_records)))
        stream.write(struct.pack("<I", len(pool)))
        stream.write(struct.pack("<%dH" % len(pool), *pool) if pool else b"")
        for token_id, off, length in vocab_records:
            stream.write(struct.pack("<IIH", token_id, off, length))
        for token_id, off, length in added_records:
            stream.write(struct.pack("<IIH", token_id, off, length))
        for rank, loff, llen, roff, rlen in merge_records:
            stream.write(struct.pack("<IIHIH", rank, loff, llen, roff, rlen))

    return len(vocab_records), len(merge_records), len(added_records)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tokenizer", type=Path,
                        help="path to tokenizer.json")
    parser.add_argument("output", type=Path, help="output SUTOK1 table path")
    args = parser.parse_args()
    try:
        vocab, merges, added = build(args.tokenizer, args.output)
    except (OSError, ValueError, json.JSONDecodeError) as exc:
        print("TOKENIZER TABLE INVALID: %s" % exc, file=sys.stderr)
        return 1
    print("TOKENIZER TABLE VALID: vocab=%d merges=%d added=%d" %
          (vocab, merges, added))
    print("output=%s (%d bytes)" % (args.output, args.output.stat().st_size))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
