"""Host validation for the guest MODEL.IDX wire format."""

from __future__ import annotations

import importlib.util
import json
import re
import struct
from pathlib import Path


ROOT = Path(__file__).parents[2]
SPEC = importlib.util.spec_from_file_location(
    "build_model_index", ROOT / "scripts" / "build_model_index.py")
BUILD_INDEX = importlib.util.module_from_spec(SPEC)
assert SPEC.loader is not None
SPEC.loader.exec_module(BUILD_INDEX)


def test_generated_index_matches_guest_constants(tmp_path):
    model = tmp_path / "tiny.safetensors"
    header = {
        "z": {"dtype": "BF16", "shape": [2, 3], "data_offsets": [6, 18]},
        "a": {"dtype": "BF16", "shape": [3], "data_offsets": [0, 6]},
        "__metadata__": {"format": "pt"},
    }
    encoded = json.dumps(header, separators=(",", ":")).encode()
    model.write_bytes(struct.pack("<Q", len(encoded)) + encoded + bytes(18))
    index = tmp_path / "MODEL.IDX"
    assert BUILD_INDEX.build(model, index) == 2

    data = index.read_bytes()
    assert data[:8] == b"SUTIDX1\0"
    version, count = struct.unpack_from("<II", data, 8)
    assert version == 1
    assert count == 2
    at = 16
    records = []
    for _ in range(count):
        name_len, rank, dtype, offset, size, *dims = struct.unpack_from(
            "<HBBQQIIII", data, at)
        at += 36
        name = data[at:at + name_len].decode("ascii")
        at += name_len
        records.append((name, rank, dtype, offset, size, dims))
    assert at == len(data)
    assert records == [
        ("a", 1, 1, 0, 6, [3, 0, 0, 0]),
        ("z", 2, 1, 6, 12, [2, 3, 0, 0]),
    ]
    # These are the guest's bounded format constants: 8-byte magic/header,
    # 36-byte records, BF16=1, and at most four dimensions.
    assert BUILD_INDEX.MAGIC == b"SUTIDX1\0"
    assert BUILD_INDEX.RECORD_BYTES == 36
    assert BUILD_INDEX.DTYPE_BF16 == 1
    assert BUILD_INDEX.MAX_RANK == 4
    guest = (ROOT / "user" / "qwen_runtime.c").read_text(encoding="utf-8")
    assert re.search(r'#define\s+INDEX_MAGIC\s+"SUTIDX1\\0"', guest)
    assert int(re.search(r"#define\s+INDEX_RECORD_BYTES\s+(\d+)u", guest).group(1)) == 36
    assert int(re.search(r"#define\s+INDEX_DTYPE_BF16\s+(\d+)u", guest).group(1)) == 1
    assert int(re.search(r"#define\s+INDEX_MAX_RANK\s+(\d+)u", guest).group(1)) == 4


def test_guest_phase3_streaming_contract():
    guest = (ROOT / "user" / "qwen_runtime.c").read_text(encoding="utf-8")
    header = (ROOT / "user" / "qwen_runtime.h").read_text(encoding="utf-8")
    assert re.search(r"#define\s+QWEN_RUNTIME_HIDDEN_ELEMENTS\s+1024u", header)
    assert re.search(
        r"#define\s+QWEN_RUNTIME_MAX_ELEMENTS\s+QWEN_RUNTIME_HIDDEN_ELEMENTS",
        header,
    )
    assert re.search(r"#define\s+QWEN_RUNTIME_STREAM_CHUNK_ELEMENTS\s+64u", header)
    assert re.search(r"g_stream_chunk\[QWEN_RUNTIME_STREAM_CHUNK_BYTES\]", guest)
    assert "g_rms_values[QWEN_RUNTIME_MAX_ELEMENTS]" in guest
    assert "g_real_weight[QWEN_RUNTIME_MAX_ELEMENTS * 2u]" in guest
    assert "add_sat_i64" in guest
    assert "qwen_runtime_stream_bf16" in guest
    assert "qwen_runtime_stream_projection_dot" in guest
    # A projection row is read in 128-byte windows; the API rejects larger
    # requests instead of silently allocating a full tensor.
    assert "elements > QWEN_RUNTIME_HIDDEN_ELEMENTS" in guest
    assert "columns > QWEN_RUNTIME_HIDDEN_ELEMENTS" in guest


def test_guest_phase3_real_projection_gate_contract():
    guest = (ROOT / "user" / "qwen_runtime.c").read_text(encoding="utf-8")
    # The guest gate must consume a bounded real embedding slice and exercise
    # production layer-0 projection rows, without turning this into inference.
    assert "g_projection_hidden[QWEN_RUNTIME_HIDDEN_ELEMENTS * 2u]" in guest
    assert '"model.embed_tokens.weight"' in guest
    for tensor in (
        "model.layers.0.self_attn.q_proj.weight",
        "model.layers.0.self_attn.k_proj.weight",
        "model.layers.0.self_attn.v_proj.weight",
    ):
        assert tensor in guest
    assert "[qwen] REAL PROJECTION PASS" in guest
    assert "[qwen] REAL PROJECTION FAIL" in guest
    assert "QWEN_RUNTIME_HIDDEN_ELEMENTS, g_projection_hidden" in guest
    assert "INFERENCE NOT CLAIMED" in guest


def test_guest_phase4_ffn_swiglu_gate_contract():
    guest = (ROOT / "user" / "qwen_runtime.c").read_text(encoding="utf-8")
    header = (ROOT / "user" / "qwen_runtime.h").read_text(encoding="utf-8")
    assert re.search(r"#define\s+QWEN_RUNTIME_FFN_ELEMENTS\s+3072u", header)
    for buffer_name in (
        "g_ffn_gate[QWEN_RUNTIME_FFN_ELEMENTS]",
        "g_ffn_up[QWEN_RUNTIME_FFN_ELEMENTS]",
        "g_ffn_activation[QWEN_RUNTIME_FFN_ELEMENTS]",
    ):
        assert buffer_name in guest
    for tensor in (
        "model.layers.0.mlp.gate_proj.weight",
        "model.layers.0.mlp.up_proj.weight",
        "model.layers.0.mlp.down_proj.weight",
    ):
        assert tensor in guest
    assert "q16_silu" in guest
    assert "add_sat_i64" in guest
    assert "qwen_runtime_stream_ffn_swiglu" in guest
    assert "[qwen] REAL FFN PASS" in guest
    assert "[qwen] REAL FFN FAIL" in guest


def test_guest_phase3_generation_contract_is_explicitly_bounded():
    guest = (ROOT / "user" / "qwen_runtime.c").read_text(encoding="utf-8")
    header = (ROOT / "user" / "qwen_runtime.h").read_text(encoding="utf-8")
    assert re.search(r"#define\s+QWEN_RUNTIME_MAX_KV_TOKENS\s+QWEN_RUNTIME_MAX_CONTEXT_TOKENS", header)
    assert re.search(r"#define\s+QWEN_RUNTIME_MAX_CONTEXT_TOKENS\s+32768u", header)
    assert re.search(r"#define\s+QWEN_RUNTIME_MAX_GENERATED_TOKENS\s+32768u", header)
    assert re.search(r"#define\s+QWEN_RUNTIME_MAX_VOCAB_ROWS\s+151936u", header)
    assert "g_k_cache[QWEN_RUNTIME_LAYER_COUNT]" in guest
    assert "qwen_runtime_stream_greedy_token" in guest
    assert "model.norm.weight" in guest
    assert "model.embed_tokens.weight" in guest
    assert "QWEN_STREAM_EOS" in guest
    assert "[qwen] GENERATED TOKEN " in guest
    assert "QWEN_STREAM_LIMIT" in guest
    # The implementation must not silently wrap a full cache.
    assert "g_cache_len = 0u" in guest


def test_guest_tokenizer_sampling_and_full_stack_contract_is_explicit():
    guest = (ROOT / "user" / "qwen_runtime.c").read_text(encoding="utf-8")
    header = (ROOT / "user" / "qwen_runtime.h").read_text(encoding="utf-8")
    service = (ROOT / "user" / "ai_service.c").read_text(encoding="utf-8")
    assert "QWEN_RUNTIME_LAYER_COUNT 28u" in header
    assert "QWEN_RUNTIME_MAX_CONTEXT_TOKENS 32768u" in header
    assert "QWEN_RUNTIME_MAX_VOCAB_ROWS 151936u" in header
    assert "qwen_runtime_set_token_ids" in guest
    assert "qwen_runtime_decode_bpe_ids" in guest
    assert "'Q','B','P','E','1'" in guest
    assert "qwen_runtime_sample_logits" in guest
    assert "qwen_runtime_stream_all_layers" in guest
    assert "QWEN_STREAM_UNSUPPORTED" in header
    assert "QWEN_RUNTIME_TOKENIZER_REQUIRED_FLAGS" in header
    assert "qwen_tokenizer_tables_valid" in guest
    assert "QWEN_STREAM_UNSUPPORTED" in guest
    assert "does not" in header and "normalize input" in header
    assert "does not parse tokenizer.json" in header
    assert "qwen_runtime_stream_all_layers_controlled" in header
    assert "QWEN_RUNTIME_EOS_TOKEN 151645u" in header
    assert "g_resident_state = QWEN_RESIDENT_UNINITIALIZED" in guest
    assert "selected == QWEN_RUNTIME_EOS_TOKEN" in service
    assert "NATIVE FULL LOGITS rows=" in service


def test_guest_full_stack_traverses_every_layer_with_streamed_names():
    guest = (ROOT / "user" / "qwen_runtime.c").read_text(encoding="utf-8")
    assert "for (uint32_t layer = 0u; layer < QWEN_RUNTIME_LAYER_COUNT; layer++)" in guest
    assert "model.layers." in guest
    for suffix in (
        ".input_layernorm.weight",
        ".self_attn.q_proj.weight",
        ".self_attn.k_proj.weight",
        ".self_attn.v_proj.weight",
        ".self_attn.o_proj.weight",
        ".post_attention_layernorm.weight",
        ".mlp.gate_proj.weight",
        ".mlp.up_proj.weight",
        ".mlp.down_proj.weight",
    ):
        assert suffix in guest
    assert "process_position(layer, token," in guest
    assert "return QWEN_STREAM_NOT_FOUND;" in guest


def test_guest_limits_are_static_and_generation_is_multi_token():
    header = (ROOT / "user" / "qwen_runtime.h").read_text(encoding="utf-8")
    guest = (ROOT / "user" / "qwen_runtime.c").read_text(encoding="utf-8")
    assert re.search(r"#define\s+QWEN_RUNTIME_STREAM_CHUNK_ELEMENTS\s+64u", header)
    assert re.search(r"#define\s+QWEN_RUNTIME_MAX_CONTEXT_TOKENS\s+32768u", header)
    assert re.search(r"#define\s+QWEN_RUNTIME_MAX_GENERATED_TOKENS\s+32768u", header)
    assert "for (uint32_t i = 0; i < token_count; i++)" in guest
    assert "model.embed_tokens.weight" in guest
    assert "qwen_runtime_stream_all_layers" in guest
    assert "QWEN_STREAM_EOS" in guest


def test_chat_prompt_and_generation_budget_fit_kv_cache_before_prefill():
    header = (ROOT / "user" / "qwen_runtime.h").read_text(encoding="utf-8")
    service = (ROOT / "user" / "ai_service.c").read_text(encoding="utf-8")
    assert re.search(r"#define\s+QWEN_RUNTIME_KV_CACHE_TOKENS\s+2048u", header)
    assert "n_prompt > QWEN_RUNTIME_KV_CACHE_TOKENS" in service
    assert "max_tokens > QWEN_RUNTIME_KV_CACHE_TOKENS - n_prompt" in service
