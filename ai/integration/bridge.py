"""
ai/integration/bridge.py — the host half of the SUTRA AI bridge.

This process is where a model would run. It never runs inside SUTRA: the OS
speaks the schema over COM2 and this end speaks it back, so "the model" is always
a separate address space on the other side of a serial line (see the mandate: the
LLM does not go into the kernel, and it does not go into the OS either).

What it does, in order, and nothing else:

  1. **Verifies the System Contract pin** (`ai/prompt/PROMPT_CONTRACT.md` rule 2)
     by hashing the contract file in binary mode. On mismatch it refuses to serve
     the session — an unverified prompt is not "probably fine", it is a different
     contract than the one that was reviewed.
  2. **Learns the tool registry from the OS**, from the HELLO + TOOLS frames the
     service publishes. Nothing about the registry is hardcoded here: not a tool
     name, not an opcode, not an argument shape, not which tools are implemented.
     If the OS publishes a tool this file has never heard of, the model is told
     about it; if the OS stops publishing one, the model stops seeing it.
  3. **Observes real state before reasoning** by asking the OS for it (an ACTION
     frame for the OS's own context tool) and using the RESULT verbatim as the
     context in the prompt. The bridge never composes system state itself: it has
     no way to know SUTRA's tick count or free memory, and inventing one is the
     fabricated telemetry the mandate forbids.
  4. **Asks the configured backend**, through `ai/runtime/adapter.py`. With no
     model configured that backend is `NullAdapter` and the answer is a real
     `MODEL_UNAVAILABLE`, which is reported to the OS as a typed `kind=6` ERROR
     frame. There is no branch in this file that produces model text without a
     backend having produced it.
  5. **Converts model output to an action only through `parse_action()`**, which
     accepts exactly one canonical JSON object naming a tool the OS published,
     with the argument shape the OS published. Anything else is
     `MALFORMED_OUTPUT`. Model text never becomes a shell command, a path, or a
     syscall by any other route — there is no other route.

Every step appends a JSON line to the session log, so a run can be audited after
the fact rather than believed.

Standard library only (see adapter.py): the bridge must run on a bare python3.
"""

from __future__ import annotations

import argparse
import hmac
import hashlib
import json
import os
import re
import socket
import struct
import sys
import time
import zlib
from dataclasses import dataclass
from typing import Optional

from ..runtime.adapter import (
    AdapterError,
    InferRequest,
    MalformedOutput,
    ModelAdapter,
)
from ..runtime.null_adapter import NullAdapter
from ..runtime.host_adapter import HostAdapter

# --------------------------------------------------------------------------- #
# The wire format. A deliberate second implementation of user/ai_ast.c: if the C
# encoder and this codec ever disagree about a byte, a frame fails CRC or decode
# on the other side instead of being quietly accepted.
# --------------------------------------------------------------------------- #

MAGIC      = b"SUTA"
SCHEMA_VER = 1
HDR_SIZE   = 20
FRAME_MAX  = 4096
ARG_MAX    = 7
STR_MAX    = 255
PATH_MAX   = 13

KIND_HELLO, KIND_TOOLS, KIND_REQUEST = 1, 2, 3
KIND_ACTION, KIND_RESULT, KIND_ERROR, KIND_CANCEL, KIND_APPROVAL = 4, 5, 6, 7, 8
KIND_NAME = {1: "hello", 2: "tools", 3: "request", 4: "action",
             5: "result", 6: "error", 7: "cancel", 8: "approval"}

T_STR, T_U64, T_I64, T_BOOL, T_PATH = 1, 2, 3, 4, 5
T_NAME = {T_STR: "str", T_U64: "u64", T_I64: "i64", T_BOOL: "bool", T_PATH: "path"}
T_CODE = {v: k for k, v in T_NAME.items()}

# The result taxonomy and the contract-word layout (schema §3.1). These are the
# SCHEMA, like KIND_NAME above — not registry knowledge: which codes a given tool
# can really return is published per tool by the OS and never assumed here.
ERR_NAME = {0: "ok", 1: "not_implemented", 2: "unsupported", 3: "denied", 4: "io",
            5: "noent", 6: "exists", 7: "busy", 8: "inval", 9: "nospc",
            10: "verify"}
OUT_NAME = {0: "none", 1: "text", 2: "key=value"}
CW_VERIFY_SHIFT, CW_VERIFY_MASK = 0, 0xFFFF
CW_OUT_SHIFT, CW_OUT_MASK = 16, 0xFF
CW_ERR_SHIFT, CW_ERR_MASK = 24, 0xFFFFFFFF
CW_RISK_SHIFT, CW_RISK_MASK = 56, 0x0F
CW_CONFIRM_SHIFT = 60
POLICY_MAX_SHIFT, POLICY_MAX_MASK = 16, 0xFFFF
POLICY_TIMEOUT_SHIFT, POLICY_TIMEOUT_MASK = 32, 0xFFFF
POLICY_KNOWN_MASK = 0x0000FFFFFFFF01FF
RISK_NAME = {
    0: "read-only",
    1: "reversible-workspace",
    2: "irreversible-workspace",
    3: "system-mutation",
    4: "network-operation",
    5: "security-policy",
}

# The capability bits that mean "this tool can change the machine" (CAP_PROC 1<<1,
# CAP_FS_WRITE 1<<6 — kernel/security/capability.h). Used for exactly one decision:
# a tool the OS declares mutating may never be auto-invoked to gather context, no
# matter what the config file lists. See Session.observe().
MUTATING_CAPS = (1 << 1) | (1 << 6)

# Exactly user/ai_ast.c:name_char() + ai_path_valid(): absolute, 8.3, no '.'/'/'
# in a name component, no space, no shell metacharacter. Kept identical so this
# side never builds a path the OS will reject as AI_REJ_PATH.
PATH_RE = re.compile(r"^/[A-Za-z0-9_~-]{1,8}(\.[A-Za-z0-9_~-]{1,3})?$")
CHALLENGE_RE = re.compile(r"\bchallenge=([0-9]+)\b")
def _load_approval_key():
    """Load the deployment-provisioned key; absence is an intentional denial."""
    path = os.environ.get("SUTRA_APPROVAL_KEY_FILE")
    if path:
        try:
            with open(path, "rb") as key_file:
                key = key_file.read()
        except OSError as exc:
            raise WireError("approval key file unavailable: %s" % exc)
        if len(key) != 32:
            raise WireError("approval key file must contain exactly 32 bytes")
        return key
    # Hex is useful for CI and controlled launchers, while still requiring an
    # explicit provisioning input. There is deliberately no built-in fallback.
    encoded = os.environ.get("SUTRA_APPROVAL_KEY_HEX")
    if encoded:
        try:
            key = bytes.fromhex(encoded)
        except ValueError:
            raise WireError("SUTRA_APPROVAL_KEY_HEX is not valid hex")
        if len(key) != 32:
            raise WireError("SUTRA_APPROVAL_KEY_HEX must encode 32 bytes")
        return key
    return None


class WireError(Exception):
    """A frame that is not what the schema describes. Never repaired, never guessed."""


APPROVAL_KEY = _load_approval_key()


def encode_arg(kind: int, value) -> bytes:
    """One wire argument. Raises rather than coercing: a str where the tool wants a
    u64 is a real error and must not become 0."""
    if kind in (T_STR, T_PATH):
        if not isinstance(value, str) or not value:
            raise WireError(f"{T_NAME[kind]} argument must be a non-empty str")
        raw = value.encode("ascii", "strict")      # non-ASCII raises, never replaces
        if len(raw) > STR_MAX:
            raise WireError(f"string argument is {len(raw)} bytes, max {STR_MAX}")
        if any(b < 0x20 or b > 0x7E for b in raw):
            raise WireError("string argument has a byte outside 0x20..0x7E")
        if kind == T_PATH and not PATH_RE.match(value):
            raise WireError(f"not a legal SUTRA path: {value!r}")
        return struct.pack("<HH", kind, len(raw)) + raw
    if kind in (T_U64, T_I64):
        if not isinstance(value, int) or isinstance(value, bool):
            raise WireError(f"{T_NAME[kind]} argument must be an int")
        fmt = "<Q" if kind == T_U64 else "<q"
        return struct.pack("<HH", kind, 8) + struct.pack(fmt, value)
    if kind == T_BOOL:
        if not isinstance(value, bool):
            raise WireError("bool argument must be a bool")
        return struct.pack("<HH", kind, 1) + bytes([1 if value else 0])
    raise WireError(f"unknown argument type {kind}")


def encode(kind: int, seq: int, opcode: int, args=()) -> bytes:
    """A complete frame, CRC over the body only, exactly like ai_encode()."""
    if kind not in KIND_NAME:
        raise WireError(f"kind {kind} is not in the schema")
    if len(args) > ARG_MAX:
        raise WireError(f"{len(args)} arguments, max {ARG_MAX}")
    body = struct.pack("<HH", opcode, len(args))
    for a_kind, a_val in args:
        body += encode_arg(a_kind, a_val)
    if HDR_SIZE + len(body) > FRAME_MAX:
        raise WireError(f"frame would be {HDR_SIZE + len(body)} bytes, max {FRAME_MAX}")
    crc = zlib.crc32(body) & 0xFFFFFFFF
    return (MAGIC + struct.pack("<HHIII", SCHEMA_VER, kind, seq, len(body), crc) + body)


@dataclass(frozen=True)
class Frame:
    kind: int
    seq: int
    opcode: int
    args: tuple          # ((type_code, value), ...)

    def arg(self, i: int, want: Optional[int] = None):
        if i >= len(self.args):
            raise WireError(f"{KIND_NAME.get(self.kind, self.kind)} frame has no "
                            f"argument {i} (it has {len(self.args)})")
        kind, val = self.args[i]
        if want is not None and kind != want:
            raise WireError(f"argument {i} is {T_NAME.get(kind, kind)}, "
                            f"expected {T_NAME[want]}")
        return val

    def describe(self) -> str:
        return "%s seq=%d opcode=%d args=%s" % (
            KIND_NAME.get(self.kind, self.kind), self.seq, self.opcode,
            [(T_NAME.get(k, k), v) for k, v in self.args])


def decode(buf: bytes) -> Frame:
    """Full decode with the same refusals as ai_decode(): a frame that is wrong in
    any way raises. There is no lenient mode and no partial acceptance."""
    if len(buf) < HDR_SIZE:
        raise WireError(f"{len(buf)} bytes is shorter than a header")
    if buf[:4] != MAGIC:
        raise WireError(f"bad magic {buf[:4]!r}")
    ver, kind = struct.unpack_from("<HH", buf, 4)
    seq, blen, crc = struct.unpack_from("<III", buf, 8)
    if ver != SCHEMA_VER:
        raise WireError(f"schema version {ver}, this bridge speaks {SCHEMA_VER}")
    if kind not in KIND_NAME:
        raise WireError(f"kind {kind} is not in the schema")
    if blen < 4 or HDR_SIZE + blen > FRAME_MAX or len(buf) < HDR_SIZE + blen:
        raise WireError(f"body_len {blen} does not fit the frame ({len(buf)} bytes)")
    body = buf[HDR_SIZE:HDR_SIZE + blen]
    if (zlib.crc32(body) & 0xFFFFFFFF) != crc:
        raise WireError("CRC mismatch: 0x%08X on the wire, 0x%08X computed"
                        % (crc, zlib.crc32(body) & 0xFFFFFFFF))
    opcode, n_args = struct.unpack_from("<HH", body, 0)
    if n_args > ARG_MAX:
        raise WireError(f"{n_args} arguments, max {ARG_MAX}")
    args, off = [], 4
    for i in range(n_args):
        if off + 4 > blen:
            raise WireError(f"argument {i} header runs past the body")
        a_kind, a_len = struct.unpack_from("<HH", body, off)
        off += 4
        if off + a_len > blen:
            raise WireError(f"argument {i} payload runs past the body")
        pay = body[off:off + a_len]
        off += a_len
        if a_kind in (T_STR, T_PATH):
            if a_len == 0:
                raise WireError(f"argument {i}: a zero-length string is not legal")
            if any(b < 0x20 or b > 0x7E for b in pay):
                raise WireError(f"argument {i}: byte outside 0x20..0x7E")
            val = pay.decode("ascii")
            if a_kind == T_PATH and not PATH_RE.match(val):
                raise WireError(f"argument {i}: {val!r} is not a legal SUTRA path")
        elif a_kind in (T_U64, T_I64):
            if a_len != 8:
                raise WireError(f"argument {i}: {T_NAME[a_kind]} needs 8 bytes")
            val = struct.unpack("<Q" if a_kind == T_U64 else "<q", pay)[0]
        elif a_kind == T_BOOL:
            if a_len != 1 or pay[0] > 1:
                raise WireError(f"argument {i}: bool must be one byte, 0 or 1")
            val = bool(pay[0])
        else:
            raise WireError(f"argument {i}: unknown type {a_kind}")
        args.append((a_kind, val))
    if off != blen:
        raise WireError(f"{blen - off} trailing byte(s) after {n_args} argument(s)")
    return Frame(kind=kind, seq=seq, opcode=opcode, args=tuple(args))


class Reader:
    """Byte stream -> frames, with the same resync rule as the kernel framer
    (kernel/drivers/ai_frame.c): on garbage, drop one byte and look for the next
    magic. A serial line is not a reliable message channel and pretending it is
    would mean losing every frame after the first stray byte."""

    def __init__(self):
        self.buf = bytearray()
        self.resyncs = 0

    def feed(self, chunk: bytes):
        """Yield every complete frame now available. Malformed frames are raised
        (the caller logs and continues) rather than skipped silently."""
        self.buf += chunk
        while True:
            i = self.buf.find(MAGIC)
            if i < 0:
                # keep only a possible partial magic at the tail
                if len(self.buf) > 3:
                    self.resyncs += 1
                    del self.buf[:len(self.buf) - 3]
                return
            if i > 0:
                self.resyncs += 1
                del self.buf[:i]
            if len(self.buf) < HDR_SIZE:
                return
            blen = struct.unpack_from("<I", self.buf, 12)[0]
            if HDR_SIZE + blen > FRAME_MAX:
                self.resyncs += 1          # a bogus length: this is not a header
                del self.buf[:1]
                continue
            if len(self.buf) < HDR_SIZE + blen:
                return
            raw = bytes(self.buf[:HDR_SIZE + blen])
            del self.buf[:HDR_SIZE + blen]
            yield raw


# --------------------------------------------------------------------------- #
# The System Contract pin (PROMPT_CONTRACT.md rule 2).
# --------------------------------------------------------------------------- #

class ContractError(Exception):
    """The contract on disk is not the contract that was reviewed."""


@dataclass(frozen=True)
class Contract:
    path: str
    version: int
    sha256: str
    size: int
    text: str


def load_contract(contract_md: str) -> Contract:
    """Read the pin out of PROMPT_CONTRACT.md, hash the pinned file in binary mode,
    and refuse on any disagreement.

    The pin is parsed from the document rather than duplicated in Python: two
    copies of a hash drift, and the copy in code would win silently. Binary mode
    matters — reading in text mode on a host that rewrites newlines would hash
    something the file does not contain.
    """
    base = os.path.dirname(os.path.abspath(contract_md))
    try:
        with open(contract_md, "r", encoding="utf-8") as f:
            doc = f.read()
    except OSError as exc:
        raise ContractError(f"cannot read the contract rules: {exc}") from exc

    def row(label: str) -> str:
        m = re.search(r"^\|\s*%s\s*\|\s*`?([^|`]+)`?\s*\|" % re.escape(label),
                      doc, re.MULTILINE)
        if not m:
            raise ContractError(f"PROMPT_CONTRACT.md has no '{label}' pin row")
        return m.group(1).strip()

    rel      = row("File")
    version  = int(row("Contract version"))
    want_sha = row("SHA-256").lower()
    want_len = int(re.match(r"(\d+)", row("Size")).group(1))
    path     = os.path.join(base, os.path.basename(rel))

    if not re.fullmatch(r"[0-9a-f]{64}", want_sha):
        raise ContractError(f"pinned SHA-256 is not a sha256 digest: {want_sha!r}")
    try:
        with open(path, "rb") as f:                      # binary: rule 2
            raw = f.read()
    except OSError as exc:
        raise ContractError(f"pinned contract file is missing: {exc}") from exc

    got = hashlib.sha256(raw).hexdigest()
    if got != want_sha or len(raw) != want_len:
        raise ContractError(
            "contract pin mismatch: %s is %d bytes / %s, the pin says %d bytes / %s "
            "— refusing to serve a session with an unverified system contract"
            % (rel, len(raw), got, want_len, want_sha))
    return Contract(path=rel, version=version, sha256=got, size=len(raw),
                    text=raw.decode("utf-8"))


# --------------------------------------------------------------------------- #
# Configuration and backend selection.
# --------------------------------------------------------------------------- #

def load_config(path: str) -> dict:
    """TOML config, or documented defaults if it is absent. A missing config is a
    real, reportable condition — it is never treated as "a model is configured"."""
    cfg = {"model": {}, "bridge": {}, "limits": {}}
    if not os.path.exists(path):
        cfg["model"]["reason"] = f"no config file at {path}"
        return cfg
    import tomllib                                   # stdlib since 3.11
    with open(path, "rb") as f:
        loaded = tomllib.load(f)
    for section in cfg:
        if isinstance(loaded.get(section), dict):
            cfg[section].update(loaded[section])
    return cfg


def select_adapter(cfg: dict) -> ModelAdapter:
    """Select null or the explicitly host-local reference backend.

    The host backend is intentionally labelled as such; it is not guest-native
    inference and must never be inferred from an empty/default configuration.
    """
    model = cfg.get("model", {})
    backend = str(model.get("backend", "auto")).strip().lower()
    raw_path = str(model.get("path", "")).strip()

    if backend in ("", "auto", "null"):
        if not raw_path:
            return NullAdapter(reason=model.get("reason") or "")
        if not os.path.exists(raw_path):
            return NullAdapter(configured_path=raw_path)
        if backend == "null":
            return NullAdapter(reason="null backend explicitly selected")
        if not raw_path.lower().endswith(".safetensors"):
            return NullAdapter(reason=("model file present but host-local backend "
                                       "requires safetensors: %s" % raw_path))
        backend = "host"
    if backend in ("host", "host-local", "qwen3_host", "qwen3-host"):
        limits = cfg.get("limits", {})
        return HostAdapter(
            raw_path,
            tokenizer_path=model.get("tokenizer_path"),
            max_context=min(int(limits.get("max_context_tokens", 8)), HostAdapter.MAX_CONTEXT),
            max_new_tokens=min(int(limits.get("max_new_tokens", 1)), HostAdapter.MAX_NEW_TOKENS),
            chunk_rows=int(limits.get("chunk_rows", 256)),
        )
    return NullAdapter(reason=f"unknown backend {backend!r} in the config")


# --------------------------------------------------------------------------- #
# The registry, as published by the OS. Nothing here is hardcoded.
# --------------------------------------------------------------------------- #

@dataclass(frozen=True)
class Tool:
    name: str
    opcode: int
    implemented: bool
    required_caps: int
    summary: str
    argspec: str                      # "path,u64" | "-" — from ai_argspec()
    contract: int = 0                 # packed word from ai_contract_word(), §3.1
    policy: int = 0                   # packed mutation/resource policy word

    @property
    def arg_types(self) -> tuple:
        return () if self.argspec == "-" else tuple(self.argspec.split(","))

    # The three declared contract fields, unpacked with the schema's own shifts.
    # Nothing about a tool's behaviour is inferred from its name here.
    @property
    def verify_op(self) -> int:
        return (self.contract >> CW_VERIFY_SHIFT) & CW_VERIFY_MASK

    @property
    def out_shape(self) -> str:
        return OUT_NAME.get((self.contract >> CW_OUT_SHIFT) & CW_OUT_MASK, "?")

    @property
    def failures(self) -> tuple:
        """The failure codes this tool really can return, by name. An unnamed bit is
        surfaced as `code<n>` rather than dropped: a code this host does not know is
        still a real outcome the OS declared."""
        mask = (self.contract >> CW_ERR_SHIFT) & CW_ERR_MASK
        return tuple(ERR_NAME.get(b, "code%d" % b)
                     for b in range(1, 32) if mask & (1 << b))

    @property
    def risk_class(self) -> int:
        return (self.contract >> CW_RISK_SHIFT) & CW_RISK_MASK

    @property
    def risk_name(self) -> str:
        return RISK_NAME.get(self.risk_class, "unknown")

    @property
    def requires_confirmation(self) -> bool:
        return bool((self.contract >> CW_CONFIRM_SHIFT) & 1)

    @property
    def max_bytes(self) -> int:
        return (self.policy >> POLICY_MAX_SHIFT) & POLICY_MAX_MASK

    @property
    def timeout_ms(self) -> int:
        return (self.policy >> POLICY_TIMEOUT_SHIFT) & POLICY_TIMEOUT_MASK


ACTION_FENCE = "sutra-action"
_FENCE_RE = re.compile(r"```" + ACTION_FENCE + r"\s*\n(.*?)```", re.DOTALL)


def format_block(tools) -> str:
    """The concrete action syntax the model must emit, generated from the SAME
    registry the validator enforces (each tool's argument shape comes from the OS's
    published `argspec`). Generated rather than written down so the instruction and
    the enforcement cannot drift, and injected as session context rather than baked
    into the contract — the contract is model- and machine-independent."""
    return (
        "A reply is prose for the operator. When an action is needed, add exactly "
        "one fenced block, and nothing else inside it:\n\n"
        "```" + ACTION_FENCE + "\n"
        '{"tool": "<name from the list above>", "args": [<declared arguments>]}\n'
        "```\n\n"
        "Argument order and types are the ones the OS published for that tool "
        "(`path` is an absolute SUTRA 8.3 path such as /NOTES.TXT). A block that is "
        "not exactly this shape is rejected by the operating system and nothing "
        "runs. No action needed: emit no block."
    )


@dataclass(frozen=True)
class Action:
    tool: Tool
    args: tuple                      # ((type_code, value), ...) ready for encode()


def parse_action(text: str, tools) -> Optional[Action]:
    """Model text -> one validated action, or None when the reply contains no action.

    **This is the only route from model output to an OS action.** It converts
    nothing else: no shell string, no path taken from prose, no "obvious intent".
    Every refusal raises `MalformedOutput`, which the caller reports to the OS as a
    typed error frame; a rejected action does not become a different action.

    `tools` is the registry the OS published this session — the sole source of legal
    names, argument counts, and argument types.
    """
    if not isinstance(text, str):
        raise MalformedOutput("backend returned %s, not text" % type(text).__name__)
    blocks = _FENCE_RE.findall(text)
    if not blocks:
        return None                          # a plain answer is not malformed
    if len(blocks) > 1:
        raise MalformedOutput("%d action blocks in one reply; the contract allows one"
                              % len(blocks))
    try:
        obj = json.loads(blocks[0])
    except ValueError as exc:
        raise MalformedOutput("action block is not valid JSON: %s" % exc) from exc
    if not isinstance(obj, dict):
        raise MalformedOutput("action block is a %s, not an object"
                              % type(obj).__name__)
    extra = set(obj) - {"tool", "args"}
    if extra:
        raise MalformedOutput("action has unexpected key(s): %s"
                              % ", ".join(sorted(extra)))
    name = obj.get("tool")
    if not isinstance(name, str):
        raise MalformedOutput("action has no 'tool' name")
    by_name = {t.name: t for t in tools}
    tool = by_name.get(name)
    if tool is None:
        raise MalformedOutput("tool %r was not published by the OS this session"
                              % name)
    raw_args = obj.get("args", [])
    if not isinstance(raw_args, list):
        raise MalformedOutput("'args' must be a list, got %s"
                              % type(raw_args).__name__)
    want = tool.arg_types
    if len(raw_args) != len(want):
        raise MalformedOutput("%s takes %d argument(s) (%s), got %d"
                              % (tool.name, len(want), tool.argspec, len(raw_args)))
    args = tuple(_coerce(tool, i, want[i], raw_args[i])
                 for i in range(len(want)))
    if tool.max_bytes:
        for i, (kind, value) in enumerate(args):
            if want[i] == "u64" and value > tool.max_bytes:
                raise MalformedOutput("%s argument %d exceeds the published "
                                      "max_bytes=%d" %
                                      (tool.name, i, tool.max_bytes))
        text_bytes = sum(len(value.encode("ascii")) for i, (kind, value) in
                         enumerate(args) if want[i] in ("str", "path"))
        if text_bytes > tool.max_bytes:
            raise MalformedOutput("%s text payload exceeds the published "
                                  "max_bytes=%d" % (tool.name, tool.max_bytes))
    return Action(tool=tool, args=args)


def _coerce(tool: Tool, i: int, want: str, val):
    """One argument, checked against the type the OS declared. Nothing is coerced
    across types: a string where a u64 belongs is an error, not a parse."""
    code = T_CODE.get(want)
    if code is None:
        raise MalformedOutput("%s argument %d has unknown declared type %r"
                              % (tool.name, i, want))
    if code in (T_STR, T_PATH):
        if not isinstance(val, str) or not val:
            raise MalformedOutput("%s argument %d must be a non-empty string"
                                  % (tool.name, i))
        if len(val.encode("utf-8", "replace")) > STR_MAX or not val.isascii():
            raise MalformedOutput("%s argument %d must be <=%d ASCII characters"
                                  % (tool.name, i, STR_MAX))
        if any(ord(c) < 0x20 or ord(c) > 0x7E for c in val):
            raise MalformedOutput("%s argument %d has a control character"
                                  % (tool.name, i))
        if code == T_PATH and not PATH_RE.match(val):
            raise MalformedOutput("%s argument %d: %r is not a legal SUTRA path "
                                  "(absolute, 8.3, no traversal)" % (tool.name, i, val))
    elif code == T_BOOL:
        if not isinstance(val, bool):
            raise MalformedOutput("%s argument %d must be true or false"
                                  % (tool.name, i))
    else:
        if isinstance(val, bool) or not isinstance(val, int):
            raise MalformedOutput("%s argument %d must be an integer"
                                  % (tool.name, i))
        lo, hi = (0, 2 ** 64 - 1) if code == T_U64 else (-2 ** 63, 2 ** 63 - 1)
        if not lo <= val <= hi:
            raise MalformedOutput("%s argument %d is out of range for %s"
                                  % (tool.name, i, want))
    return (code, val)


# --------------------------------------------------------------------------- #
# The session.
# --------------------------------------------------------------------------- #

EXIT_OK, EXIT_CONTRACT, EXIT_TRANSPORT, EXIT_NO_MODEL, EXIT_PROTOCOL = 0, 3, 4, 5, 6


class Session:
    """One conversation with one booted SUTRA. Owns the socket, the sequence space,
    and the audit log; owns no knowledge of the OS's capabilities."""

    def __init__(self, sock, adapter: ModelAdapter, contract: Contract,
                 log_path: Optional[str] = None, deadline_s: float = 30.0,
                 max_tokens: int = 512, max_turns: int = 4,
                 approve_mutations: bool = False):
        self.sock = sock
        self.adapter = adapter
        self.contract = contract
        self.deadline_s = deadline_s
        self.max_tokens = max_tokens
        self.max_turns = max_turns
        self.approve_mutations = approve_mutations
        self.reader = Reader()
        self.pending = []            # decoded frames not yet consumed
        self.tools = []
        self.challenge = None
        self.seq = 0x1000            # host frames live in their own seq range
        self.log_file = open(log_path, "w", encoding="utf-8") if log_path else None
        self.events = []

    # -- audit -------------------------------------------------------------- #

    def log(self, ev: str, **kw):
        rec = dict(ev=ev, t=round(time.time(), 3), **kw)
        self.events.append(rec)
        line = json.dumps(rec, sort_keys=True)
        if self.log_file:
            self.log_file.write(line + "\n")
            self.log_file.flush()
        print("[bridge] " + line, flush=True)

    def close(self):
        if self.log_file:
            self.log_file.close()
            self.log_file = None

    # -- transport ---------------------------------------------------------- #

    def send(self, kind: int, seq: int, opcode: int, args=()) -> int:
        frame = encode(kind, seq, opcode, args)
        self.sock.sendall(frame)
        self.log("sent", kind=KIND_NAME[kind], seq=seq, opcode=opcode,
                 bytes=len(frame), crc="0x%08X" % (zlib.crc32(frame[HDR_SIZE:])
                                                  & 0xFFFFFFFF))
        return len(frame)

    def next_seq(self) -> int:
        self.seq += 1
        return self.seq

    def recv(self, timeout: float) -> Frame:
        """One frame, or TimeoutError. A frame that fails to decode is logged and
        skipped — the OS is entitled to send something this bridge refuses, and the
        refusal is recorded rather than crashing the session."""
        end = time.monotonic() + timeout
        while True:
            if self.pending:
                return self.pending.pop(0)
            remain = end - time.monotonic()
            if remain <= 0:
                raise TimeoutError("no frame from the OS in %.1fs" % timeout)
            self.sock.settimeout(min(0.25, remain))
            try:
                chunk = self.sock.recv(4096)
            except socket.timeout:
                continue
            if not chunk:
                raise TimeoutError("the OS closed the bridge socket")
            for raw in self.reader.feed(chunk):
                try:
                    self.pending.append(decode(raw))
                except WireError as exc:
                    self.log("undecodable_frame", bytes=len(raw), reason=str(exc))


    # -- handshake ---------------------------------------------------------- #

    def handshake(self, timeout: float = 30.0):
        """Read HELLO, then exactly the number of TOOLS frames it announces. The
        count comes from the OS, so a truncated registry is detected here instead of
        silently producing a prompt that under-reports what the machine can do."""
        hello = self.recv(timeout)
        if hello.kind != KIND_HELLO:
            raise WireError("first frame was %s, expected hello" % hello.describe())
        banner, n_tools = hello.arg(0, T_STR), hello.arg(1, T_U64)
        match = CHALLENGE_RE.search(banner)
        if match is None:
            raise WireError("HELLO did not publish an operator challenge")
        self.challenge = int(match.group(1), 10)
        self.log("hello", seq=hello.seq, banner=banner, challenge=self.challenge,
                 tools_announced=n_tools)

        for _ in range(n_tools):
            f = self.recv(timeout)
            if f.kind != KIND_TOOLS:
                raise WireError("expected a tools frame, got " + f.describe())
            tool = Tool(name=f.arg(0, T_STR), opcode=f.opcode,
                        implemented=bool(f.arg(1, T_U64)),
                        required_caps=f.arg(2, T_U64), summary=f.arg(3, T_STR),
                        argspec=f.arg(4, T_STR), contract=f.arg(5, T_U64),
                        policy=f.arg(6, T_U64))
            if tool.policy & ~POLICY_KNOWN_MASK:
                raise WireError("%s publishes reserved policy bits" % tool.name)
            if ((tool.policy & 0xFF) != tool.risk_class or
                    bool((tool.policy >> 8) & 1) != tool.requires_confirmation):
                raise WireError("%s has inconsistent contract/policy metadata"
                                % tool.name)
            self.tools.append(tool)
        if len(self.tools) != n_tools:
            raise WireError("the OS announced %d tools and published %d"
                            % (n_tools, len(self.tools)))
        by_op = {t.opcode: t.name for t in self.tools}
        self.log("registry",
                 tools=[dict(name=t.name, opcode=t.opcode, args=t.argspec,
                             implemented=t.implemented, caps=t.required_caps,
                             out=t.out_shape, errors=list(t.failures),
                              verify=by_op.get(t.verify_op, "") if t.verify_op else "",
                              risk=t.risk_name,
                              confirm=t.requires_confirmation,
                              max_bytes=t.max_bytes,
                              timeout_ms=t.timeout_ms)
                         for t in self.tools],
                 n=len(self.tools),
                 implemented=sum(1 for t in self.tools if t.implemented))

    # -- OBSERVE ------------------------------------------------------------ #

    def observe(self, context_tools, timeout: float = 20.0) -> str:
        """Real system state, gathered by asking the OS for it.

        The bridge cannot know SUTRA's uptime, memory, workspace or process table, so
        it does not describe them: it invokes the OS's own zero-argument context
        tool(s) and uses the returned text verbatim. Which tools those are is
        configuration, not knowledge baked into this file; a name the OS did not
        publish (or did not implement) is skipped and recorded, never faked.

        The mutating check is enforcement, not documentation: this runs BEFORE the
        model has asked for anything, so a config that named fs.write or process.spawn
        would otherwise change the machine on nobody's authority. The OS's own
        published required_caps decides, so no name can dodge the rule.
        """
        parts = []
        by_name = {t.name: t for t in self.tools}
        for name in context_tools:
            tool = by_name.get(name)
            if (tool is None or not tool.implemented or tool.arg_types
                    or tool.required_caps & MUTATING_CAPS):
                self.log("observe_skipped", tool=name,
                         reason=("not published by this OS" if tool is None else
                                 "not implemented" if not tool.implemented else
                                 "declares mutating capabilities (0x%x): context is "
                                 "gathered before the model asks, so it must not "
                                 "change the machine" % tool.required_caps
                                 if tool.required_caps & MUTATING_CAPS else
                                 "takes arguments (%s)" % tool.argspec))
                continue
            seq = self.next_seq()
            self.send(KIND_ACTION, seq, tool.opcode)
            try:
                while True:
                    f = self.recv(timeout)
                    if f.seq < seq:
                        self.log("observe_unexpected", tool=name, frame=f.describe(), note="dropped old frame")
                        continue
                    break
            except TimeoutError as exc:
                self.log("observe_failed", tool=name, reason=str(exc))
                continue
            if f.kind == KIND_ERROR:
                self.log("observe_refused", tool=name, code=f.arg(0, T_U64),
                         detail=(f.args[1][1] if len(f.args) > 1 else ""))
                continue
            if f.kind != KIND_RESULT or f.seq != seq:
                self.log("observe_unexpected", tool=name, frame=f.describe())
                continue
            err = f.arg(0, T_U64)
            out = f.args[2][1] if len(f.args) > 2 else ""
            self.log("observed", tool=name, err=err, obs_delta=f.arg(1, T_U64),
                     chars=len(out))
            if err == 0 and out:
                parts.append("%s: %s" % (name, out))
        return "\n".join(parts)


    # -- REASON -> ACT -> OBSERVE AGAIN ------------------------------------- #

    def report_adapter_error(self, exc: AdapterError) -> int:
        """Send the real failure to the OS as a typed error frame. This is the only
        thing that happens when there is no answer: no placeholder text, no retry
        with a different prompt, no 'best effort' action."""
        code, detail = exc.for_wire()
        seq = self.next_seq()
        self.log("adapter_error", code=code, name=exc.code.name, detail=detail,
                 retryable=exc.retryable)
        try:
            self.send(KIND_ERROR, seq, 0, ((T_U64, code), (T_STR, detail or
                                                           exc.code.name)))
        except (WireError, OSError) as send_exc:
            self.log("error_frame_unsent", reason=str(send_exc))
            return EXIT_TRANSPORT
        return EXIT_NO_MODEL

    def confirm_action(self, action: Action) -> bool:
        """Obtain operator approval outside the model output.

        A model action is never treated as approval. In interactive operation the
        operator must explicitly type `y`; in non-interactive operation the safe
        default is denial unless the caller deliberately selected --approve-
        mutations for a controlled harness.
        """
        if not action.tool.requires_confirmation:
            return True
        prompt = ("SUTRA requests %s (%s) for tool %s with args %r. "
                  "Approve? [y/N] " %
                  (action.tool.risk_name, "irreversible" if action.tool.risk_class == 2
                   else "reversible" if action.tool.risk_class == 1 else "system",
                   action.tool.name, [v for _, v in action.args]))
        if self.approve_mutations:
            self.log("confirmation_approved", tool=action.tool.name,
                     mode="explicit-harness-approval")
            return True
        if not sys.stdin.isatty():
            self.log("confirmation_denied", tool=action.tool.name,
                     reason="non-interactive bridge has no operator confirmation")
            return False
        try:
            answer = input(prompt)
        except EOFError:
            self.log("confirmation_denied", tool=action.tool.name,
                     reason="operator input closed")
            return False
        approved = answer.strip().lower() in ("y", "yes")
        self.log("confirmation_" + ("approved" if approved else "denied"),
                 tool=action.tool.name, mode="operator")
        return approved

    def send_approval(self, action: Action, action_seq: int, action_frame: bytes):
        if self.challenge is None:
            raise WireError("operator challenge is not established")
        if APPROVAL_KEY is None:
            raise WireError("approval key is not provisioned")
        msg = struct.pack("<Q", self.challenge) + action_frame
        token = hmac.new(APPROVAL_KEY, msg, hashlib.sha256).hexdigest()
        self.send(KIND_APPROVAL, self.next_seq(), action.tool.opcode,
                  ((T_U64, action_seq), (T_U64, action.tool.opcode),
                   (T_STR, token)))
        self.log("approval_authenticated", tool=action.tool.name,
                 action_seq=action_seq)

    def run(self, user_request: str, context_tools) -> int:
        """The closed loop: OBSERVE -> REASON -> ACT -> OBSERVE AGAIN -> REPORT.

        One action per turn, and the next turn re-observes before reasoning, so the
        model's verification step reads real post-action state rather than its own
        expectation. Nothing here summarises a result: the OS's own error code and
        output text go into the history verbatim.
        """
        history = []
        for turn in range(1, self.max_turns + 1):
            context = self.observe(context_tools)
            req = InferRequest(
                request_id="t%d" % turn,
                system_contract=self.contract.text,
                contract_version=self.contract.version,
                context=context,
                user_request=user_request,
                tools=tuple(self.tools),
                action_format=format_block(self.tools),
                history=tuple(history),
                deadline_s=self.deadline_s,
                max_output_tokens=self.max_tokens,
            )
            st = self.adapter.status()
            self.log("infer", turn=turn, adapter=self.adapter.name,
                     state=st.state.value, context_chars=len(context),
                     prompt_chars=len(req.prompt()), contract_version=req.contract_version)
            try:
                self.adapter.require_ready()
                result = self.adapter.infer(req)
                action = parse_action(result.text, self.tools)
            except AdapterError as exc:
                return self.report_adapter_error(exc)

            self.log("model_reply", turn=turn, chars=len(result.text),
                     tokens_out=result.tokens_out, truncated=result.truncated,
                     has_action=action is not None)
            if action is None:
                self.log("final_answer", turn=turn)
                return EXIT_OK

            if not self.confirm_action(action):
                history.append(dict(tool=action.tool.name, refused=True,
                                    reason="operator confirmation denied"))
                continue

            seq = self.next_seq()
            action_frame = encode(KIND_ACTION, seq, action.tool.opcode, action.args)
            if action.tool.requires_confirmation:
                self.send_approval(action, seq, action_frame)
            self.send(KIND_ACTION, seq, action.tool.opcode, action.args)
            try:
                action_deadline = self.deadline_s
                if action.tool.timeout_ms:
                    action_deadline = min(action_deadline,
                                          action.tool.timeout_ms / 1000.0)
                f = self.recv(action_deadline)
            except TimeoutError as exc:
                self.log("no_result", tool=action.tool.name, reason=str(exc))
                return EXIT_PROTOCOL
            if f.kind == KIND_ERROR:
                self.log("action_refused", tool=action.tool.name,
                         code=f.arg(0, T_U64),
                         detail=(f.args[1][1] if len(f.args) > 1 else ""))
                history.append(dict(tool=action.tool.name, refused=True,
                                    reason=(f.args[1][1] if len(f.args) > 1 else "")))
                continue
            if f.kind != KIND_RESULT or f.seq != seq:
                self.log("unexpected_frame", expected_seq=seq, got=f.describe())
                return EXIT_PROTOCOL
            err = f.arg(0, T_U64)
            out = f.args[2][1] if len(f.args) > 2 else ""
            self.log("action_result", tool=action.tool.name, err=err,
                     obs_delta=f.arg(1, T_U64), out=out)
            history.append(dict(tool=action.tool.name,
                                args=[v for _, v in action.args],
                                err=err, out=out))
        self.log("turn_limit", turns=self.max_turns)
        return EXIT_OK

    def cancel(self):
        """End the session on the OS side deliberately, so the service stops serving
        because it was told to — not because it timed out waiting for a host that
        vanished."""
        try:
            self.send(KIND_CANCEL, self.next_seq(), 0)
        except OSError as exc:
            self.log("cancel_unsent", reason=str(exc))


def repo_root() -> str:
    return os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def connect(host: str, port: int, timeout: float, log) -> socket.socket:
    """QEMU listens on the COM2 chardev socket; this end connects, retrying while
    the VM boots. A failure to connect is reported as itself, never as a model
    failure."""
    end = time.monotonic() + timeout
    last = ""
    while time.monotonic() < end:
        try:
            s = socket.create_connection((host, port), timeout=2)
            log("connected", host=host, port=port)
            return s
        except OSError as exc:
            last = str(exc)
            time.sleep(0.2)
    raise ConnectionError("no SUTRA bridge on %s:%d after %.0fs (%s)"
                          % (host, port, timeout, last))


def main(argv=None) -> int:
    root = repo_root()
    ap = argparse.ArgumentParser(description="SUTRA AI host bridge (Phase 7)")
    ap.add_argument("--request", required=True,
                    help="the operator's words, verbatim, as data (the in-OS "
                         "console that will carry these belongs to Phase 8)")
    ap.add_argument("--config", default=os.path.join(root, "ai/config/sutra_ai.toml"))
    ap.add_argument("--contract",
                    default=os.path.join(root, "ai/prompt/PROMPT_CONTRACT.md"))
    ap.add_argument("--host", default=None)
    ap.add_argument("--port", type=int, default=None)
    ap.add_argument("--log", default=None, help="JSONL audit log")
    ap.add_argument("--approve-mutations", action="store_true",
                    help="explicitly approve mutations for a controlled harness; "
                         "without this flag, interactive operator approval is required")
    ap.add_argument("--connect-timeout", type=float, default=60.0)
    args = ap.parse_args(argv)

    events = []

    def early(ev, **kw):                     # before a Session (and its log) exists
        rec = dict(ev=ev, t=round(time.time(), 3), **kw)
        events.append(rec)
        print("[bridge] " + json.dumps(rec, sort_keys=True), flush=True)

    def flush_early(sess):
        if sess.log_file:
            for rec in events:
                sess.log_file.write(json.dumps(rec, sort_keys=True) + "\n")
            sess.log_file.flush()

    try:
        contract = load_contract(args.contract)
    except ContractError as exc:
        early("contract_rejected", reason=str(exc))
        if args.log:
            with open(args.log, "w", encoding="utf-8") as f:
                for rec in events:
                    f.write(json.dumps(rec, sort_keys=True) + "\n")
        return EXIT_CONTRACT
    early("contract_ok", file=contract.path, version=contract.version,
          sha256=contract.sha256, bytes=contract.size)

    cfg = load_config(args.config)
    adapter = select_adapter(cfg)
    if not isinstance(adapter, NullAdapter):
        try:
            adapter.load()
        except AdapterError as exc:
            early("adapter_load_failed", code=exc.code.name, detail=exc.detail)
    st = adapter.status()
    early("adapter", name=adapter.name, state=st.state.value, detail=st.detail,
          capabilities=sorted(c.value for c in adapter.capabilities()),
          config=args.config if os.path.exists(args.config) else "(absent)")

    host = args.host or str(cfg["bridge"].get("host", "127.0.0.1"))
    port = args.port or int(cfg["bridge"].get("port", 45571))
    ctx_tools = list(cfg["bridge"].get("context_tools", []))
    try:
        sock = connect(host, port, args.connect_timeout, early)
    except ConnectionError as exc:
        early("transport_failed", reason=str(exc))
        return EXIT_TRANSPORT

    sess = Session(sock, adapter, contract, log_path=args.log,
                   deadline_s=float(cfg["limits"].get("deadline_s", 30.0)),
                   max_tokens=int(cfg["limits"].get("max_output_tokens", 512)),
                   max_turns=int(cfg["limits"].get("max_turns", 4)),
                   approve_mutations=args.approve_mutations)
    flush_early(sess)
    status = EXIT_PROTOCOL
    try:
        sess.handshake()
        status = sess.run(args.request, ctx_tools)
    except (WireError, TimeoutError) as exc:
        sess.log("protocol_failed", reason=str(exc))
    except OSError as exc:
        sess.log("transport_failed", reason=str(exc))
        status = EXIT_TRANSPORT
    finally:
        sess.cancel()
        sess.log("done", status=status)
        sess.close()
        sock.close()
    return status


if __name__ == "__main__":
    sys.exit(main())
