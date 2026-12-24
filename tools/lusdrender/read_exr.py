"""A small OpenEXR reader for the checks that need scene-linear pixels."""
import struct
import zlib


def exr(path):  # an RGB(A) half or float scanline image, uncompressed or ZIP: rows of (r, g, b)
    d = open(path, "rb").read(); at = 8; head = {}
    while d[at]:
        e = d.index(0, at); name = d[at:e].decode(); t = d.index(0, e + 1); n, = struct.unpack_from("<i", d, t + 1)
        head[name] = d[t + 5:t + 5 + n]; at = t + 5 + n
    channels, q, c = [], 0, head["channels"]
    while c[q]:
        e = c.index(0, q); channels.append((c[q:e].decode(), struct.unpack_from("<i", c, e + 1)[0])); q = e + 17
    x0, y0, x1, y1 = struct.unpack("<4i", head["dataWindow"]); w, h = x1 - x0 + 1, y1 - y0 + 1
    comp = head["compression"][0]; lines = {0: 1, 2: 1, 3: 16}[comp]
    rows = [None] * h
    for o in struct.unpack_from("<%dQ" % ((h + lines - 1) // lines), d, at + 1):
        y, n = struct.unpack_from("<ii", d, o); raw = d[o + 8:o + 8 + n]; y -= y0
        k = min(lines, h - y); size = k * w * sum({1: 2, 2: 4}[t] for _, t in channels)
        if comp and n < size:
            b = bytearray(zlib.decompress(raw))
            for i in range(1, len(b)): b[i] = (b[i - 1] + b[i] - 128) & 255
            half = (len(b) + 1) // 2; raw = bytearray(len(b)); raw[0::2] = b[:half]; raw[1::2] = b[half:]
        q = 0
        for j in range(k):
            line = {}
            for name, t in channels:
                line[name] = struct.unpack_from("<%d%s" % (w, {1: "e", 2: "f"}[t]), raw, q); q += w * {1: 2, 2: 4}[t]
            rows[y + j] = list(zip(line["R"], line["G"], line["B"]))
    return rows
