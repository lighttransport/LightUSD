// SPDX-License-Identifier: Apache-2.0
// Shared load timing and low-overhead CPU submission diagnostics.
const seconds = value => Number.isFinite(value) ? `${(value / 1000).toFixed(2)} s` : '—';

export function formatLoadTimings(timings = {}) {
  const entries = [['Download', 'download'], ['Compose', 'composition'], ['Convert', 'conversion'],
    ['Build', 'build'], ['Interactive', 'total'], ['Textures', 'textures']];
  return entries.filter(([, key]) => Number.isFinite(timings[key]))
    .map(([label, key]) => `${label} ${seconds(timings[key])}`).join(' · ');
}

export function formatConversionTimings(timings) {
  if (!timings) return '';
  return [['root read', 'rootReadMs'], ['native', 'nativeBeginMs'], ['scene records', 'entityCopyMs'], ['meshes', 'meshCopyMs'], ['animation', 'animationCopyMs']]
    .filter(([, key]) => Number.isFinite(timings[key]))
    .map(([label, key]) => `${label} ${seconds(timings[key])}`).join(' · ');
}

export function createFrameDiagnostics() {
  let count = 0, frameMs = 0, mixerMs = 0, renderMs = 0, lastDisplay = 0, lastFrame = 0, intervals = 0, intervalMs = 0;
  return {
    reset() { count = frameMs = mixerMs = renderMs = lastDisplay = lastFrame = intervals = intervalMs = 0; },
    sample({frame, mixer, render, now, renderer, clip, tracks, multiDraw, wasmBytes, jsBytes}) {
      if (lastFrame && now - lastFrame < 1000) { intervalMs += now - lastFrame; intervals++; }
      lastFrame = now;
      count++; frameMs += frame; mixerMs += mixer; renderMs += render;
      if (now - lastDisplay < 500) return null;
      const stats = renderer.info.render;
      const fps = intervalMs ? `${(1000 * intervals / intervalMs).toFixed(1)} FPS · ` : '';
      const memory = renderer.info.memory;
      const heaps = `${Number.isFinite(wasmBytes) ? ` · main WASM capacity ${(wasmBytes / 1048576).toFixed(0)} MiB` : ''}${Number.isFinite(jsBytes) ? ` · JS heap ${(jsBytes / 1048576).toFixed(0)} MiB` : ''}`;
      const result = `${fps}CPU/frame ${(frameMs / count).toFixed(1)} ms · mixer ${(mixerMs / count).toFixed(1)} ms · render submission ${(renderMs / count).toFixed(1)} ms · draws ${stats.calls} · triangles ${stats.triangles} · GPU objects ${memory.geometries} geometries, ${memory.textures} textures${heaps} · clip ${clip || '—'} (${tracks} tracks) · multi-draw ${multiDraw ? 'available' : 'unavailable'}`;
      count = frameMs = mixerMs = renderMs = intervals = intervalMs = 0; lastDisplay = now;
      return result;
    },
  };
}
