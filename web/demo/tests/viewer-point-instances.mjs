import assert from 'node:assert/strict';
import * as THREE from 'three';
import {batchViewerPointInstances} from '../src/viewer-point-instances.js';
const root = new THREE.Group(), parent = new THREE.Group();
parent.userData.usdPointInstancer = {primPath:'/World/Instances'}; root.add(parent);
const geometry = new THREE.BoxGeometry(), opaque = new THREE.MeshStandardMaterial(), transparent = new THREE.MeshStandardMaterial({transparent:true});
function add(index, material = opaque, scale = 1) {
  const mesh = new THREE.Mesh(geometry, material); mesh.name = `piece-${index}`;
  mesh.position.x = index; mesh.scale.x = scale;
  mesh.userData.usdPointInstance = {instanceIndex:index, meshPath:'/World/Prototype'};
  mesh.updateMatrix(); mesh.matrixAutoUpdate = false;
  parent.add(mesh); return mesh;
}
add(0); add(1); const mirrored = add(2, opaque, -1); const glass = add(3, transparent); add(4, transparent);
const animated = add(5); animated.matrixAutoUpdate = true;
const parentMesh = add(6); const child = new THREE.Group(); parentMesh.add(child);
const result = batchViewerPointInstances(root);
assert.deepEqual(result, {batched:2, draws:1});
const batch = parent.children.find(object => object.isInstancedMesh);
assert.equal(batch.count, 2);
assert.deepEqual(batch.userData.usdPointInstances.map(item => item.instanceIndex), [0,1]);
const matrix = new THREE.Matrix4(); batch.getMatrixAt(1, matrix);
assert.equal(matrix.elements[12], 1, 'instance local transform must survive batching');
assert.ok(parent.children.includes(mirrored), 'negative scale must remain separate');
assert.ok(parent.children.includes(glass), 'transparent instances must remain separate');
assert.ok(parent.children.includes(animated), 'animated instances must remain separate');
assert.equal(child.parent, parentMesh, 'instance children must stay attached');
assert.ok(parent.children.includes(parentMesh), 'instances with children must remain in the scene');
assert.ok(batch.boundingSphere, 'batch must have bounds for frustum culling');
root.updateMatrixWorld(true);
const hits = new THREE.Raycaster(new THREE.Vector3(1,0,5), new THREE.Vector3(0,0,-1)).intersectObject(batch);
assert.equal(hits[0]?.instanceId, 1, 'raycast must preserve the instance index');
assert.equal(batch.userData.usdPointInstances[hits[0].instanceId].instanceIndex, 1);
const customGroup = new THREE.Group(); customGroup.userData.usdPointInstancer = {}; root.add(customGroup);
const customMaterial = new THREE.ShaderMaterial();
for (let i=0;i<2;i++) { const mesh = new THREE.Mesh(geometry, customMaterial); mesh.userData.usdPointInstance = {instanceIndex:i}; customGroup.add(mesh); }
assert.equal(batchViewerPointInstances(customGroup).batched, 0, 'custom shader draws must remain separate');
console.log('PASS: opaque point draws batch without changing instance transforms or unsafe draws');
