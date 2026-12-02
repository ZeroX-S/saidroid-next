#!/usr/bin/env python3
"""Rasterize the component's strictly mirror-symmetric twin-sail Material 3 mark.
The geometry and colours match package-component.py's SailDroid SVG (viewBox 0..128).
"""
import struct, zlib, sys
from pathlib import Path

size = 256
samples = 4
scale = 128.0 / size
rows = []

for y in range(size):
    row = bytearray()
    for x in range(size):
        values = [0, 0, 0, 0]
        for sy in range(samples):
            py = (y + (sy + 0.5) / samples) * scale
            for sx in range(samples):
                px = (x + (sx + 0.5) / samples) * scale
                # 1. Rounded-square base (0..128, rx=28) in Google Material Blue (#0B57D0)
                dx = max(28.0 - px, px - 100.0, 0.0)
                dy = max(28.0 - py, py - 100.0, 0.0)
                if dx * dx + dy * dy <= 28.0 * 28.0:
                    colour = (11, 87, 208, 255)
                else:
                    colour = (0, 0, 0, 0)
                # 2. Strictly mirror-symmetric twin sails across x = 64:
                #    Left:  (26, 82) -> (60, 24) -> (60, 82)
                #    Right: (102, 82) -> (68, 24) -> (68, 82)
                if 24.0 <= py <= 82.0:
                    adx = abs(px - 64.0)
                    max_adx = 4.0 + (py - 24.0) * (34.0 / 58.0)
                    if 4.0 <= adx <= max_adx:
                        colour = (255, 255, 255, 255)
                # 3. Centered rounded hull bar (x=26..102, y=92..102, rx=5) in #7FCFFF
                bx = max(31.0 - px, px - 97.0, 0.0)
                by = py - 97.0
                if bx * bx + by * by <= 25.0:
                    colour = (127, 207, 255, 255)
                for i, v in enumerate(colour):
                    values[i] += v
        row.extend(round(v / (samples * samples)) for v in values)
    # Enforce exact pixel-for-pixel horizontal mirror symmetry
    for x in range(size // 2):
        l = x * 4
        r = (size - 1 - x) * 4
        assert row[l:l + 4] == row[r:r + 4], f"Asymmetry at ({x}, {y})"
    rows.append(b'\0' + bytes(row))


def chunk(name, data):
    return struct.pack('!I', len(data)) + name + data + struct.pack('!I', zlib.crc32(name + data) & 0xffffffff)


Path(sys.argv[1]).write_bytes(
    b'\x89PNG\r\n\x1a\n'
    + chunk(b'IHDR', struct.pack('!IIBBBBB', size, size, 8, 6, 0, 0, 0))
    + chunk(b'IDAT', zlib.compress(b''.join(rows), 9))
    + chunk(b'IEND', b'')
)
