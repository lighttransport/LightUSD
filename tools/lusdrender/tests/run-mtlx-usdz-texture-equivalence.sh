#!/usr/bin/env bash
#
# lusdrender MaterialX texture resolver regression: a MaterialX ND_image file
# reference should resolve identically from a filesystem USDA and from the same
# texture embedded in a USDZ package.
set -uo pipefail

SKIP=77
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
LUSDRENDER="${1:-${LUSDRENDER:-$REPO_ROOT/build/tools/lusdrender/lusdrender}}"

if [ ! -x "$LUSDRENDER" ]; then
  echo "SKIP: lusdrender binary not found at $LUSDRENDER"
  exit "$SKIP"
fi

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
SCENE="$TMP/scene.usda"
TEX="$TMP/tex.png"
USDZ="$TMP/scene.usdz"
EXT_OUT="$TMP/external.png"
PKG_OUT="$TMP/embedded.png"
EXT_LOG="$TMP/external.log"
PKG_LOG="$TMP/embedded.log"

python3 - "$TEX" <<'PY' || exit 1
import struct
import sys
import zlib

path = sys.argv[1]
w = h = 4
raw = b"".join(bytes([0]) + bytes([220, 30, 40, 255]) * w for _ in range(h))

def chunk(typ, data):
    body = typ + data
    return struct.pack(">I", len(data)) + body + struct.pack(">I", zlib.crc32(body) & 0xffffffff)

png = bytearray(b"\x89PNG\r\n\x1a\n")
png.extend(chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)))
png.extend(chunk(b"IDAT", zlib.compress(raw)))
png.extend(chunk(b"IEND", b""))
open(path, "wb").write(png)
PY

cat > "$SCENE" <<'USDA'
#usda 1.0
( upAxis = "Y" )
def Xform "World" {
  def Mesh "M" (
    prepend apiSchemas = ["MaterialBindingAPI"]
  ) {
    point3f[] points = [(-1,-1,0),(1,-1,0),(1,1,0),(-1,1,0)]
    int[] faceVertexCounts = [4]
    int[] faceVertexIndices = [0,1,2,3]
    texCoord2f[] primvars:st = [(0,0),(1,0),(1,1),(0,1)] (
      interpolation = "vertex"
    )
    rel material:binding = </World/Mats/Mat>
  }
  def Scope "Mats" {
    def Material "Mat" {
      token outputs:surface.connect = </World/Mats/Mat/Preview.outputs:surface>
      def Shader "Preview" {
        uniform token info:id = "ND_UsdPreviewSurface_surfaceshader"
        color3f inputs:diffuseColor.connect = </World/Mats/Mat/NG.outputs:diff_out>
        token outputs:surface
      }
      def NodeGraph "NG" {
        color3f outputs:diff_out.connect = </World/Mats/Mat/NG/Image.outputs:out>
        def Shader "Image" {
          uniform token info:id = "ND_image_color3"
          asset inputs:file = @tex.png@
          color3f outputs:out
        }
      }
    }
  }
}
USDA

python3 - "$SCENE" "$TEX" "$USDZ" <<'PY' || exit 1
import sys
import zipfile

scene, tex, usdz = sys.argv[1:]
with zipfile.ZipFile(usdz, "w", compression=zipfile.ZIP_STORED) as z:
    z.write(scene, "scene.usda")
    z.write(tex, "tex.png")
PY

render() {
  local in="$1" out="$2" log="$3"
  "$LUSDRENDER" "$in" "$out" -rtPreview -w 64 -height 64 -autoframe \
    -viewDir 0,0,-1 -ambient 1 -noShadows -samples 1 \
    --materialResolver tydra -stats >"$log" 2>&1
  local rc=$?
  if [ "$rc" -ne 0 ]; then
    echo "FAIL: lusdrender failed for $in with $rc"
    cat "$log"
    exit 1
  fi
  if [ ! -s "$out" ]; then
    echo "FAIL: no output for $in"
    cat "$log"
    exit 1
  fi
  if ! grep -Eq '^triangles: 2$' "$log"; then
    echo "FAIL: expected two rendered triangles for $in"
    cat "$log"
    exit 1
  fi
  if grep -Eq 'load summary:.*missing_textures=[1-9]' "$log"; then
    echo "FAIL: MaterialX texture was reported missing for $in"
    cat "$log"
    exit 1
  fi
}

render "$SCENE" "$EXT_OUT" "$EXT_LOG"
render "$USDZ" "$PKG_OUT" "$PKG_LOG"

python3 - "$EXT_OUT" "$PKG_OUT" <<'PY' || exit 1
import struct
import sys
import zlib

def decode_png(path):
    data = open(path, "rb").read()
    if not data.startswith(b"\x89PNG\r\n\x1a\n"):
        raise SystemExit(f"{path}: not a PNG")
    pos = 8
    width = height = bit_depth = color_type = None
    idat = bytearray()
    while pos + 8 <= len(data):
        n = struct.unpack(">I", data[pos:pos + 4])[0]
        typ = data[pos + 4:pos + 8]
        payload = data[pos + 8:pos + 8 + n]
        pos += 12 + n
        if typ == b"IHDR":
            width, height, bit_depth, color_type = struct.unpack(">IIBB", payload[:10])
        elif typ == b"IDAT":
            idat.extend(payload)
        elif typ == b"IEND":
            break
    if bit_depth != 8 or color_type != 6:
        raise SystemExit(f"{path}: expected 8-bit RGBA PNG")
    raw = zlib.decompress(bytes(idat))
    stride = width * 4
    rows = []
    prev = bytearray(stride)
    p = 0
    for _ in range(height):
        filt = raw[p]
        p += 1
        row = bytearray(raw[p:p + stride])
        p += stride
        for i in range(stride):
            left = row[i - 4] if i >= 4 else 0
            up = prev[i]
            up_left = prev[i - 4] if i >= 4 else 0
            if filt == 1:
                row[i] = (row[i] + left) & 0xff
            elif filt == 2:
                row[i] = (row[i] + up) & 0xff
            elif filt == 3:
                row[i] = (row[i] + ((left + up) >> 1)) & 0xff
            elif filt == 4:
                pa = abs(up - up_left)
                pb = abs(left - up_left)
                pc = abs(left + up - 2 * up_left)
                pred = left if pa <= pb and pa <= pc else (up if pb <= pc else up_left)
                row[i] = (row[i] + pred) & 0xff
            elif filt != 0:
                raise SystemExit(f"{path}: unsupported PNG filter {filt}")
        rows.append(bytes(row))
        prev = row
    return width, height, b"".join(rows)

def rgba_at(decoded, x, y):
    width, _, pixels = decoded
    i = (y * width + x) * 4
    return pixels[i:i + 4]

def assert_textured(label, decoded):
    width, height, _ = decoded
    center = rgba_at(decoded, width // 2, height // 2)
    # MaterialX images without a colorspace are not sRGB-decoded (OpenUSD/Storm
    # behaviour), so check dominance rather than absolute channel levels.
    if not (center[0] > 170 and center[0] - max(center[1], center[2]) > 60):
        raise SystemExit(f"{label}: MaterialX image texture is not red-dominant: {tuple(center)}")

a = decode_png(sys.argv[1])
b = decode_png(sys.argv[2])
assert_textured(sys.argv[1], a)
assert_textured(sys.argv[2], b)
if a != b:
    if a[:2] != b[:2]:
        raise SystemExit(f"dimension mismatch: {a[:2]} vs {b[:2]}")
    diff = sum(1 for x, y in zip(a[2], b[2]) if x != y)
    raise SystemExit(f"pixel mismatch: {diff} byte(s) differ")
PY

echo "PASS: filesystem and USDZ-embedded MaterialX image textures render identically"
