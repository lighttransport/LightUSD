#!/usr/bin/env bash
# lusdview --subd-direct (Vulkan): a layer reload that moves a point of a
# Catmull-Clark mesh must rebuild its slot -- patches, the raster grid and its
# control cage -- rather than write the cage's vertices into the grid in place.
set -euo pipefail

SKIP=77
LUSDVIEW="${LUSDVIEW:-build_ninja/lusdview}"
command -v node >/dev/null 2>&1 || { echo "SKIP: node unavailable"; exit "$SKIP"; }
[ -x "$LUSDVIEW" ] || { echo "SKIP: lusdview unavailable"; exit "$SKIP"; }

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
echo '{}' >"$TMP/config.json"
cat >"$TMP/root.usda" <<'USDA'
#usda 1.0
(
    subLayers = [@./geometry.usda@]
)
USDA
cube() {  # $1: x of the +x/+y/+z corner
  cat <<USDA
#usda 1.0
def Xform "World" {
    def Mesh "Cube" {
        uniform token subdivisionScheme = "catmullClark"
        point3f[] points = [(-1, -1, -1), (1, -1, -1), (1, 1, -1), (-1, 1, -1),
                            (-1, -1, 1), (1, -1, 1), ($1, 1, 1), (-1, 1, 1)]
        int[] faceVertexCounts = [4, 4, 4, 4, 4, 4]
        int[] faceVertexIndices = [0, 3, 2, 1, 4, 5, 6, 7, 0, 1, 5, 4,
                                   1, 2, 6, 5, 2, 3, 7, 6, 3, 0, 4, 7]
    }
}
USDA
}
cube 1 >"$TMP/geometry.usda"
cube 2 >"$TMP/geometry-moved.usda"
cube 1 >"$TMP/geometry-orig.usda"

if ! "$LUSDVIEW" --config "$TMP/config.json" --headless --backend vk --core --rt \
     --subd-direct --frames 1 "$TMP/root.usda" >"$TMP/probe.log" 2>&1; then
  echo "SKIP: headless Vulkan is unavailable"
  exit "$SKIP"
fi
grep -q "raster grid" "$TMP/probe.log" || {
  echo "SKIP: no --subd-direct raster grid (no ray-query device?)"; exit "$SKIP"; }

node - "$LUSDVIEW" "$TMP/config.json" "$TMP/root.usda" "$TMP/geometry.usda" \
       "$TMP/geometry-moved.usda" "$TMP/geometry-orig.usda" <<'NODE'
const fs = require('fs');
const {spawn} = require('child_process');
const child = spawn(process.argv[2], [
  '--config', process.argv[3], '--headless', '--backend', 'vk', '--core', '--rt',
  '--subd-direct', '--frames', '100000', '--mcp-stdio', process.argv[4]
], {stdio: ['pipe', 'pipe', 'pipe']});
let stdout = '', stderr = '', id = 1;
const pending = new Map();
child.stderr.on('data', data => { stderr += data.toString(); });
child.stdout.on('data', data => {
  stdout += data.toString();
  for (;;) {
    const newline = stdout.indexOf('\n');
    if (newline < 0) break;
    const line = stdout.slice(0, newline); stdout = stdout.slice(newline + 1);
    let response;
    try { response = JSON.parse(line); } catch (_) { continue; }
    const waiter = pending.get(response.id);
    if (!waiter) continue;
    pending.delete(response.id); clearTimeout(waiter.timer);
    response.error ? waiter.reject(new Error(JSON.stringify(response.error)))
                   : waiter.resolve(response.result.structuredContent);
  }
});
function call(name, args = {}) {
  const callId = id++;
  return new Promise((resolve, reject) => {
    const timer = setTimeout(() => reject(new Error(`${name} timed out\n${stderr}`)), 30000);
    pending.set(callId, {resolve, reject, timer});
    child.stdin.write(JSON.stringify({jsonrpc:'2.0', id:callId,
      method:'tools/call', params:{name, arguments:args}}) + '\n');
  });
}
function stop() { if (child.exitCode === null) child.kill('SIGTERM'); }
const count = (s, needle) => s.split(needle).length - 1;
(async () => {
  const initial = await call('get_scene_info');
  if (!initial.loaded || initial.mesh_count !== 1)
    throw new Error(`unexpected initial scene: ${JSON.stringify(initial)}\n${stderr}`);
  const dependency = initial.layer_dependencies.find(
    path => path.endsWith('/geometry.usda') || path.endsWith('\\geometry.usda'));
  if (!dependency) throw new Error(`geometry dependency not reported: ${JSON.stringify(initial)}`);
  let revision = initial.stage_revision;
  for (let round = 1; round <= 2; ++round) {
    // Alternate the moved corner so each reload changes the points.
    fs.copyFileSync(round % 2 ? process.argv[6] : process.argv[7], process.argv[5]);
    const reload = await call('reload_layer', {path: dependency});
    if (!reload.started) throw new Error(`reload ${round} did not start: ${JSON.stringify(reload)}`);
    let info;
    for (let attempt = 0; attempt < 400; ++attempt) {
      await new Promise(resolve => setTimeout(resolve, 25));
      info = await call('get_scene_info');
      if (!info.loading && info.stage_revision > revision) break;
    }
    if (info.stage_revision <= revision)
      throw new Error(`reload ${round} was not published: ${JSON.stringify(info)}\n${stderr}`);
    revision = info.stage_revision;
    // Let a few frames trace the rebuilt slot.
    await new Promise(resolve => setTimeout(resolve, 300));
    await call('get_scene_info');
  }
  const replaced = 'retained 0/1 mesh GPU slots; replaced 1 meshes, updated 0 vertex buffers';
  if (count(stderr, replaced) !== 2)
    throw new Error(`point edits did not replace the subd slot\n${stderr}`);
  if (count(stderr, 'raster grid') !== 3)
    throw new Error(`raster grid was not rebuilt on each reload\n${stderr}`);
  // The replaced slot frees its old cage: the staged grid's cage plus the
  // resident one are the only cages ever alive.
  const cages = [...stderr.matchAll(/raster grid \d+ triangles .*?, (\d+) live cages/g)].map(m => +m[1]);
  if (cages.length !== 3 || cages.some(n => n > 2))
    throw new Error(`control cages leak across reloads: ${JSON.stringify(cages)}\n${stderr}`);
  if (/validation|VUID|device lost|rejected unsafe/i.test(stderr))
    throw new Error(`Vulkan errors after reload\n${stderr}`);
  console.log('PASS: --subd-direct point edits rebuild the subd slot (patches, raster grid, cage) without leaking cages');
  stop();
})().catch(error => { console.error(error.message); stop(); process.exitCode = 1; });
NODE
