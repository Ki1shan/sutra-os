"""
ai/runtime/null_adapter.py — the adapter that exists so SUTRA cannot fake a model.

This is not a mock and not a placeholder for a demo. It is the backend SUTRA runs
when no model is configured, and its entire job is to make that condition
**travel** — as a real, typed `MODEL_UNAVAILABLE` — through the same bridge, the
same wire format, and the same OS-side handling that a real backend's answers will
use. If the pipeline can carry an honest failure end to end, it can carry a real
result; and if it can only carry a result, the failure path was never tested.

What it must never do, and does not:
  * return `InferResult` text (there is no code path that constructs one);
  * report `LOADED`, or a parameter count, a context length, or a file format;
  * claim a capability;
  * make `load()` look like it worked.

It is also the reason Phase 7 can be completed and tested with no model present:
Phase 9 replaces this with a real backend and touches nothing else.
"""

from __future__ import annotations

from typing import Iterator, Optional

from .adapter import (
    Capability,
    InferRequest,
    InferResult,
    ModelAdapter,
    ModelMetadata,
    ModelUnavailable,
    Resources,
    RuntimeState,
    RuntimeStatus,
)


class NullAdapter(ModelAdapter):
    """No model. Every request fails with the real reason, on purpose."""

    name = "null"

    def __init__(self, reason: str = "", configured_path: Optional[str] = None):
        # The reason is assembled once, from what was actually observed, so the
        # operator gets a pointer to the fix rather than "something went wrong".
        if reason:
            self.reason = reason
        elif configured_path:
            self.reason = f"configured model path does not exist: {configured_path}"
        else:
            self.reason = ("no model configured (ai/config/sutra_ai.toml: "
                           "model.path is empty)")
        self.configured_path = configured_path
        self.load_attempts = 0
        self.infer_attempts = 0

    # -- lifecycle ---------------------------------------------------------- #

    def load(self) -> None:
        self.load_attempts += 1
        raise ModelUnavailable(self.reason)

    def unload(self) -> None:
        """Succeeds: unloading nothing is a legitimate no-op, and raising here
        would make cleanup paths fail for no reason."""
        return None

    # -- inference ---------------------------------------------------------- #

    def infer(self, req: InferRequest) -> InferResult:
        self.infer_attempts += 1
        raise ModelUnavailable(self.reason)

    def stream(self, req: InferRequest) -> Iterator[str]:
        self.infer_attempts += 1
        raise ModelUnavailable(self.reason)

    def cancel(self, request_id: str) -> bool:
        """False, not True: nothing was running, so nothing was cancelled. A True
        here would be a small lie that hides a leaked request elsewhere."""
        return False

    # -- introspection ------------------------------------------------------ #

    def status(self) -> RuntimeStatus:
        return RuntimeStatus(state=RuntimeState.ABSENT, detail=self.reason)

    def metadata(self) -> ModelMetadata:
        """All fields None. There is no model, so there is nothing to describe;
        inventing a name or a size here is exactly the fabricated telemetry the
        mandate forbids."""
        return ModelMetadata(source_path=self.configured_path)

    def capabilities(self) -> frozenset:
        return frozenset()

    def resource_requirements(self) -> Resources:
        """`unknown=True` rather than zeros: requirements depend on the model that
        is not here. Zero would read as "needs nothing"."""
        return Resources(unknown=True)


def demo() -> None:
    """One runnable check: the null backend fails honestly on every path."""
    a = NullAdapter()

    st = a.status()
    assert st.state is RuntimeState.ABSENT and not st.healthy
    assert "no model configured" in st.detail

    for call in (a.load, lambda: a.infer(_req()), lambda: next(a.stream(_req()))):
        try:
            call()
            raise AssertionError("a null backend returned instead of raising")
        except ModelUnavailable as e:
            code, detail = e.for_wire()
            assert code == 1 and detail.startswith("MODEL_UNAVAILABLE:")
            assert "\n" not in detail and all(0x20 <= ord(c) <= 0x7E for c in detail)

    assert a.cancel("anything") is False
    assert a.capabilities() == frozenset()
    assert a.metadata().name is None and a.metadata().parameters is None
    assert a.resource_requirements().unknown is True
    a.unload()  # must not raise

    # require_ready() must surface the same typed failure the bridge reports.
    try:
        a.require_ready()
        raise AssertionError("require_ready() passed with no model")
    except ModelUnavailable:
        pass

    # A path that was configured but is missing names the path, not a generic error.
    b = NullAdapter(configured_path="/nonexistent/model.bin")
    assert "/nonexistent/model.bin" in b.status().detail
    assert b.metadata().source_path == "/nonexistent/model.bin"

    print("null_adapter demo: MODEL_UNAVAILABLE on load/infer/stream, "
          "no fabricated metadata, no fabricated capability — OK")


def _req() -> InferRequest:
    return InferRequest(request_id="demo", system_contract="c", contract_version=1,
                        context="", user_request="anything")


if __name__ == "__main__":
    demo()
