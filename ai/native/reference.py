"""Reference BF16 kernels and bounded Qwen3 real-weight projection gates.

The implementation is deliberately dependency-free so it can run in the same
environment as the model-package validator.  It is a correctness oracle for
the eventual userspace kernels; it is not a claim that the 600M parameter
package can run in the current guest.
"""

from __future__ import annotations

import json
import hashlib
import math
import struct
import unicodedata
from pathlib import Path
from typing import Callable, Optional


class SafetensorsReader:
    """Small dependency-free reader for the checked-in BF16 model package.

    The reader only handles the subset needed by the host Phase 3 gate:
    contiguous BF16 tensors in one safetensors file.  It deliberately reads
    tensor bytes on demand rather than loading the model into memory.
    """

    def __init__(self, path: Path, *, expected_tensor_count: int = 310):
        self.path = Path(path)
        self.file_size = self.path.stat().st_size
        with self.path.open("rb") as stream:
            prefix = stream.read(8)
            if len(prefix) != 8:
                raise ValueError("safetensors file is missing its header length")
            self.header_bytes = struct.unpack("<Q", prefix)[0]
            if self.header_bytes > self.file_size - 8:
                raise ValueError("safetensors header extends past the file")
            try:
                self.header = json.loads(stream.read(self.header_bytes))
            except (UnicodeDecodeError, json.JSONDecodeError) as exc:
                raise ValueError("invalid safetensors JSON header") from exc

        if not isinstance(self.header, dict):
            raise ValueError("safetensors header must be an object")
        self.tensors = {
            name: metadata for name, metadata in self.header.items()
            if name != "__metadata__"
        }
        if expected_tensor_count is not None and len(self.tensors) != expected_tensor_count:
            raise ValueError(
                f"expected {expected_tensor_count} tensors, found {len(self.tensors)}"
            )
        self._validate_tensors()

    def _validate_tensors(self) -> None:
        cursor = 0
        for name, metadata in self.tensors.items():
            if not isinstance(name, str) or not isinstance(metadata, dict):
                raise ValueError("invalid tensor entry in safetensors header")
            if metadata.get("dtype") != "BF16":
                raise ValueError(f"tensor {name!r} is not BF16")
            shape = metadata.get("shape")
            offsets = metadata.get("data_offsets")
            if (not isinstance(shape, list) or
                    not all(isinstance(value, int) and not isinstance(value, bool)
                            and value >= 0 for value in shape)):
                raise ValueError(f"invalid shape for tensor {name!r}")
            if (not isinstance(offsets, list) or len(offsets) != 2 or
                    not all(isinstance(value, int) and not isinstance(value, bool)
                            and value >= 0 for value in offsets)):
                raise ValueError(f"invalid offsets for tensor {name!r}")
            start, end = offsets
            elements = math.prod(shape)
            if start != cursor or end - start != elements * 2:
                raise ValueError(f"non-contiguous or incorrectly sized tensor {name!r}")
            cursor = end
        self.tensor_data_bytes = cursor
        if 8 + self.header_bytes + cursor != self.file_size:
            raise ValueError("safetensors data does not fill the file")

    @property
    def tensor_count(self) -> int:
        return len(self.tensors)

    @property
    def parameters(self) -> int:
        return sum(math.prod(metadata["shape"]) for metadata in self.tensors.values())

    @property
    def dtypes(self) -> tuple[str, ...]:
        return tuple(sorted({metadata["dtype"] for metadata in self.tensors.values()}))

    def tensor_info(self, name: str) -> dict:
        try:
            return self.tensors[name]
        except KeyError as exc:
            raise KeyError(f"unknown tensor {name!r}") from exc

    def read_tensor_bytes(self, name: str, start: int = 0,
                          count: int | None = None) -> bytes:
        metadata = self.tensor_info(name)
        elements = math.prod(metadata["shape"])
        if count is None:
            count = elements - start
        if (not isinstance(start, int) or not isinstance(count, int) or
                isinstance(start, bool) or isinstance(count, bool) or
                start < 0 or count < 0 or start + count > elements):
            raise ValueError("tensor slice is outside the tensor")
        offset = metadata["data_offsets"][0] + start * 2
        with self.path.open("rb") as stream:
            stream.seek(8 + self.header_bytes + offset)
            data = stream.read(count * 2)
        if len(data) != count * 2:
            raise ValueError("tensor slice extends past the file")
        return data

    def read_tensor_slice(self, name: str, start: int = 0,
                          count: int | None = None) -> list[int]:
        """Seek to and decode a tensor slice as little-endian BF16 bit patterns."""
        data = self.read_tensor_bytes(name, start, count)
        return list(struct.unpack("<" + "H" * (len(data) // 2), data))


# Keep the spelling used by the file format available to callers.
SafeTensorsReader = SafetensorsReader


def bf16_to_float(value: int) -> float:
    """Expand one IEEE-754 BF16 bit pattern to a Python float."""
    return struct.unpack("<f", struct.pack("<I", (value & 0xFFFF) << 16))[0]


def float_to_bf16(value: float) -> int:
    """Round float32 to BF16 using round-to-nearest-even."""
    bits = struct.unpack("<I", struct.pack("<f", float(value)))[0]
    rounded = bits + 0x7FFF + ((bits >> 16) & 1)
    return (rounded >> 16) & 0xFFFF


def bf16_matmul(lhs: list[int], rhs: list[int], rows: int, inner: int,
                cols: int) -> list[int]:
    if len(lhs) != rows * inner or len(rhs) != inner * cols:
        raise ValueError("matmul shape does not match buffers")
    out = []
    for row in range(rows):
        for col in range(cols):
            total = 0.0
            for k in range(inner):
                total += (bf16_to_float(lhs[row * inner + k]) *
                          bf16_to_float(rhs[k * cols + col]))
            out.append(float_to_bf16(total))
    return out


def rms_norm(values: list[int], weight: list[int], epsilon: float = 1e-6) -> list[int]:
    if len(values) != len(weight):
        raise ValueError("rms_norm shape does not match buffers")
    mean_square = sum(bf16_to_float(v) ** 2 for v in values) / len(values)
    scale = 1.0 / math.sqrt(mean_square + epsilon)
    return [float_to_bf16(bf16_to_float(v) * scale * bf16_to_float(w))
            for v, w in zip(values, weight)]


def silu(value: float) -> float:
    return value / (1.0 + math.exp(-value))


def softmax(values: list[float]) -> list[float]:
    peak = max(values)
    exps = [math.exp(v - peak) for v in values]
    total = sum(exps)
    return [v / total for v in exps]


def qwen_style_layer(tokens: list[list[int]], norm: list[int],
                     qkv: list[int], proj: list[int], gate: list[int],
                     up: list[int], down: list[int], *,
                     hidden: int, intermediate: int) -> list[list[int]]:
    """Run one bounded decoder layer with single-head causal attention.

    Weights are row-major and all input/output storage is BF16.  Accumulation
    is float32, matching the safe baseline for a future x86 implementation.
    """
    sequence = [rms_norm(row, norm) for row in tokens]
    q = [bf16_matmul(row, qkv, 1, hidden, hidden * 3) for row in sequence]
    outputs = []
    for position, packed in enumerate(q):
        query = packed[:hidden]
        keys = [q[i][hidden:hidden * 2] for i in range(position + 1)]
        values = [q[i][hidden * 2:] for i in range(position + 1)]
        scores = [sum(bf16_to_float(a) * bf16_to_float(b)
                      for a, b in zip(query, key)) / math.sqrt(hidden)
                 for key in keys]
        probs = softmax(scores)
        attended = [float_to_bf16(sum(p * bf16_to_float(value[i])
                                      for p, value in zip(probs, values)))
                    for i in range(hidden)]
        projected = bf16_matmul(attended, proj, 1, hidden, hidden)
        residual = [float_to_bf16(bf16_to_float(tokens[position][i]) +
                                  bf16_to_float(projected[i]))
                    for i in range(hidden)]
        normalized = rms_norm(residual, norm)
        gated = bf16_matmul(normalized, gate, 1, hidden, intermediate)
        raised = bf16_matmul(normalized, up, 1, hidden, intermediate)
        mixed = [float_to_bf16(silu(bf16_to_float(a)) * bf16_to_float(b))
                 for a, b in zip(gated, raised)]
        feed_forward = bf16_matmul(mixed, down, 1, intermediate, hidden)
        outputs.append([float_to_bf16(bf16_to_float(residual[i]) +
                                      bf16_to_float(feed_forward[i]))
                        for i in range(hidden)])
    return outputs


def _streamed_projection(reader: SafetensorsReader, name: str,
                          values: list[int], rows: int) -> list[int]:
    """Multiply a bounded number of rows without retaining a weight matrix."""
    shape = reader.tensor_info(name)["shape"]
    if len(shape) != 2 or shape[1] != len(values) or not 0 <= rows <= shape[0]:
        raise ValueError(f"projection shape mismatch for {name!r}")
    result = []
    for row in range(rows):
        weights = reader.read_tensor_slice(name, row * shape[1], shape[1])
        total = sum(bf16_to_float(a) * bf16_to_float(b)
                    for a, b in zip(weights, values))
        result.append(float_to_bf16(total))
    return result


def _streamed_projection_batch(reader: SafetensorsReader, name: str,
                               values: list[list[int]], rows: int,
                               chunk_rows: int = 32) -> list[list[int]]:
    """Project several vectors while retaining only one weight chunk.

    Safetensors tensors are row-major.  Reading a contiguous chunk is
    substantially cheaper than seeking once per row, while the chunk remains
    small enough that this never turns a model tensor into an in-memory
    matrix.
    """
    shape = reader.tensor_info(name)["shape"]
    if (len(shape) != 2 or shape[1] == 0 or
            any(len(row) != shape[1] for row in values) or
            not 0 <= rows <= shape[0]):
        raise ValueError(f"projection shape mismatch for {name!r}")
    if not isinstance(chunk_rows, int) or isinstance(chunk_rows, bool) or chunk_rows < 1:
        raise ValueError("chunk_rows must be positive")
    result = [[0] * rows for _ in values]
    for first in range(0, rows, chunk_rows):
        count = min(chunk_rows, rows - first)
        weights = reader.read_tensor_slice(name, first * shape[1],
                                           count * shape[1])
        for offset in range(count):
            weight_row = weights[offset * shape[1]:(offset + 1) * shape[1]]
            for token, vector in enumerate(values):
                total = sum(bf16_to_float(a) * bf16_to_float(b)
                            for a, b in zip(weight_row, vector))
                result[token][first + offset] = float_to_bf16(total)
    return result


def _add_vectors(left: list[int], right: list[int]) -> list[int]:
    if len(left) != len(right):
        raise ValueError("vector shape mismatch")
    return [float_to_bf16(bf16_to_float(a) + bf16_to_float(b))
            for a, b in zip(left, right)]


def _bf16_checksum(rows: list[list[int]]) -> str:
    """Checksum BF16 bit patterns, making the host oracle reproducible."""
    packed = b"".join(struct.pack("<H", value & 0xFFFF)
                      for row in rows for value in row)
    return hashlib.sha256(packed).hexdigest()


def _numpy_bf16(data: bytes):
    """Decode a bounded BF16 byte chunk without retaining its source bytes."""
    import numpy as np
    values = np.frombuffer(data, dtype="<u2")
    # NumPy has no BF16 dtype on all supported host versions.
    return (values.astype(np.uint32) << 16).view("<f4")


def _numpy_projection_batch(reader: SafetensorsReader, name: str,
                            values, rows: int, chunk_rows: int,
                            should_stop: Optional[Callable[[], None]] = None):
    """Project vectors while retaining only one on-disk weight chunk.

    This is intentionally a streaming implementation: the largest temporary
    allocation is ``chunk_rows * input_width * 2`` bytes plus the output.
    """
    import numpy as np
    shape = reader.tensor_info(name)["shape"]
    if len(shape) != 2 or shape[1] != values.shape[1] or not 0 < rows <= shape[0]:
        raise ValueError(f"projection shape mismatch for {name!r}")
    result = np.empty((values.shape[0], rows), dtype=np.float32)
    for first in range(0, rows, chunk_rows):
        if should_stop is not None:
            should_stop()
        count = min(chunk_rows, rows - first)
        weights = _numpy_bf16(reader.read_tensor_bytes(
            name, first * shape[1], count * shape[1])).reshape(count, shape[1])
        result[:, first:first + count] = values @ weights.T
    return result


def _numpy_rms_norm(values, weight, epsilon):
    import numpy as np
    scale = 1.0 / np.sqrt(np.mean(values * values, axis=1, keepdims=True) + epsilon)
    return values * scale * weight


def _numpy_rope(values, positions, head_dim, theta):
    import numpy as np
    half = head_dim // 2
    frequencies = theta ** (-np.arange(0, half, dtype=np.float32) * (2.0 / head_dim))
    angles = positions[:, None] * frequencies[None, :]
    cosine, sine = np.cos(angles), np.sin(angles)
    left, right = values[..., :half], values[..., half:]
    rotation = cosine[:, None, :], sine[:, None, :]
    return np.concatenate((left * rotation[0] - right * rotation[1],
                           left * rotation[1] + right * rotation[0]), axis=-1)


def _numpy_logits_argmax(reader: SafetensorsReader, name: str, hidden,
                         chunk_rows: int,
                         should_stop: Optional[Callable[[], None]] = None):
    """Stream tied embedding rows and return a deterministic argmax/checksum."""
    import numpy as np
    shape = reader.tensor_info(name)["shape"]
    digest = hashlib.sha256()
    best_id, best_value = 0, -float("inf")
    for first in range(0, shape[0], chunk_rows):
        if should_stop is not None:
            should_stop()
        count = min(chunk_rows, shape[0] - first)
        weights = _numpy_bf16(reader.read_tensor_bytes(
            name, first * shape[1], count * shape[1])).reshape(count, shape[1])
        logits = weights @ hidden
        digest.update(np.asarray(logits, dtype="<f4").tobytes())
        local = int(np.argmax(logits))
        value = float(logits[local])
        # Strict comparison preserves the lowest vocabulary id on ties.
        if value > best_value:
            best_id, best_value = first + local, value
    return best_id, best_value, digest.hexdigest()


def _numpy_logits_full(reader: SafetensorsReader, name: str, hidden,
                       chunk_rows: int,
                       should_stop: Optional[Callable[[], None]] = None):
    """Stream the complete tied lm-head without retaining model weights."""
    import numpy as np
    shape = reader.tensor_info(name)["shape"]
    logits = np.empty(shape[0], dtype=np.float32)
    digest = hashlib.sha256()
    for first in range(0, shape[0], chunk_rows):
        if should_stop is not None:
            should_stop()
        count = min(chunk_rows, shape[0] - first)
        weights = _numpy_bf16(reader.read_tensor_bytes(
            name, first * shape[1], count * shape[1])).reshape(count, shape[1])
        values = np.asarray(weights @ hidden, dtype=np.float32)
        logits[first:first + count] = values
        digest.update(values.astype("<f4", copy=False).tobytes())
    return logits, digest.hexdigest()


def qwen3_host_generate(
        reader: SafetensorsReader, token_ids: list[int], *,
        max_new_tokens: int = 1, max_context: int = 8, chunk_rows: int = 256,
        rope_theta: float = 1_000_000.0, epsilon: float = 1e-6,
        should_stop: Optional[Callable[[], None]] = None,
        return_full_logits: bool = False,
        return_hidden: bool = False,
        return_layer_hidden: bool = False) -> dict:
    """Run all 28 Qwen3 layers and greedily generate bounded host tokens.

    Every projection and tied-lm-head read is streamed from the safetensors
    file.  ``max_context`` is a deliberate safety bound; this reference
    recomputes the complete bounded prefix for each generated token rather
    than retaining a KV cache.  The default profile is therefore a short,
    measurable correctness gate, not a production serving implementation.
    ``return_full_logits`` and ``return_hidden`` expose the exact host
    tensors needed to compare a guest's full-vocabulary/final-RMS output.
    """
    import numpy as np
    if (not token_ids or any(not isinstance(t, int) or isinstance(t, bool)
                             or t < 0 for t in token_ids)):
        raise ValueError("token_ids must be a non-empty list of non-negative integers")
    if (not isinstance(max_new_tokens, int) or max_new_tokens < 1 or
            max_new_tokens > 8):
        raise ValueError("max_new_tokens must be in the bounded range 1..8")
    if (not isinstance(max_context, int) or max_context < len(token_ids) or
            max_context > 16):
        raise ValueError("max_context must be in the bounded range 1..16")
    if len(token_ids) + max_new_tokens > max_context:
        raise ValueError("generation exceeds bounded max_context")
    if (not isinstance(chunk_rows, int) or isinstance(chunk_rows, bool) or
            chunk_rows < 1):
        raise ValueError("chunk_rows must be positive")

    embedding_name = "model.embed_tokens.weight"
    embedding_shape = reader.tensor_info(embedding_name)["shape"]
    hidden_size, vocab_size = embedding_shape[1], embedding_shape[0]
    layer_count = 28
    layer0 = "model.layers.0"
    head_dim = reader.tensor_info(f"{layer0}.self_attn.q_norm.weight")["shape"][0]
    q_heads = reader.tensor_info(f"{layer0}.self_attn.q_proj.weight")["shape"][0] // head_dim
    kv_heads = reader.tensor_info(f"{layer0}.self_attn.k_proj.weight")["shape"][0] // head_dim
    intermediate = reader.tensor_info(f"{layer0}.mlp.gate_proj.weight")["shape"][0]
    if hidden_size != 1024 or vocab_size != 151936 or layer_count != 28:
        raise ValueError("model is not the verified 28-layer Qwen3 package")
    if q_heads % kv_heads:
        raise ValueError("query heads must be divisible by KV heads")
    generated = list(token_ids)
    logit_checksums, argmax_logits = [], []
    full_logits = []
    final_hidden = []
    layer_hidden = []
    for _ in range(max_new_tokens):
        if should_stop is not None:
            should_stop()
        if len(generated) > max_context:
            raise ValueError("context exceeds max_context")
        ids = np.asarray(generated, dtype=np.int64)
        if np.any(ids >= vocab_size):
            raise ValueError("token id is outside the vocabulary")
        hidden = np.vstack([
            _numpy_bf16(reader.read_tensor_bytes(
                embedding_name, int(token) * hidden_size, hidden_size))
            for token in ids
        ])
        positions = np.arange(len(generated), dtype=np.float32)
        for layer in range(layer_count):
            if should_stop is not None:
                should_stop()
            prefix = f"model.layers.{layer}"
            norm = _numpy_bf16(reader.read_tensor_bytes(
                f"{prefix}.input_layernorm.weight"))
            normalized = _numpy_rms_norm(hidden, norm, epsilon)
            q = _numpy_projection_batch(reader, f"{prefix}.self_attn.q_proj.weight",
                                         normalized, q_heads * head_dim, chunk_rows,
                                         should_stop)
            k = _numpy_projection_batch(reader, f"{prefix}.self_attn.k_proj.weight",
                                         normalized, kv_heads * head_dim, chunk_rows,
                                         should_stop)
            v = _numpy_projection_batch(reader, f"{prefix}.self_attn.v_proj.weight",
                                         normalized, kv_heads * head_dim, chunk_rows,
                                         should_stop)
            q = q.reshape(len(generated), q_heads, head_dim)
            k = k.reshape(len(generated), kv_heads, head_dim)
            v = v.reshape(len(generated), kv_heads, head_dim)
            q_norm = _numpy_bf16(reader.read_tensor_bytes(f"{prefix}.self_attn.q_norm.weight"))
            k_norm = _numpy_bf16(reader.read_tensor_bytes(f"{prefix}.self_attn.k_norm.weight"))
            q = _numpy_rope(_numpy_rms_norm(q.reshape(-1, head_dim), q_norm, epsilon)
                            .reshape(len(generated), q_heads, head_dim),
                            positions, head_dim, rope_theta)
            k = _numpy_rope(_numpy_rms_norm(k.reshape(-1, head_dim), k_norm, epsilon)
                            .reshape(len(generated), kv_heads, head_dim),
                            positions, head_dim, rope_theta)
            attended = np.empty_like(q)
            scale = 1.0 / np.sqrt(head_dim)
            for query_head in range(q_heads):
                kv_head = query_head * kv_heads // q_heads
                scores = q[:, query_head, :] @ k[:, kv_head, :].T * scale
                scores[np.triu_indices(len(generated), 1)] = -np.inf
                scores -= np.max(scores, axis=1, keepdims=True)
                probabilities = np.exp(scores)
                probabilities /= np.sum(probabilities, axis=1, keepdims=True)
                attended[:, query_head, :] = probabilities @ v[:, kv_head, :]
            attended = attended.reshape(len(generated), q_heads * head_dim)
            projected = _numpy_projection_batch(
                reader, f"{prefix}.self_attn.o_proj.weight", attended,
                hidden_size, chunk_rows, should_stop)
            hidden = hidden + projected
            post_norm = _numpy_bf16(reader.read_tensor_bytes(
                f"{prefix}.post_attention_layernorm.weight"))
            normalized = _numpy_rms_norm(hidden, post_norm, epsilon)
            gate = _numpy_projection_batch(
                reader, f"{prefix}.mlp.gate_proj.weight", normalized,
                intermediate, chunk_rows, should_stop)
            up = _numpy_projection_batch(
                reader, f"{prefix}.mlp.up_proj.weight", normalized,
                intermediate, chunk_rows, should_stop)
            silu_gate = gate / (1.0 + np.exp(-np.clip(gate, -80, 80)))
            mixed = silu_gate * up
            down = _numpy_projection_batch(
                reader, f"{prefix}.mlp.down_proj.weight", mixed,
                hidden_size, chunk_rows, should_stop)
            hidden = hidden + down
            if return_layer_hidden:
                layer_hidden.append(hidden[-1].astype(np.float32).tolist())
        final_norm = _numpy_bf16(reader.read_tensor_bytes("model.norm.weight"))
        hidden = _numpy_rms_norm(hidden, final_norm, epsilon)
        if return_full_logits:
            all_logits, checksum = _numpy_logits_full(
                reader, embedding_name, hidden[-1], chunk_rows, should_stop)
            full_logits.append(all_logits.tolist())
            next_id = int(np.argmax(all_logits))
            next_logit = float(all_logits[next_id])
        else:
            next_id, next_logit, checksum = _numpy_logits_argmax(
                reader, embedding_name, hidden[-1], chunk_rows, should_stop)
        if return_hidden:
            final_hidden.append(hidden[-1].astype(np.float32).tolist())
        generated.append(next_id)
        logit_checksums.append(checksum)
        argmax_logits.append(next_logit)
    result = {
        "token_ids": generated,
        "generated_ids": generated[len(token_ids):],
        "argmax_logits": argmax_logits,
        "logit_checksums": logit_checksums,
        "token_checksum": hashlib.sha256(
            b"".join(struct.pack("<I", value) for value in generated)
        ).hexdigest(),
        "generated_checksum": hashlib.sha256(
            b"".join(struct.pack("<I", value) for value in generated[len(token_ids):])
        ).hexdigest(),
        "layers": layer_count,
        "max_context": max_context,
        "chunk_rows": chunk_rows,
    }
    if return_full_logits:
        result["full_logits"] = full_logits
    if return_hidden:
        result["final_hidden"] = final_hidden
    if return_layer_hidden:
        result["layer_hidden"] = layer_hidden
    return result


# Name used by callers that want to make the "all layers" gate explicit.
qwen3_full_host_forward = qwen3_host_generate


def _q16_from_float(value: float) -> int:
    """Convert a host value using the guest's signed Q16.16 contract."""
    scaled = int(round(float(value) * 65536.0))
    return max(-(1 << 31), min((1 << 31) - 1, scaled))


def qwen3_compare_guest_path(
        reader: SafetensorsReader, token_ids: list[int],
        guest_hidden_q16: list[int],
        guest_logits_q16: list[int] | None = None, *,
        chunk_rows: int = 256, max_context: int | None = None,
        tolerance_q16: int = 8192) -> dict:
    """Compare a complete guest result with the 28-layer host oracle.

    The comparison is intentionally explicit: a short/partial hidden vector,
    missing full-vocabulary logits, or a non-zero error beyond ``tolerance``
    is a ``mismatch`` rather than a pass.  This lets the guest retain
    ``QWEN_STREAM_UNSUPPORTED`` for configurations it cannot execute.
    """
    if not isinstance(tolerance_q16, int) or tolerance_q16 < 0:
        raise ValueError("tolerance_q16 must be non-negative")
    if max_context is None:
        max_context = len(token_ids) + 1
    reference = qwen3_host_generate(
        reader, token_ids, max_new_tokens=1, max_context=max_context,
        chunk_rows=chunk_rows, return_full_logits=True, return_hidden=True)
    expected_hidden = [_q16_from_float(value)
                       for value in reference["final_hidden"][0]]
    hidden_count = min(len(expected_hidden), len(guest_hidden_q16))
    hidden_error = max(
        (abs(int(guest_hidden_q16[i]) - expected_hidden[i])
         for i in range(hidden_count)),
        default=0)
    hidden_shape_ok = len(guest_hidden_q16) == len(expected_hidden)
    logits_error = 0
    logits_shape_ok = guest_logits_q16 is not None
    if guest_logits_q16 is not None:
        expected_logits = [_q16_from_float(value)
                           for value in reference["full_logits"][0]]
        logits_shape_ok = len(guest_logits_q16) == len(expected_logits)
        logits_count = min(len(expected_logits), len(guest_logits_q16))
        logits_error = max(
            (abs(int(guest_logits_q16[i]) - expected_logits[i])
             for i in range(logits_count)),
            default=0)
    status = ("match" if hidden_shape_ok and logits_shape_ok and
              hidden_error <= tolerance_q16 and logits_error <= tolerance_q16
              else "mismatch")
    return {
        "status": status,
        "layers_verified": reference["layers"] == 28,
        "vocabulary_rows_verified": len(reference["full_logits"][0]),
        "hidden_error_q16": hidden_error,
        "logits_error_q16": logits_error,
        "tolerance_q16": tolerance_q16,
        "host_generated_ids": reference["generated_ids"],
        "host_generated_checksum": reference["generated_checksum"],
    }


def qwen3_production_limits(reader: SafetensorsReader) -> dict:
    """Return measured package facts and deliberate runtime safety bounds."""
    embedding = reader.tensor_info("model.embed_tokens.weight")
    return {
        "package_bytes": reader.file_size,
        "parameters": reader.parameters,
        "layers": 28,
        "hidden_size": embedding["shape"][1],
        "vocabulary_rows": embedding["shape"][0],
        "guest_max_context_tokens": 16,
        "guest_max_generated_tokens": 8,
        "guest_static_workspace_bytes": 768 * 1024,
        "guest_timeout_behavior": "caller returns QWEN_STREAM_TIMEOUT",
        "guest_oom_behavior": "QWEN_STREAM_OOM; no allocation/retry",
        "restart_behavior": "qwen_runtime_restart clears KV/token state",
        "host_reference_note": "numpy oracle is correctness-only, not guest throughput",
        "host_full_gate_measurement": (
            "opt-in RUN_QWEN3_FULL_GATE=1 test; wall time is "
            "machine/filesystem dependent"),
    }


def qwen3_host_forward(
        reader: SafetensorsReader, token_ids: list[int], *,
        layer: int = 0, positions: list[int] | None = None,
        rope_theta: float = 1_000_000.0, epsilon: float = 1e-6,
        chunk_rows: int = 32, logit_token_ids: list[int] | None = None
        ) -> dict[str, list[list[int]] | list[int] | str]:
    """Run one complete Qwen3 decoder layer from the on-disk model.

    This is a host reference, not a generator.  It executes the full hidden
    width (1024), 16-query/8-KV-head GQA, per-head Q/K RMSNorm and RoPE,
    attention output projection, post-attention RMSNorm, SwiGLU and residual.
    Projection weights are read in contiguous row chunks and are discarded
    after each chunk.  The returned ``hidden`` is post-final-RMSNorm output;
    ``checksum`` covers its exact BF16 representation.

    If ``logit_token_ids`` is supplied, logits for just those vocabulary rows
    are returned using tied ``model.embed_tokens.weight``.  This keeps the
    default path a layer oracle rather than a generation implementation.
    """
    if not token_ids or any(not isinstance(token, int) or isinstance(token, bool)
                            or token < 0 for token in token_ids):
        raise ValueError("token_ids must be a non-empty list of non-negative integers")
    if positions is None:
        positions = list(range(len(token_ids)))
    if len(positions) != len(token_ids) or any(
            not isinstance(pos, int) or isinstance(pos, bool) or pos < 0
            for pos in positions):
        raise ValueError("positions must match token_ids")
    if not isinstance(chunk_rows, int) or isinstance(chunk_rows, bool) or chunk_rows < 1:
        raise ValueError("chunk_rows must be positive")
    if not isinstance(layer, int) or isinstance(layer, bool) or not 0 <= layer < 28:
        raise ValueError("layer must be in the verified 0..27 range")

    prefix = f"model.layers.{layer}"
    names = {
        "embedding": "model.embed_tokens.weight",
        "input_norm": f"{prefix}.input_layernorm.weight",
        "q": f"{prefix}.self_attn.q_proj.weight",
        "k": f"{prefix}.self_attn.k_proj.weight",
        "v": f"{prefix}.self_attn.v_proj.weight",
        "q_norm": f"{prefix}.self_attn.q_norm.weight",
        "k_norm": f"{prefix}.self_attn.k_norm.weight",
        "o": f"{prefix}.self_attn.o_proj.weight",
        "post_norm": f"{prefix}.post_attention_layernorm.weight",
        "gate": f"{prefix}.mlp.gate_proj.weight",
        "up": f"{prefix}.mlp.up_proj.weight",
        "down": f"{prefix}.mlp.down_proj.weight",
        "final_norm": "model.norm.weight",
    }
    for name in names.values():
        reader.tensor_info(name)
    hidden_size = reader.tensor_info(names["embedding"])["shape"][1]
    head_dim = reader.tensor_info(names["q_norm"])["shape"][0]
    q_heads = reader.tensor_info(names["q"])["shape"][0] // head_dim
    kv_heads = reader.tensor_info(names["k"])["shape"][0] // head_dim
    intermediate = reader.tensor_info(names["gate"])["shape"][0]
    if hidden_size != 1024 or head_dim != 128 or q_heads != 16 or kv_heads != 8:
        raise ValueError("model is not the expected Qwen3 1024/16/8 layout")
    if q_heads % kv_heads:
        raise ValueError("query heads must be divisible by KV heads")

    embeddings = []
    for token in token_ids:
        if token >= reader.tensor_info(names["embedding"])["shape"][0]:
            raise ValueError(f"token id {token} is outside the vocabulary")
        embeddings.append(reader.read_tensor_slice(
            names["embedding"], token * hidden_size, hidden_size))
    input_norm = reader.read_tensor_slice(names["input_norm"])
    normalized = [rms_norm(row, input_norm, epsilon) for row in embeddings]
    q_rows = _streamed_projection_batch(
        reader, names["q"], normalized, q_heads * head_dim, chunk_rows)
    k_rows = _streamed_projection_batch(
        reader, names["k"], normalized, kv_heads * head_dim, chunk_rows)
    v_rows = _streamed_projection_batch(
        reader, names["v"], normalized, kv_heads * head_dim, chunk_rows)

    q_weight = reader.read_tensor_slice(names["q_norm"])
    k_weight = reader.read_tensor_slice(names["k_norm"])
    queries, keys, values = [], [], []
    for token_index in range(len(token_ids)):
        query, key, value = [], [], []
        for head in range(q_heads):
            start = head * head_dim
            head_values = rms_norm(q_rows[token_index][start:start + head_dim],
                                   q_weight, epsilon)
            query.extend(_rotate_prefix(head_values, positions[token_index],
                                        rope_theta))
        for head in range(kv_heads):
            start = head * head_dim
            head_values = rms_norm(k_rows[token_index][start:start + head_dim],
                                   k_weight, epsilon)
            key.extend(_rotate_prefix(head_values, positions[token_index],
                                      rope_theta))
            value.extend(v_rows[token_index][start:start + head_dim])
        queries.append(query)
        keys.append(key)
        values.append(value)

    attended = []
    heads_per_kv = q_heads // kv_heads
    for position in range(len(token_ids)):
        output = [0] * (q_heads * head_dim)
        for query_head in range(q_heads):
            kv_head = query_head // heads_per_kv
            q_start = query_head * head_dim
            scores = []
            for prior in range(position + 1):
                k_start = kv_head * head_dim
                scores.append(sum(
                    bf16_to_float(queries[position][q_start + i]) *
                    bf16_to_float(keys[prior][k_start + i])
                    for i in range(head_dim)) / math.sqrt(head_dim))
            probabilities = softmax(scores)
            for i in range(head_dim):
                output[q_start + i] = float_to_bf16(sum(
                    probability * bf16_to_float(values[prior][kv_head * head_dim + i])
                    for prior, probability in enumerate(probabilities)))
        attended.append(output)

    projected = _streamed_projection_batch(
        reader, names["o"], attended, hidden_size, chunk_rows)
    residual = [_add_vectors(embeddings[i], projected[i])
                for i in range(len(token_ids))]
    post_weight = reader.read_tensor_slice(names["post_norm"])
    post_normalized = [rms_norm(row, post_weight, epsilon) for row in residual]
    gate = _streamed_projection_batch(
        reader, names["gate"], post_normalized, intermediate, chunk_rows)
    up = _streamed_projection_batch(
        reader, names["up"], post_normalized, intermediate, chunk_rows)
    mixed = [[float_to_bf16(silu(bf16_to_float(gate[t][i])) *
                            bf16_to_float(up[t][i]))
              for i in range(intermediate)] for t in range(len(token_ids))]
    feed_forward = _streamed_projection_batch(
        reader, names["down"], mixed, hidden_size, chunk_rows)
    layer_outputs = [_add_vectors(residual[i], feed_forward[i])
                     for i in range(len(token_ids))]
    final_weight = reader.read_tensor_slice(names["final_norm"])
    final_hidden = [rms_norm(row, final_weight, epsilon)
                    for row in layer_outputs]

    result: dict[str, list[list[int]] | list[int] | str] = {
        "token_ids": token_ids[:],
        "positions": positions[:],
        "hidden": final_hidden,
        "checksum": _bf16_checksum(final_hidden),
    }
    if logit_token_ids is not None:
        logits = []
        vocab_size = reader.tensor_info(names["embedding"])["shape"][0]
        for token in logit_token_ids:
            if token < 0 or token >= vocab_size:
                raise ValueError(f"logit token id {token} is outside the vocabulary")
        for hidden_row in final_hidden:
            row_logits = []
            for token in logit_token_ids:
                embedding_row = reader.read_tensor_slice(
                    names["embedding"], token * hidden_size, hidden_size)
                row_logits.append(float_to_bf16(sum(
                    bf16_to_float(a) * bf16_to_float(b)
                    for a, b in zip(hidden_row, embedding_row))))
            logits.append(row_logits)
        result["logits"] = logits
    return result


def _rotate_prefix(values: list[int], position: int, theta: float) -> list[int]:
    """Apply RoPE to complete pairs in a bounded first attention head."""
    result = values[:]
    for index in range(0, len(values) - 1, 2):
        frequency = theta ** (-index / len(values))
        angle = position * frequency
        cosine, sine = math.cos(angle), math.sin(angle)
        left, right = (bf16_to_float(values[index]),
                       bf16_to_float(values[index + 1]))
        result[index] = float_to_bf16(left * cosine - right * sine)
        result[index + 1] = float_to_bf16(left * sine + right * cosine)
    return result


def qwen3_bounded_tensor_projection(
        reader: SafetensorsReader, token_ids: list[int], *,
        layer: int = 0, position: int = 0, max_rows: int = 4,
        rope_theta: float = 1_000_000.0) -> dict[str, list[int] | int]:
    """Run a bounded, real-weight Qwen3 projection path for one token.

    This is deliberately a stage gate rather than generation.  It reads one
    embedding row and only ``max_rows`` rows from each large projection,
    seeking every row directly in the safetensors file.  The first KV head is
    normalized and RoPE-rotated, the single-token attention weight is one, and
    the bounded attention/MLP residual is carried through the post and final
    RMSNorms.  The omitted rows are treated as zero *contributions* to the
    bounded projections; no full tensor or logits are materialized.
    """
    if len(token_ids) != 1:
        raise ValueError("the bounded gate accepts exactly one token")
    if not isinstance(max_rows, int) or isinstance(max_rows, bool) or not 1 <= max_rows <= 128:
        raise ValueError("max_rows must be between 1 and the Qwen3 head dimension")
    prefix = f"model.layers.{layer}"
    names = {
        "embedding": "model.embed_tokens.weight",
        "input_norm": f"{prefix}.input_layernorm.weight",
        "q": f"{prefix}.self_attn.q_proj.weight",
        "k": f"{prefix}.self_attn.k_proj.weight",
        "v": f"{prefix}.self_attn.v_proj.weight",
        "q_norm": f"{prefix}.self_attn.q_norm.weight",
        "k_norm": f"{prefix}.self_attn.k_norm.weight",
        "o": f"{prefix}.self_attn.o_proj.weight",
        "post_norm": f"{prefix}.post_attention_layernorm.weight",
        "gate": f"{prefix}.mlp.gate_proj.weight",
        "up": f"{prefix}.mlp.up_proj.weight",
        "down": f"{prefix}.mlp.down_proj.weight",
        "final_norm": "model.norm.weight",
    }
    for name in names.values():
        reader.tensor_info(name)  # Fail clearly if a model layout changes.
    hidden = reader.tensor_info(names["embedding"])["shape"][1]
    intermediate = reader.tensor_info(names["gate"])["shape"][0]
    embedding = reader.read_tensor_slice(
        names["embedding"], token_ids[0] * hidden, hidden)
    input_norm = reader.read_tensor_slice(names["input_norm"])
    normalized = rms_norm(embedding, input_norm)

    # Read a complete first head so RMSNorm, RoPE, and its scale are exact.
    head_dim = 128
    q = _streamed_projection(reader, names["q"], normalized, head_dim)
    k = _streamed_projection(reader, names["k"], normalized, head_dim)
    v = _streamed_projection(reader, names["v"], normalized, head_dim)
    q_norm = reader.read_tensor_slice(names["q_norm"], 0, head_dim)
    k_norm = reader.read_tensor_slice(names["k_norm"], 0, head_dim)
    q = rms_norm(q, q_norm)
    k = rms_norm(k, k_norm)
    q = _rotate_prefix(q, position, rope_theta)
    k = _rotate_prefix(k, position, rope_theta)
    # One token is causal to itself.  GQA's first query/KV head therefore has
    # attention probability one even though only a bounded head prefix exists.
    score = sum(bf16_to_float(a) * bf16_to_float(b)
                for a, b in zip(q, k)) / math.sqrt(head_dim)
    attention = [0] * 2048
    attention[:head_dim] = v
    o_prefix = _streamed_projection(reader, names["o"], attention, max_rows)
    residual = embedding[:]
    for index, value in enumerate(o_prefix):
        residual[index] = float_to_bf16(
            bf16_to_float(residual[index]) + bf16_to_float(value))
    post_norm = rms_norm(residual, reader.read_tensor_slice(names["post_norm"]))
    gate = _streamed_projection(reader, names["gate"], post_norm, max_rows)
    up = _streamed_projection(reader, names["up"], post_norm, max_rows)
    mixed = [float_to_bf16(silu(bf16_to_float(a)) * bf16_to_float(b))
             for a, b in zip(gate, up)]
    intermediate_prefix = [0] * intermediate
    intermediate_prefix[:max_rows] = mixed
    down_prefix = _streamed_projection(
        reader, names["down"], intermediate_prefix, max_rows)
    layer_output = residual[:]
    for index, value in enumerate(down_prefix):
        layer_output[index] = float_to_bf16(
            bf16_to_float(layer_output[index]) + bf16_to_float(value))
    final = rms_norm(layer_output, reader.read_tensor_slice(names["final_norm"]))
    return {
        "token_id": token_ids[0],
        "position": position,
        "q": q,
        "k": k,
        "v": v,
        "attention_score": float_to_bf16(score),
        "attention": v[:max_rows],
        "o_projection": o_prefix,
        "mlp_gate": gate,
        "mlp_up": up,
        "mlp_down": down_prefix,
        "hidden": final[:max_rows],
    }


def tokenizer_special_tokens(path: Path) -> dict[str, int]:
    """Read the authoritative added-token mapping from tokenizer.json."""
    document = json.loads(path.read_text(encoding="utf-8"))
    result = {}
    for token in document.get("added_tokens", []):
        if token.get("special"):
            result[token["content"]] = token["id"]
    if not result:
        raise ValueError("tokenizer has no special tokens")
    return result


def qwen3_guest_tokenizer_contract(path: Path) -> dict:
    """Describe exactly what the freestanding guest tokenizer can consume.

    No tokenizer tables are checked into the guest in this repository.  This
    contract intentionally reports ``provisioned=False`` rather than
    presenting the host ``ByteBpeTokenizer`` as guest coverage.
    """
    document = json.loads(Path(path).read_text(encoding="utf-8"))
    model = document.get("model", {})
    normalizer = document.get("normalizer", {})
    pre_tokenizer = document.get("pre_tokenizer", {})
    return {
        "provisioned": False,
        "status": "unsupported",
        "reason": "caller must provision generated tables; guest has no NFC or regex pre-tokenizer",
        "model_type": model.get("type"),
        "normalizer_type": normalizer.get("type"),
        "pre_tokenizer_type": pre_tokenizer.get("type"),
        "required_guest_flags": (
            "TABLES_GENERATED|BYTE_BPE|INPUT_NFC|INPUT_PRETOKENIZED"
        ),
        "accepted_input": "one NFC-normalized, tokenizer-regex-pretokenized UTF-8 segment",
        "rejected_input": "raw chat text, tokenizer.json, or input without generated tables",
    }


def _byte_alphabet() -> tuple[dict[int, str], dict[str, int]]:
    """The reversible byte-to-unicode alphabet used by GPT-2/Qwen BPE."""
    byte_values = list(range(ord("!"), ord("~") + 1))
    byte_values += list(range(ord("¡"), ord("¬") + 1))
    byte_values += list(range(ord("®"), ord("ÿ") + 1))
    chars = byte_values[:]
    extra = 0
    for value in range(256):
        if value not in byte_values:
            byte_values.append(value)
            chars.append(256 + extra)
            extra += 1
    forward = {value: chr(char) for value, char in zip(byte_values, chars)}
    return forward, {char: value for value, char in forward.items()}


def _is_letter_or_number(char: str) -> bool:
    return unicodedata.category(char)[0] in ("L", "N")


class ByteBpeTokenizer:
    """Dependency-free reference for this repository's tokenizer.json.

    This intentionally implements only the JSON's NFC + Qwen byte-level BPE
    pipeline.  It is a host oracle, not an inference engine or a guest port.
    """

    def __init__(self, path: Path):
        document = json.loads(path.read_text(encoding="utf-8"))
        model = document["model"]
        if model.get("type") != "BPE" or document.get("normalizer", {}).get("type") != "NFC":
            raise ValueError("unsupported tokenizer.json pipeline")
        self.vocab = model["vocab"]
        self.reverse_vocab = {value: key for key, value in self.vocab.items()}
        self.merges = {tuple(item if isinstance(item, list) else item.split(" ", 1)): rank
                       for rank, item in enumerate(model["merges"])}
        self.byte_to_char, self.char_to_byte = _byte_alphabet()
        self.added = sorted(
            ((item["content"], item["id"]) for item in document.get("added_tokens", [])),
            key=lambda item: len(item[0]), reverse=True)

    def _pieces(self, text: str) -> list[str]:
        """Match the checked-in pre-tokenizer's Unicode-aware regex."""
        text = unicodedata.normalize("NFC", text)
        pieces = []
        i = 0
        contractions = ("'s", "'t", "'re", "'ve", "'m", "'ll", "'d")
        while i < len(text):
            if any(text.startswith(c, i) for c in contractions):
                c = next(c for c in contractions if text.startswith(c, i))
                pieces.append(c); i += len(c); continue
            start = i
            if text[i].isspace() and not (
                text[i] == " " and i + 1 < len(text) and not text[i + 1].isspace()):
                while i < len(text) and text[i].isspace():
                    i += 1
                run = text[start:i]
                if i < len(text) and _is_letter_or_number(text[i]) and run.endswith(" "):
                    if "\r" in run or "\n" in run:
                        pieces.extend(run[:-1])
                    else:
                        pieces.append(run[:-1])
                    i -= 1  # The final space belongs to the following word.
                else:
                    pieces.append(run)
                continue
            if text[i] == " " and i + 1 < len(text) and _is_letter_or_number(text[i + 1]):
                i += 1
            if i < len(text) and _is_letter_or_number(text[i]):
                kind = unicodedata.category(text[i])[0]
                if kind == "L":
                    while i < len(text) and unicodedata.category(text[i])[0] == "L":
                        i += 1
                else:
                    i += 1
                pieces.append(text[start:i]); continue
            if text[i] == " ":
                i += 1
            while i < len(text) and not text[i].isspace() and not _is_letter_or_number(text[i]):
                i += 1
            while i < len(text) and text[i] in "\r\n":
                i += 1
            pieces.append(text[start:i])
        return pieces

    def _bpe(self, token: str) -> list[int]:
        symbols = list(token)
        while len(symbols) > 1:
            candidates = [(self.merges.get((a, b), 10**9), i)
                          for i, (a, b) in enumerate(zip(symbols, symbols[1:]))]
            rank, index = min(candidates)
            if rank == 10**9:
                break
            symbols[index:index + 2] = [symbols[index] + symbols[index + 1]]
        try:
            return [self.vocab[symbol] for symbol in symbols]
        except KeyError as exc:
            raise ValueError("tokenizer vocabulary cannot encode byte sequence") from exc

    def encode(self, text: str) -> list[int]:
        result = []
        cursor = 0
        while cursor < len(text):
            match = next(((literal, token_id) for literal, token_id in self.added
                          if text.startswith(literal, cursor)), None)
            if match:
                result.append(match[1]); cursor += len(match[0]); continue
            end = cursor + 1
            while end < len(text) and not any(text.startswith(literal, end)
                                              for literal, _ in self.added):
                end += 1
            for piece in self._pieces(text[cursor:end]):
                encoded = "".join(self.byte_to_char[b] for b in piece.encode("utf-8"))
                result.extend(self._bpe(encoded))
            cursor = end
        return result

    def decode(self, tokens: list[int]) -> str:
        chunks = []
        byte_buffer = bytearray()
        by_id = {value: key for key, value in self.vocab.items()}
        added_by_id = {token_id: literal for literal, token_id in self.added}
        def flush():
            if byte_buffer:
                chunks.append(bytes(byte_buffer).decode("utf-8", errors="replace"))
                byte_buffer.clear()
        for token_id in tokens:
            if token_id in added_by_id:
                flush(); chunks.append(added_by_id[token_id]); continue
            for char in by_id[token_id]:
                byte_buffer.append(self.char_to_byte[char])
        flush()
        return "".join(chunks)

    @staticmethod
    def render_chat(messages: list[dict[str, str]], add_generation_prompt: bool = False) -> str:
        rendered = "".join("<|im_start|>" + m["role"] + "\n" + m.get("content", "")
                           + "<|im_end|>\n" for m in messages)
        if add_generation_prompt:
            rendered += "<|im_start|>assistant\n"
        return rendered
