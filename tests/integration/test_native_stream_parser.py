#!/usr/bin/env python3
"""Regression test for fragmented serial frames in the model acceptance harness."""

import os
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from production_inference_acceptance_test import (  # noqa: E402
    AI_NATIVE_DONE,
    AI_NATIVE_TOKEN,
    AIF_MAGIC,
    NativeSocket,
    SUTN_MAGIC,
    native_packet,
    transport_frame,
)


def native_response(kind, token_id, emitted, detail):
    encoded_detail = detail.encode("ascii")
    payload = (bytes((0, 0)) + token_id.to_bytes(4, "little") +
               emitted.to_bytes(4, "little") +
               len(encoded_detail).to_bytes(2, "little") + encoded_detail)
    header = (SUTN_MAGIC + bytes((1, kind)) +
              (1).to_bytes(4, "little") + len(payload).to_bytes(2, "little") +
              b"\0\0\0\0")
    return header + payload


class FragmentSocket:
    def __init__(self, chunks):
        self.chunks = list(chunks)

    def settimeout(self, _timeout):
        pass

    def recv(self, _size):
        return self.chunks.pop(0) if self.chunks else b""


class NativeStreamParserTest(unittest.TestCase):
    def test_native_packet_encodes_requested_input_token(self):
        packet = native_packet(7, token_id=151644)
        self.assertEqual(packet[:4], SUTN_MAGIC)
        self.assertEqual(int.from_bytes(packet[-4:], "little"), 151644)

    def test_preserves_fragmented_magic_and_reads_token_before_done(self):
        startup = transport_frame(b"startup")
        token = native_response(AI_NATIVE_TOKEN, 26921, 1, "generated token")
        done = native_response(AI_NATIVE_DONE, 0, 1, "native generation complete")
        stream = startup + token + done
        chunks = []
        offset = 0
        for size in (2, 5, 16, 18, 2, 11, 16, 3, 9):
            chunks.append(stream[offset:offset + size])
            offset += size
        chunks.append(stream[offset:])
        native = NativeSocket(FragmentSocket(chunks))

        responses = []
        while not native.closed:
            responses.extend(native.read_responses())

        self.assertEqual([response["kind"] for response in responses],
                         [AI_NATIVE_TOKEN, AI_NATIVE_DONE])
        self.assertEqual(responses[0]["token_id"], 26921)
        self.assertEqual(responses[0]["emitted"], 1)
        self.assertEqual(responses[1]["emitted"], 1)


if __name__ == "__main__":
    unittest.main()
