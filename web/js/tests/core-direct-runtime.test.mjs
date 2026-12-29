// SPDX-License-Identifier: Apache-2.0
import assert from 'node:assert/strict';

const suffix = process.env.LIGHTUSD_WASM64 === '1' ? '_64' : '';
const load = async name => {
  const factory = (await import(`../src/lightusd/${name}${suffix}.js`)).default;
  return factory({
    leanCore: name === 'lightusd',
    locateFeature(file) { assert.fail('unexpected feature fetch ' + file); }
  });
};
const core = await load('lightusd');
assert.equal(core.RenderStream, undefined);
const render = await load('lightusd_tydra');
assert.deepEqual(core.featureInfo, render.featureInfo);
assert.notEqual(core.HEAPU8.buffer, render.HEAPU8.buffer);
const bytes = new TextEncoder().encode('#usda 1.0\ndef Xform "World" {}\n');
for (const runtime of [core, render]) {
  const doc = new runtime.LayerDocument();
  try {
    assert.equal(doc.load(bytes).success, true);
  } finally {
    doc.delete();
  }
}
assert.equal(render.convertToRenderScene(bytes).ok, true);
const stream = new render.RenderStream();
stream.delete();

// The Three.js loader must not initialize the compatibility core as well.
const {LightUSDLoader} = await import('../src/lightusd/LightUSDLoader.js');
const requests = [];
const loader = new LightUSDLoader();
await loader.init({
  useMemory64: suffix !== '',
  locateFeature(file) {
    requests.push(file);
    return new URL('../src/lightusd/' + file, import.meta.url).href;
  }
});
assert.deepEqual(requests, [`lightusd_tydra${suffix}.js`, `lightusd_tydra${suffix}.wasm`]);
assert.equal(loader.native_.convertToRenderScene(bytes).ok, true);

// Exercise the C11 summary table independently of the JS RenderStream class.
const handles = Array.from({length: 40}, () => render._lu_tydra_stream_create() >>> 0);
assert.equal(new Set(handles).size, handles.length);
assert.ok(!handles.includes(0));
const stale = handles.pop();
render._lu_tydra_stream_destroy(stale);
let current;
for (let i = 0; i < 4096; ++i) {
  current = render._lu_tydra_stream_create() >>> 0;
  assert.ok(current && current !== stale);
  render._lu_tydra_stream_destroy(stale);
  if (i < 4095) render._lu_tydra_stream_destroy(current);
}
const input = render._lu_feature_alloc(bytes.length);
try {
  render.HEAPU8.set(bytes, Number(input));
  assert.equal(render._lu_tydra_stream_begin(stale, input, bytes.length, 64), -1);
  assert.equal(render._lu_tydra_stream_begin(current, input, bytes.length, 64), 0);
  const result = render._lu_tydra_stream_summary(current);
  assert.ok(result);
  try {
    render._lu_tydra_stream_end(current);
    const first = Number(result);
    const last = render.HEAPU8.indexOf(0, first);
    assert.ok(last > first);
    assert.equal(JSON.parse(new TextDecoder().decode(render.HEAPU8.slice(first, last))).ok, true);
  } finally {
    render._lu_feature_free(result);
  }
  assert.equal(Number(render._lu_tydra_stream_summary(stale)), 0);
} finally {
  render._lu_feature_free(input);
  for (const handle of [...handles, current]) render._lu_tydra_stream_destroy(handle);
}
