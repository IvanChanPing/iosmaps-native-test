#!/usr/bin/env python3
"""Purpose: a small valid STYL contract fixture, freshly encoded from JOURNAL SLICE 2 FACTS.
Invocation: core-app.yml before style_check. Reuses core_host_check's MSB writer; adds STYL's LE chunk uint only.
Contract: five styles exercise a diamond inheritance, last conditional occurrence, zoom boundary, score tie and undefined
branch. This is test data, never an app asset. Verification: decoded independently with the existing facts decoder.
"""
import struct
import sys
import zlib
from pathlib import Path
from core_host_check import BitWriter


class Writer(BitWriter):
    def uint(self, value, width):
        for shift in range(0, width, 8):
            count = min(8, width - shift)
            self.put((value >> shift) & ((1 << count) - 1), count)

    def var(self, value):
        while value >= 128:
            self.uint((value & 127) | 128, 8)
            value >>= 7
        self.uint(value, 8)

    def align(self):
        self.put(0, -len(self.bits) % 8)

    def attr(self, key):
        self.put(int(key < 65536), 1)
        self.uint(key if key < 65536 else key - 65536, 1)


def fixture():
    h = Writer()
    h.var(1); h.put(0, 1); h.uint(0, 8); h.uint(2, 16)
    h.put(0, 5); h.uint(0, 5)  # 1-bit feature/client attribute IDs
    h.attr(1); h.put(2, 5)     # feature values: 3 bits
    h.attr(65536); h.put(0, 5)
    h.uint(3, 5); h.uint(5, 4)  # property index width 4; five 4-byte values
    for pid in (1, 2, 3, 6, 13):
        h.uint(pid, 4); h.uint(1, 2); h.var(4)
    sets = [
        {1: bytes([255, 17, 34, 51]), 2: bytes([255, 0, 0, 0]), 3: struct.pack('<f', 4),
         6: struct.pack('<f', 0), 13: struct.pack('<I', 1)},
        {1: bytes([128, 0, 0, 255])}, {1: bytes([255, 0, 255, 0])},
        {13: struct.pack('<I', 2)}, {1: bytes([255, 255, 0, 0])}, {},
    ]
    p = Writer(); p.put(2, 5); p.uint(len(sets), 3)
    for values in sets:
        p.uint(len(values), 4)
        for key, value in values.items():
            p.uint(key, 4)
            for byte in value: p.uint(byte, 8)
    # score, parents, own set, zooms, conditionals (key/value/set)
    styles = [(10, [], 0, [(112, 120, 2)], [(1, 1, 4)]),
              (20, [0], 1, [], []), (30, [0], 3, [], [(1, 1, 2)]),
              (40, [1, 2], 5, [], []), (40, [3], 5, [], [(65536, 0, 1)])]
    t = Writer()
    for width in (2, 2, 2, 2, 2, 3): t.put(width - 1, 5)
    t.uint(len(styles), 3)
    def zooms(items):
        t.uint(len(items), 2)
        for low, high, index in items: t.uint(low, 8); t.uint(high, 8); t.uint(index, 3)
    for score, parents, index, zs, cs in styles:
        t.var(score); t.uint(len(parents), 2)
        for parent in parents: t.uint(parent, 3)
        t.uint(index, 3); zooms(zs); t.uint(len(cs), 2)
        for key, value, si in cs:
            t.uint(1, 2); t.attr(key); t.uint(1, 2); t.uint(value, 3 if key == 1 else 1)
            t.uint(si, 3); zooms([])
    g = Writer()
    for width in (2, 2, 2, 3, 2, 8): g.put(width - 1, 5)
    chains = Writer(); chains.uint(3, 2)
    for key, value in [(1, 1), (65536, 0), (None, None)]:
        chains.uint(int(key is not None), 2)
        if key is not None:
            chains.attr(key); chains.uint(1, 2); chains.uint(value, 3 if key == 1 else 1)
    g.uint(len(chains.bytes()), 8); g.align()
    g.bits.extend(chains.bits); g.align()
    g.uint(5, 3); g.uint(1, 3)
    nodes = Writer(); nodes.uint(5, 3)
    nodes.put(0, 1); nodes.attr(1); nodes.put(1, 1); nodes.uint(2, 3); nodes.uint(3, 2)
    for value, child in [(1, 1), (2, 3), (3, 4)]: nodes.uint(value, 3); nodes.uint(child, 3)
    for style, chain in [(3, 0), (4, 1), (1, 0), (2, 2)]:
        nodes.put(1, 1); nodes.uint(style, 3); nodes.uint(chain, 2)
    g.uint(len(nodes.bytes()), 8); g.bits.extend(nodes.bits); g.align()
    chapters = [(1, h.bytes()), (20, p.bytes()), (21, t.bytes()), (30, g.bytes())]
    table, body = bytearray(), bytearray()
    offset = 6 + 14 * len(chapters)
    for cid, raw in chapters:
        compressed = zlib.compress(raw)
        table.extend(struct.pack('<HIII', cid, offset + len(body), offset + len(body) + len(compressed), len(raw)))
        body.extend(compressed)
    return b'STYL' + struct.pack('<H', len(chapters)) + table + body


if __name__ == '__main__':
    Path(sys.argv[1]).write_bytes(fixture())
