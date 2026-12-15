#!/usr/bin/env python3
"""Generate a clean 114x114 BB10 Passport PNG icon without external deps."""
import os
import struct
import zlib
from pathlib import Path

W, H = 114, 114
out = Path(__file__).resolve().parent.parent / "assets" / "icon.png"
out.parent.mkdir(parents=True, exist_ok=True)

rows = []
for y in range(H):
    row = bytearray([0])  # filter type 0
    for x in range(W):
        # Rounded black square with BB10 Sky Blue border + crisp '7' glyph
        r, g, b, a = 12, 12, 12, 255
        if x < 4 or x >= W - 4 or y < 4 or y >= H - 4:
            r, g, b = 0, 146, 204  # #0092CC
        # Draw stylized '7'
        if 26 <= y <= 38 and 30 <= x <= 84:
            r, g, b = 0, 168, 223
        elif 38 < y <= 88:
            cx = 84 - (y - 38) * 0.72
            if abs(x - cx) <= 7.0:
                r, g, b = 240, 240, 240
        row.extend([r, g, b, a])
    rows.append(bytes(row))

raw = b"".join(rows)

def chunk(tag: bytes, data: bytes) -> bytes:
    crc = zlib.crc32(tag + data) & 0xFFFFFFFF
    return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", crc)

ihdr = struct.pack(">IIBBBBB", W, H, 8, 6, 0, 0, 0)
png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b"")
out.write_bytes(png)
print(f"Generated {out} ({len(png)} bytes)")
