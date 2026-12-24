"""8-bit PNG reader (no palettes, no interlace) for bench.py."""
import struct
import zlib

import numpy as np


def read(path):
    b = open(path, "rb").read()
    assert b[:8] == b"\x89PNG\r\n\x1a\n", path
    i, z = 8, b""
    while i < len(b):
        n, tag = struct.unpack(">I4s", b[i:i + 8])
        body = b[i + 8:i + 8 + n]
        if tag == b"IHDR":
            w, h, depth, kind, _, _, lace = struct.unpack(">IIBBBBB", body)
            assert depth == 8 and kind in (2, 6) and lace == 0, path
        elif tag == b"IDAT":
            z += body
        i += 12 + n
    c = 4 if kind == 6 else 3
    raw = np.frombuffer(zlib.decompress(z), np.uint8).reshape(h, 1 + w * c)
    out = np.zeros((h, w * c), np.uint8)
    prev = np.zeros(w * c, np.uint8)
    for y in range(h):
        f, x = raw[y, 0], raw[y, 1:].copy()
        if f == 2:
            x += prev
        elif f == 1:
            x = np.cumsum(x.reshape(w, c), axis=0, dtype=np.uint8).reshape(-1)
        elif f:
            up = prev.astype(int).tolist()
            r = x.astype(int).tolist()
            for k in range(w * c):
                a = r[k - c] if k >= c else 0
                if f == 3:
                    p = (a + up[k]) // 2
                else:
                    q = up[k - c] if k >= c else 0
                    pa, pb, pc = abs(up[k] - q), abs(a - q), abs(a + up[k] - 2 * q)
                    p = a if pa <= pb and pa <= pc else up[k] if pb <= pc else q
                r[k] = (r[k] + p) & 255
            x = np.array(r, np.uint8)
        out[y] = prev = x
    return out.reshape(h, w, c)
