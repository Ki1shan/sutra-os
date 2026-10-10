import threading
import time

import pytest

from ..runtime import host_adapter
from ..runtime.adapter import Cancelled, InferRequest, InferTimeout, RuntimeFailure
from ..runtime.host_adapter import HostAdapter


class FakeTokenizer:
    def encode(self, text):
        return [1]

    def decode(self, tokens):
        return "ok"


def request(**kwargs):
    values = dict(request_id="r1", system_contract="contract",
                  contract_version=1, context="", user_request="hello",
                  deadline_s=1.0, max_output_tokens=1)
    values.update(kwargs)
    return InferRequest(**values)


def ready(monkeypatch):
    adapter = HostAdapter("model.safetensors")
    adapter._reader = object()
    adapter._tokenizer = FakeTokenizer()
    adapter._loaded_at = time.monotonic()
    return adapter


def test_host_backend_is_truthfully_local_and_bounded():
    adapter = HostAdapter("model.safetensors", max_context=8, max_new_tokens=1)
    assert adapter.name == "host-local-qwen3-reference"
    assert adapter.capabilities()
    assert adapter.metadata().file_format == "safetensors"
    assert adapter.metadata().context_length == 8
    assert adapter.metadata().source_path == "model.safetensors"
    assert adapter.metadata().name == "local-qwen3-bf16"


def test_host_backend_greedy_result_metadata(monkeypatch):
    adapter = ready(monkeypatch)
    seen = {}

    def generate(reader, ids, **kwargs):
        seen.update(kwargs)
        return {"generated_ids": [2]}

    monkeypatch.setattr(host_adapter, "qwen3_host_generate", generate)
    result = adapter.infer(request())
    assert result.text == "ok"
    assert result.tokens_out == 1
    assert result.meta["host_local"] is True
    assert result.meta["guest_native"] is False
    assert result.meta["greedy"] is True
    assert seen["max_new_tokens"] == 1 and seen["max_context"] == 8


def test_host_backend_timeout_and_cancellation(monkeypatch):
    adapter = ready(monkeypatch)
    started = threading.Event()
    release = threading.Event()

    def slow(*args, **kwargs):
        started.set()
        release.wait(2)
        return {"generated_ids": [2]}

    monkeypatch.setattr(host_adapter, "qwen3_host_generate", slow)
    with pytest.raises(InferTimeout):
        adapter.infer(request(deadline_s=0.01))
    release.set()

    release.clear()
    errors = []
    def cancelled_call():
        try:
            adapter.infer(request(request_id="r2"))
        except Exception as exc:
            errors.append(exc)
    thread = threading.Thread(target=cancelled_call)
    thread.start()
    assert started.wait(1)
    assert adapter.cancel("r2") is True
    release.set()
    thread.join(2)
    assert errors and isinstance(errors[0], Cancelled)
    assert adapter.cancel("missing") is False


def test_host_backend_does_not_claim_noncooperative_cancel_complete(monkeypatch):
    adapter = ready(monkeypatch)
    started = threading.Event()
    release = threading.Event()

    def noncooperative(*args, **kwargs):
        started.set()
        release.wait(2)
        return {"generated_ids": [2]}

    monkeypatch.setattr(host_adapter, "qwen3_host_generate", noncooperative)
    errors = []

    def infer_call():
        try:
            adapter.infer(request(request_id="stuck", deadline_s=0.1))
        except Exception as exc:
            errors.append(exc)

    thread = threading.Thread(target=infer_call)
    thread.start()
    assert started.wait(1)
    assert adapter.cancel("stuck") is True
    thread.join(1)
    assert errors and isinstance(errors[0], RuntimeFailure)
    assert "remains active" in errors[0].detail
    assert "still active" in adapter.status().detail
    release.set()
    thread.join(2)
    for _ in range(20):
        if adapter.cancel("stuck") is False:
            break
        time.sleep(0.01)
    assert adapter.cancel("stuck") is False
    monkeypatch.setattr(host_adapter, "qwen3_host_generate",
                        lambda *args, **kwargs: {"generated_ids": [2]})
    result = adapter.infer(request(request_id="after-restart"))
    assert result.tokens_out == 1
    assert result.text == "ok"


def test_host_backend_rejects_context_over_bound(monkeypatch):
    adapter = ready(monkeypatch)
    adapter._tokenizer.encode = lambda text: list(range(8))
    with pytest.raises(RuntimeFailure):
        adapter.infer(request())
