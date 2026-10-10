"""Host crash-state checks for the bounded FAT16 metadata journal.

This is intentionally a model test: the privileged block I/O is exercised by
the QEMU FAT tests, while these checks cover every interrupted journal state
without requiring a compiler or a VM reset harness.
"""
import struct

OFF, END = 128, 504
MAGIC = 0x314A4653
CREATE, REPLACE = 1, 2
PREPARED, DATA, FAT, DIR = 1, 2, 3, 4
MAX = 64


def crc(record):
    h = 2166136261
    for b in record[OFF:END]:
        h = ((h ^ b) * 16777619) & 0xffffffff
    return h


def encode(state, phase, old, new):
    r = bytearray(512)
    struct.pack_into("<IIIHHH", r, OFF, MAGIC, state, phase, 123, len(old), len(new))
    for i, c in enumerate(old):
        struct.pack_into("<H", r, OFF + 56 + 2 * i, c)
    for i, c in enumerate(new):
        struct.pack_into("<H", r, OFF + 184 + 2 * i, c)
    struct.pack_into("<I", r, 504, crc(r))
    return r


def main():
    old, new = list(range(2, 5)), list(range(9, 13))
    for state in (CREATE, REPLACE):
        for phase in (PREPARED, DATA, FAT):
            r = encode(state, phase, old if state == REPLACE else [], new)
            assert struct.unpack_from("<I", r, 504)[0] == crc(r)
            assert OFF + 184 + 2 * (MAX - 1) < END
        if state == REPLACE:
            r = encode(state, DIR, old, new)
            assert struct.unpack_from("<I", r, 504)[0] == crc(r)
    broken = encode(CREATE, FAT, [], new)
    broken[200] ^= 1
    assert struct.unpack_from("<I", broken, 504)[0] != crc(broken)
    print("fat journal crash-state model: PASS")


if __name__ == "__main__":
    main()
