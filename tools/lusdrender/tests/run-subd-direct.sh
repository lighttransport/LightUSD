#!/usr/bin/env bash
#
# -subd direct: Catmull-Clark meshes are ray traced as Bezier patches (tsd
# feature-adaptive patch table + lightrt lrt_subd Bezier clipping) instead of
# being tessellated. Renders a creased cube both ways from the same camera and
# requires the direct image to match a deep (level 5) tessellation, and the
# direct path to report its patch scene.
set -uo pipefail

SKIP=77
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
LUSDRENDER="${1:-${LUSDRENDER:-$REPO_ROOT/build/tools/lusdrender/lusdrender}}"

if [ ! -x "$LUSDRENDER" ]; then
  echo "SKIP: lusdrender binary not found at $LUSDRENDER"
  exit "$SKIP"
fi
if ! command -v python3 >/dev/null 2>&1; then
  echo "SKIP: python3 not found"
  exit "$SKIP"
fi

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

cat > "$TMP/cube.usda" <<'USDA'
#usda 1.0
def Mesh "Cube"
{
    int[] faceVertexCounts = [4, 4, 4, 4, 4, 4]
    int[] faceVertexIndices = [0, 1, 3, 2, 2, 3, 5, 4, 4, 5, 7, 6, 6, 7, 1, 0, 1, 7, 5, 3, 6, 0, 2, 4]
    point3f[] points = [(-0.5, -0.5, 0.5), (0.5, -0.5, 0.5), (-0.5, 0.5, 0.5), (0.5, 0.5, 0.5),
                        (-0.5, 0.5, -0.5), (0.5, 0.5, -0.5), (-0.5, -0.5, -0.5), (0.5, -0.5, -0.5)]
    int[] creaseIndices = [0, 1, 3, 2, 0]
    int[] creaseLengths = [5]
    float[] creaseSharpnesses = [2.5]
    int[] cornerIndices = [5]
    float[] cornerSharpnesses = [10]
    uniform token subdivisionScheme = "catmullClark"
}
USDA

CAM=(-w 96 -height 96 -lookAt 1.6,1.2,2.0 0,0,0 -fov 35)
direct_log="$("$LUSDRENDER" "$TMP/cube.usda" "$TMP/direct.png" "${CAM[@]}" -subd direct -stats 2>&1)"
rc=$?
echo "$direct_log"
if [ $rc -ne 0 ] || [ ! -s "$TMP/direct.png" ]; then
  echo "FAIL: -subd direct render failed"
  exit 1
fi
if ! echo "$direct_log" | grep -q "subd direct: [0-9]* Bezier patches"; then
  echo "FAIL: -subd direct did not build a patch scene"
  exit 1
fi
if ! "$LUSDRENDER" "$TMP/cube.usda" "$TMP/tess.png" "${CAM[@]}" -subdiv 5 >/dev/null 2>&1 ||
   [ ! -s "$TMP/tess.png" ]; then
  echo "FAIL: -subdiv 5 reference render failed"
  exit 1
fi

python3 - "$TMP/direct.png" "$TMP/tess.png" <<'PY'
import struct, sys, zlib
def load(path):
    d=open(path,'rb').read(); pos=8; w=h=color=None; idat=b''
    while pos+8 <= len(d):
        n=struct.unpack('>I',d[pos:pos+4])[0]; t=d[pos+4:pos+8]; b=d[pos+8:pos+8+n]
        if t==b'IHDR': w,h,_,color=struct.unpack('>IIBB',b[:10])
        elif t==b'IDAT': idat += b
        elif t==b'IEND': break
        pos += 12+n
    if w is None or color not in (2,6): sys.exit(2)
    nch=3 if color==2 else 4; raw=zlib.decompress(idat); stride=w*nch
    prev=bytearray(stride); pos=0; px=[]
    for _ in range(h):
        f=raw[pos]; pos+=1; line=bytearray(raw[pos:pos+stride]); pos+=stride
        for i in range(stride):
            a=line[i-nch] if i>=nch else 0; b=prev[i]
            if f==1: line[i]=(line[i]+a)&255
            elif f==2: line[i]=(line[i]+b)&255
            elif f==3: line[i]=(line[i]+((a+b)>>1))&255
            elif f==4:
                c=prev[i-nch] if i>=nch else 0; q=a+b-c
                pa,pb,pc=abs(q-a),abs(q-b),abs(q-c)
                line[i]=(line[i]+(a if pa<=pb and pa<=pc else b if pb<=pc else c))&255
        prev=line
        for i in range(0,stride,nch): px.append(tuple(line[i:i+3]))
    return w,h,px
w1,h1,a=load(sys.argv[1]); w2,h2,b=load(sys.argv[2])
if (w1,h1)!=(w2,h2): print("FAIL: size mismatch"); sys.exit(1)
bg=a[0]
cover=sum(1 for p in a if max(abs(p[k]-bg[k]) for k in range(3))>8)
diff=sum(1 for p,q in zip(a,b) if max(abs(p[k]-q[k]) for k in range(3))>16)
print(f"object pixels {cover}, pixels differing >16 from -subdiv 5: {diff}")
if cover < 0.15*w1*h1: print("FAIL: cube not visible"); sys.exit(1)
# silhouette / crease rows of a 96^2 render may differ by a pixel
if diff > 0.02*w1*h1: print("FAIL: direct and tessellated renders disagree"); sys.exit(1)
print("PASS: -subd direct matches -subdiv 5")
PY
[ $? -eq 0 ] || exit 1

# GPU patch tracing (-subd direct + -vk/-vkr/-hip/-cuda): primary rays traced
# on the GPU must give the CPU image exactly (same kernel, no FMA contraction).
# A backend that is not built or has no device is skipped.
for b in -vk -vkr -hip -cuda; do
  log="$("$LUSDRENDER" "$TMP/cube.usda" "$TMP/gpu$b.png" \
         "${CAM[@]}" -subd direct -stats $b 2>&1)"
  if ! echo "$log" | grep -q "primary pass"; then
    echo "skip $b: GPU patch tracing unavailable"
    continue
  fi
  if ! echo "$log" | grep -q "CPU fallback 0"; then
    echo "$log"; echo "FAIL: $b primary hits not used for every primary ray"; exit 1
  fi
  if ! cmp -s "$TMP/direct.png" "$TMP/gpu$b.png"; then
    echo "FAIL: $b image differs from the CPU -subd direct image"; exit 1
  fi
  echo "PASS: $b matches CPU -subd direct"
done
exit 0
