#!/usr/bin/env python3
"""Convert the runtime's debug frame dumps (PPM) to PNG, optionally downscaled."""
import struct, sys, zlib
def load(p):
    d = open(p, "rb").read()
    parts = d.split(maxsplit=4)
    w, h = int(parts[1]), int(parts[2])
    return w, h, parts[4][:w * h * 3]
def save_png(p, w, h, rgb):
    raw = b"".join(b"\0" + rgb[y * w * 3:(y + 1) * w * 3] for y in range(h))
    def chunk(t, b): return struct.pack(">I", len(b)) + t + b + struct.pack(">I", zlib.crc32(t + b) & 0xFFFFFFFF)
    open(p, "wb").write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) +
                        chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b""))
src, dst = sys.argv[1], sys.argv[2]
scale = int(sys.argv[3]) if len(sys.argv) > 3 else 1
w, h, px = load(src)
if scale > 1:
    nw, nh = w // scale, h // scale
    out = bytearray(nw * nh * 3)
    for y in range(nh):
        for x in range(nw):
            o = ((y * scale) * w + x * scale) * 3
            out[(y * nw + x) * 3:(y * nw + x) * 3 + 3] = px[o:o + 3]
    w, h, px = nw, nh, bytes(out)
save_png(dst, w, h, px)
