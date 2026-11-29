// SPDX-License-Identifier: Apache-2.0
import assert from 'node:assert/strict';
import create from '../src/lightusd/lightusd.js';
const core = await create(), tydra = await core.loadFeature('tydra');
const stream = new core.RenderStream();
try {
  const result = stream.begin(new TextEncoder().encode(`#usda 1.0
def Xform "Root" {
 def Xform "Parent" {
  def Cube "Child" {}
 }
}`));
  assert.ok(result.success,result.error);
  const individual = Array.from({length:stream.nodeCount()},(_,i)=>stream.getNode(i));
  assert.deepEqual(stream.getAllNodes(),individual);
  const original = tydra._lightusd_wasm_render_remaining_memory_bytes;
  try {
    tydra._lightusd_wasm_render_remaining_memory_bytes = () => 0;
    assert.throws(()=>stream.getAllNodes(),/remaining memory limit/);
  } finally { tydra._lightusd_wasm_render_remaining_memory_bytes = original; }
  assert.ok(stream.getMeshCopy(0).points.length,'failed batch must release its internal read scope');
  assert.throws(() => stream.withMeshCopyScope(0, () => {
    assert.throws(() => stream.delete(), /active/);
    assert.throws(() => stream.end(), /active copy scope/);
    assert.throws(() => stream.reset(), /active copy scope/);
    assert.throws(() => stream.begin(new TextEncoder().encode('#usda 1.0\n')), /active copy scope/);
    assert.ok(stream.getMeshGeometryView(0).points.length);
    throw new Error('intentional');
  }), /intentional/);
  assert.ok(stream.getMeshCopy(0).points.length,'failed scoped copy must release its scope');
  assert.throws(() => stream.withMeshCopyScope(0, () => Promise.resolve()), /synchronous/);
  assert.ok(stream.getMeshCopy(0).points.length,'async callback rejection must release its scope');
  assert.deepEqual(stream.getAllNodes(),individual);
} finally { stream.delete(); }
const empty = new core.RenderStream();
try {
  const loaded = empty.begin(new TextEncoder().encode('#usda 1.0\ndef Xform "Only" {}\n'));
  assert.ok(loaded.success,loaded.error);
  assert.equal(empty.numMeshes(),0);
  assert.deepEqual(empty.getAllNodes(),Array.from({length:empty.nodeCount()},(_,i)=>empty.getNode(i)));
} finally { empty.delete(); }
console.log('PASS batched node copies preserve values, limits, and scope cleanup');
