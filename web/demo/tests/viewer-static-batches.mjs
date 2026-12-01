import assert from 'node:assert/strict';
import * as THREE from 'three';
import {batchViewerStaticMeshes} from '../src/viewer-static-batches.js';
import {computeViewerBounds} from '../src/viewer-bounds.js';
function geometry() {
  const g = new THREE.BufferGeometry();
  g.setAttribute('position', new THREE.Float32BufferAttribute([0,0,0, 1,0,0, 0,1,0], 3));
  g.setIndex([0,1,2]); g.computeVertexNormals(); return g;
}
const scene = new THREE.Scene();
const root = new THREE.Group(); scene.add(root); root.matrixAutoUpdate = false; root.updateMatrix();
const moving = new THREE.Group(); root.add(moving);
const material = new THREE.MeshStandardMaterial();
function add(name, x, mat = material, scale = 1) {
  const branch = new THREE.Group(); branch.position.x = x; branch.updateMatrix(); branch.matrixAutoUpdate = false; moving.add(branch);
  const mesh = new THREE.Mesh(geometry(), mat); mesh.name = name; mesh.scale.x = scale; mesh.updateMatrix(); mesh.matrixAutoUpdate = false; branch.add(mesh); return mesh;
}
const first = add('first', 0), second = add('second', 2), mirrored = add('mirror', 5, material, -1);
const transparent = add('transparent', 8, new THREE.MeshStandardMaterial({transparent:true}));
const parentMesh = add('parent-mesh', 10); const child = new THREE.Group(); parentMesh.add(child);
const shared = new THREE.Mesh(first.geometry, material); scene.add(shared);
let sharedDisposals = 0; first.geometry.addEventListener('dispose', () => sharedDisposals++);
root.updateMatrixWorld(true);
const expectedBounds = new THREE.Box3().setFromObject(root, true);
const result = batchViewerStaticMeshes(root);
const actualBounds = computeViewerBounds(root);
assert.ok(actualBounds.min.distanceTo(expectedBounds.min) < 1e-6 && actualBounds.max.distanceTo(expectedBounds.max) < 1e-6, 'precise bounds must include each batched transform');
assert.equal(result.batched, 2); assert.equal(result.draws, 1); assert.ok(result.extraBytes > 0);
const batch = moving.children.find(object => object.isBatchedMesh);
assert.ok(batch); assert.equal(batch.instanceCount, 2);
assert.equal(batch.getGeometryIdAt(0), batch.getGeometryIdAt(1), 'identical transforms can share packed geometry');
assert.deepEqual([...batch.userData.batchedInstances.values()].map(item => item.name), ['first','second']);
assert.equal(first.parent, null); assert.equal(second.parent, null);
assert.equal(sharedDisposals, 0, 'geometry used by another scene branch must remain available');
assert.ok(mirrored.parent, 'negative scales must remain separate');
assert.ok(transparent.parent, 'transparent meshes must remain separate');
assert.equal(child.parent, parentMesh, 'meshes with children must retain their subtree');
assert.ok(parentMesh.parent, 'meshes with children must remain in the scene');
root.updateMatrixWorld(true);
const local = new THREE.Matrix4(); batch.getMatrixAt(1, local);
assert.equal(local.elements[12], 2);
moving.position.x = 3; root.updateMatrixWorld();
const movedBounds = computeViewerBounds(root);
assert.ok(Math.abs(movedBounds.min.x - expectedBounds.min.x - 3) < 1e-6, 'bounds must follow the animated ancestor');
assert.equal(new THREE.Matrix4().multiplyMatrices(batch.matrixWorld, local).elements[12], 5, 'animated ancestor must still move the batch');
const hits = new THREE.Raycaster(new THREE.Vector3(5.2, 0.2, 3), new THREE.Vector3(0,0,-1)).intersectObject(batch);
assert.equal(batch.userData.batchedInstances.get(hits[0]?.batchId)?.name, 'second', 'raycast must retain instance identity');
const limited = new THREE.Group(); limited.matrixAutoUpdate = false; limited.updateMatrix();
for (let i=0;i<2;i++) { const mesh = new THREE.Mesh(geometry(), material); mesh.updateMatrix(); mesh.matrixAutoUpdate = false; limited.add(mesh); }
assert.equal(batchViewerStaticMeshes(limited, {maxExtraBytes:0}).batched, 0, 'memory budget must be enforced');
console.log('PASS: multi-draw batches preserve animated ancestors, identities and safety limits');
