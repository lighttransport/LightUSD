// SPDX-License-Identifier: Apache-2.0
import assert from 'node:assert/strict';
import { RenderSceneAdapter } from '../src/lightusd/LightUSDLoader.js';
import { buildThreeNode } from '../src/lightusd/RenderSceneUtils.js';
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
  const compact = stream.getAllNodes({compactMatrices:true});
  assert.equal(compact.length, individual.length);
  assert.equal(compact[0].localMatrix.buffer, compact[0].worldMatrix.buffer,
    'compact matrices share a single backing buffer');
  for (let i=0;i<compact.length;i++) {
    assert.ok(compact[i].localMatrix instanceof Float32Array);
    assert.ok(compact[i].worldMatrix instanceof Float32Array);
    assert.deepEqual(Array.from(compact[i].localMatrix), individual[i].localMatrix);
    assert.deepEqual(Array.from(compact[i].worldMatrix), individual[i].worldMatrix);
    if (individual[i].children.length === 0) {
      assert.ok(compact[i].children instanceof Uint32Array);
      assert.equal(compact[i].children.length, 0);
    }
  }
  assert.ok(stream.getNode(0,{compactMatrices:true}).localMatrix instanceof Float32Array);
  const localOnly = stream.getAllNodes({compactMatrices:true,omitWorldMatrix:true});
  assert.equal(localOnly[0].worldMatrix, null);
  assert.ok(localOnly[0].localMatrix instanceof Float32Array);
  assert.equal('index' in localOnly[0], false);
  assert.equal('prototypePath' in localOnly[0], false);
  assert.equal('parentId' in localOnly[0], true);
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
const staticSource = `#usda 1.0
def Xform "Root" {
 def Cube "Child" {}
}
`;
const staticAdapter = await RenderSceneAdapter.create(core,
  new TextEncoder().encode(staticSource), 'compact.usda', {
    batchNodes:true, compactNodeMatrices:true, omitNodeWorldMatrices:true
  });
try {
  assert.ok(staticAdapter.nodes[0].localMatrix instanceof Float32Array);
  assert.equal(staticAdapter.nodes[0].worldMatrix, null);
  assert.equal('index' in staticAdapter.nodes[0], false);
  assert.equal(staticAdapter.numRootNodes(), 1);
  const built = buildThreeNode(staticAdapter, {skipTextures:true});
  assert.ok(built.node.children.length > 0, 'typed local transforms build the hierarchy');
} finally { staticAdapter.delete(); }
console.log('PASS batched node copies preserve values, limits, and scope cleanup');
