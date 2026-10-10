"""Host-local Qwen3 reference backend.

This adapter deliberately runs the validated Python reference path on the host.
It is not guest-native inference and does not make any claim about the guest
kernel or userspace runtime.
"""

from __future__ import annotations

import os
import threading
import time
from pathlib import Path
from typing import Iterator, Optional

from ..native.reference import ByteBpeTokenizer, SafetensorsReader, qwen3_host_generate
from .adapter import (
    Capability, Cancelled, InferRequest, InferResult, InferTimeout, LoadFailed,
    MalformedOutput, ModelAdapter, ModelMetadata, OutOfMemory, Resources,
    RuntimeFailure, RuntimeState, RuntimeStatus,
)


class _GenerationStop(Exception):
    def __init__(self, reason: str):
        self.reason = reason


class HostAdapter(ModelAdapter):
    """Bounded, greedy, host-local execution of ``qwen3_host_generate``."""

    name = "host-local-qwen3-reference"
    DEFAULT_MAX_CONTEXT = 8
    DEFAULT_MAX_NEW_TOKENS = 1
    MAX_CONTEXT = 64
    MAX_NEW_TOKENS = 8

    def __init__(self, model_path: str, *, tokenizer_path: Optional[str] = None,
                 max_context: int = DEFAULT_MAX_CONTEXT,
                 max_new_tokens: int = DEFAULT_MAX_NEW_TOKENS,
                 chunk_rows: int = 256):
        self.model_path = str(Path(model_path))
        self.tokenizer_path = tokenizer_path or str(Path(self.model_path).with_name("tokenizer.json"))
        self.max_context = max_context
        self.max_new_tokens = max_new_tokens
        self.chunk_rows = chunk_rows
        self._reader = None
        self._tokenizer = None
        self._loaded_at = None
        self._failure = ""
        self._active = {}
        self._lock = threading.Lock()

    def load(self) -> None:
        self._failure = ""
        try:
            if not os.path.isfile(self.model_path):
                raise FileNotFoundError(self.model_path)
            if not os.path.isfile(self.tokenizer_path):
                raise FileNotFoundError(self.tokenizer_path)
            self._reader = SafetensorsReader(Path(self.model_path), expected_tensor_count=310)
            self._tokenizer = ByteBpeTokenizer(Path(self.tokenizer_path))
        except MemoryError as exc:
            self._failure = "insufficient memory loading host-local model"
            raise OutOfMemory(self._failure) from exc
        except Exception as exc:
            self._reader = self._tokenizer = None
            self._failure = str(exc)
            raise LoadFailed("host-local model load failed: " + str(exc)) from exc
        self._loaded_at = time.monotonic()

    def unload(self) -> None:
        with self._lock:
            if self._active:
                for active in self._active.values():
                    active["stop"].set()
                raise RuntimeFailure(
                    "cannot unload while host inference workers are still running")
            self._reader = self._tokenizer = None
            self._loaded_at = None
            self._active.clear()

    def infer(self, req: InferRequest) -> InferResult:
        self.require_ready()
        if not isinstance(req.max_output_tokens, int) or req.max_output_tokens < 1:
            raise RuntimeFailure("max_output_tokens must be positive")
        new_tokens = min(req.max_output_tokens, self.max_new_tokens)
        prompt = req.prompt()
        try:
            token_ids = self._tokenizer.encode(prompt)
        except Exception as exc:
            raise MalformedOutput("host-local tokenizer rejected prompt") from exc
        if not token_ids or len(token_ids) + new_tokens > self.max_context:
            raise RuntimeFailure(
                "host-local bounded context exceeded (context=%d, limit=%d)"
                % (len(token_ids), self.max_context)
            )
        active = {"stop": threading.Event(), "cancelled": False, "worker": None}
        with self._lock:
            self._active[req.request_id] = active
        started = time.monotonic()
        deadline = started + max(0.0, float(req.deadline_s))
        result = {}
        failure = {}

        def should_stop():
            if active["cancelled"]:
                raise _GenerationStop("cancelled")
            if time.monotonic() >= deadline:
                active["stop"].set()
                raise _GenerationStop("timeout")

        def run():
            try:
                result["value"] = qwen3_host_generate(
                    self._reader, token_ids, max_new_tokens=new_tokens,
                    max_context=self.max_context, chunk_rows=self.chunk_rows,
                    should_stop=should_stop)
            except BaseException as exc:  # pass the real backend error to caller
                failure["value"] = exc
            finally:
                with self._lock:
                    if self._active.get(req.request_id) is active:
                        self._active.pop(req.request_id, None)

        worker = threading.Thread(target=run, name="sutra-host-infer", daemon=True)
        active["worker"] = worker
        worker.start()
        worker.join(max(0.0, deadline - time.monotonic()))
        if worker.is_alive():
            active["stop"].set()
            worker.join(0.05)
        if worker.is_alive():
            if active["cancelled"]:
                raise RuntimeFailure(
                    "host-local cancellation requested; inference worker remains active")
            raise InferTimeout(
                "host-local inference exceeded deadline; worker remains active")
        if active["cancelled"]:
            raise Cancelled("host-local request cancelled")
        if "value" in failure:
            exc = failure["value"]
            if isinstance(exc, _GenerationStop):
                if exc.reason == "cancelled":
                    raise Cancelled("host-local request cancelled")
                raise InferTimeout("host-local inference exceeded deadline")
            if isinstance(exc, MemoryError):
                raise OutOfMemory("host-local inference ran out of memory") from exc
            raise RuntimeFailure("host-local inference failed: " + str(exc)) from exc
        generated = result["value"].get("generated_ids")
        if not isinstance(generated, list) or len(generated) > new_tokens:
            raise MalformedOutput("host-local backend returned invalid token ids")
        try:
            text = self._tokenizer.decode(generated)
        except Exception as exc:
            raise MalformedOutput("host-local tokenizer could not decode output") from exc
        return InferResult(req.request_id, text, len(generated),
                           time.monotonic() - started,
                           truncated=len(generated) == new_tokens,
                           meta={"backend": self.name, "deterministic": True,
                                 "greedy": True, "host_local": True,
                                 "guest_native": False,
                                 "max_context": self.max_context,
                                 "max_new_tokens": new_tokens})

    def stream(self, req: InferRequest) -> Iterator[str]:
        raise RuntimeFailure("host-local backend does not provide streaming")

    def cancel(self, request_id: str) -> bool:
        with self._lock:
            active = self._active.get(request_id)
            if active is None:
                return False
            active["cancelled"] = True
            active["stop"].set()
            return True

    def status(self) -> RuntimeStatus:
        if self._loaded_at is not None:
            with self._lock:
                active = bool(self._active)
            detail = ("host-local reference backend" if not active else
                      "host-local reference backend; inference worker still active")
            return RuntimeStatus(RuntimeState.LOADED, detail,
                                  "local-qwen3-bf16", self._loaded_at)
        if self._failure:
            return RuntimeStatus(RuntimeState.FAILED, self._failure)
        return RuntimeStatus(RuntimeState.ABSENT, "host-local model is not loaded")

    def metadata(self) -> ModelMetadata:
        return ModelMetadata(name="local-qwen3-bf16", family="Qwen3",
                             parameters=596049920, context_length=self.max_context,
                             quantisation="BF16", file_format="safetensors",
                             source_path=self.model_path)

    def capabilities(self) -> frozenset:
        return frozenset({Capability.CANCELLATION})

    def resource_requirements(self) -> Resources:
        size = os.path.getsize(self.model_path) if os.path.isfile(self.model_path) else 0
        return Resources(ram_bytes=size * 2, disk_bytes=size,
                         threads=1, unknown=not bool(size))
