#!/usr/bin/env bash
# Regression test: a textured DomeLight must light a surface through the
# shared Vulkan raster backend. lusdrender uploaded the dome texture but left
# DrawLightCPU::ibl empty, so the shader skipped IBL entirely and ignored the
# environment. This renders a gray card with an 8-bit latlong dome and without
# it; the dome image must be markedly brighter.
set -uo pipefail
SKIP=77

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
LUSDRENDER="${1:-${LUSDRENDER:-$REPO_ROOT/build/tools/lusdrender/lusdrender}}"

if [ ! -x "$LUSDRENDER" ]; then
  echo "SKIP: lusdrender binary not found at $LUSDRENDER"; exit $SKIP
fi

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
fail() { echo "FAIL: $1"; exit 1; }

python3 - "$TMP/env.png" <<'PY'
import struct, zlib
w, h = 64, 32
raw = bytearray()
for y in range(h):
    raw.append(0)
    for x in range(w):
        # Sky/ground latlong with a bright sun band; 8-bit sRGB source.
        sky = y < h // 2
        sun = 255 if (x // 4 + y // 4) % 13 == 0 else 0
        raw.extend((sun if sky else 40, 180 if sky else 35,
                    220 if sky else 30))
def chunk(tag, data):
    return (struct.pack(">I", len(data)) + tag + data +
            struct.pack(">I", zlib.crc32(tag + data) & 0xffffffff))
png = (b"\x89PNG\r\n\x1a\n" +
       chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) +
       chunk(b"IDAT", zlib.compress(bytes(raw))) + chunk(b"IEND", b""))
open(__import__("sys").argv[1], "wb").write(png)
PY

cat > "$TMP/scene.usda" <<USDA
#usda 1.0
(
    defaultPrim = "World"
    upAxis = "Y"
)
def Xform "World"
{
    def Camera "Cam"
    {
        float focalLength = 50
        double3 xformOp:translate = (0, 0, 4)
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }
    def Mesh "Card"
    {
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(-1, -1, 0), (1, -1, 0), (1, 1, 0), (-1, 1, 0)]
        color3f[] primvars:displayColor = [(0.8, 0.8, 0.8)] (interpolation = "constant")
    }
    def DomeLight "Dome"
    {
        asset inputs:texture:file = @$TMP/env.png@
        token inputs:texture:format = "latlong"
        float inputs:intensity = 1
    }
}
USDA
sed '/def DomeLight/,/^    }/d' "$TMP/scene.usda" > "$TMP/nolight.usda"

R() {
  "$LUSDRENDER" "$1" "$2" -vkRaster -camera Cam -ambient 0 -w 64 -height 64 \
      > "$TMP/log" 2>&1 || fail "render failed for $1: $(cat "$TMP/log")"
  if grep -Eqi 'Vulkan.*(unavailable|failed)|no Vulkan' "$TMP/log"; then
    echo "SKIP: Vulkan unavailable"; exit $SKIP
  fi
}
R "$TMP/scene.usda" "$TMP/dome.png"
R "$TMP/nolight.usda" "$TMP/nolight.png"

python3 - "$TMP/dome.png" "$TMP/nolight.png" <<'PY' || exit $?
import struct, sys, zlib
def mean_sum(path):
    d = open(path, "rb").read(); pos = 8; w = h = None; idat = b""; color = None
    while pos + 8 <= len(d):
        ln = struct.unpack(">I", d[pos:pos+4])[0]; t = d[pos+4:pos+8]
        b = d[pos+8:pos+8+ln]
        if t == b"IHDR": w, h, _, color = struct.unpack(">IIBB", b[:10])
        elif t == b"IDAT": idat += b
        elif t == b"IEND": break
        pos += 12 + ln
    nch = 3 if color == 2 else 4
    raw = zlib.decompress(idat); stride = w * nch; prev = bytearray(stride); p = 0; s = n = 0
    for _ in range(h):
        f = raw[p]; p += 1; line = bytearray(raw[p:p+stride]); p += stride
        for i in range(stride):
            a = line[i-nch] if i >= nch else 0; bb = prev[i]
            if f == 1: line[i] = (line[i] + a) & 0xff
            elif f == 2: line[i] = (line[i] + bb) & 0xff
            elif f == 3: line[i] = (line[i] + ((a + bb) >> 1)) & 0xff
            elif f == 4:
                c = prev[i-nch] if i >= nch else 0
                pp = a + bb - c; pa, pb, pc = abs(pp-a), abs(pp-bb), abs(pp-c)
                line[i] = (line[i] + (a if (pa <= pb and pa <= pc) else
                                      (bb if pb <= pc else c))) & 0xff
        prev = line
        for i in range(0, stride, nch): s += line[i] + line[i+1] + line[i+2]; n += 1
    return s / max(n, 1)
dome = mean_sum(sys.argv[1]); nolight = mean_sum(sys.argv[2])
print(f"mean brightness: dome={dome:.1f} nolight={nolight:.1f}")
# The no-dome scene now gets the studio key-light fallback, while a scene with a
# baked IBL deliberately suppresses it (the dome alone must light the surface).
# The dome still has to be measurably brighter than that fallback; if the dome
# texture were ignored the fallback would make both images identical.
if dome < nolight + 5.0 or dome < nolight * 1.05:
    raise SystemExit("FAIL: textured DomeLight did not light the raster scene")
print("PASS: textured DomeLight lights the Vulkan raster scene")
PY
