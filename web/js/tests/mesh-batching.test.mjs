// SPDX-License-Identifier: Apache-2.0
// three.js-side post-processing: content-based material dedup and BatchedMesh
// grouping must remain usable as standalone exported helpers.
import assert from 'node:assert/strict';
import * as THREE from 'three';
import {dedupMaterialsByContent, batchByMaterial} from '../src/lightusd/MeshBatching.js';

const quad = () => new THREE.BufferGeometry();
const indexedQuad = () => {
  const geometry = new THREE.BufferGeometry();
  geometry.setAttribute('position', new THREE.Float32BufferAttribute([
    0, 0, 0, 1, 0, 0, 1, 1, 0, 0, 1, 0
  ], 3));
  geometry.setIndex([0, 1, 2, 0, 2, 3]);
  return geometry;
};

const root = new THREE.Group();
const materialA = new THREE.MeshStandardMaterial({color: 0xff0000, roughness: 0.5});
const materialB = new THREE.MeshStandardMaterial({color: 0xff0000, roughness: 0.5});
const other = new THREE.MeshStandardMaterial({color: 0x00ff00});
root.add(new THREE.Mesh(indexedQuad(), materialA));
root.add(new THREE.Mesh(indexedQuad(), materialB));
root.add(new THREE.Mesh(indexedQuad(), other));

const dedup = dedupMaterialsByContent(root);
assert.equal(dedup.totalBindings, 3);
assert.equal(dedup.uniqueMaterials, 2, 'visually identical materials collapse');
assert.equal(dedup.replacedBindings, 1, 'only the duplicate binding is replaced');
assert.equal(root.children[0].material, root.children[1].material);
assert.notEqual(root.children[0].material, root.children[2].material);
assert.equal(typeof quad().dispose, 'function', 'geometry helper stays compatible');

const batched = batchByMaterial(root);
assert.equal(batched.batchCount, 1, 'the two same-material meshes form one batch');
assert.equal(batched.batchedMeshCount, 2);
assert.equal(batched.skippedMeshCount, 1, 'the unique-material mesh stays unbatched');
assert.equal(batched.skipReasons.singletonGroup, 1);
const batch = root.children.find(obj => obj.isBatchedMesh);
assert.ok(batch, 'a BatchedMesh was added to the scene');
assert.equal(batch.userData.batchedInstances.size, 2);
assert.equal(batch.userData.isBatched, true);

// Skinned meshes and non-indexed geometry stay as regular meshes.
const skipRoot = new THREE.Group();
const mat = new THREE.MeshStandardMaterial();
const skinned = new THREE.SkinnedMesh(indexedQuad(), mat);
const nonIndexed = new THREE.Mesh(new THREE.BufferGeometry(), mat);
skipRoot.add(skinned, nonIndexed);
const skipped = batchByMaterial(skipRoot);
assert.equal(skipped.batchCount, 0);
assert.equal(skipped.skipReasons.skinned, 1);
assert.equal(skipped.skipReasons.noIndex, 1);
assert.equal(skipped.skippedMeshCount, 0, 'ineligible meshes are filtered before batching');

// Fixture: a transformed ancestor, a transformed root and nested mesh parents.
// A batch under root must preserve world transforms and continue to follow root.
for (const singular of [false, true]) {
  const ancestor = new THREE.Group();
  ancestor.position.set(4, -2, 3);
  ancestor.rotation.y = 0.3;
  const transformedRoot = new THREE.Group();
  transformedRoot.position.set(10, 2, -1);
  transformedRoot.rotation.z = 0.4;
  transformedRoot.scale.set(singular ? 0 : 2, 3, 1);
  ancestor.add(transformedRoot);
  const group = new THREE.Group();
  group.position.set(1, 2, 3);
  group.rotation.x = 0.2;
  transformedRoot.add(group);
  const shared = new THREE.MeshStandardMaterial();
  const expected = [];
  for (const x of [1, 2]) {
    const mesh = new THREE.Mesh(indexedQuad(), shared);
    mesh.position.x = x;
    group.add(mesh);
  }
  ancestor.updateMatrixWorld(true);
  for (const mesh of group.children) expected.push(mesh.matrixWorld.clone());
  assert.equal(batchByMaterial(transformedRoot).batchedMeshCount, 2);
  ancestor.updateMatrixWorld(true);
  const transformedBatch = transformedRoot.children.find(obj => obj.isBatchedMesh);
  const instance = new THREE.Matrix4();
  for (let i = 0; i < 2; i++) {
    transformedBatch.getMatrixAt(i, instance);
    const actual = new THREE.Matrix4().multiplyMatrices(transformedBatch.matrixWorld, instance);
    actual.elements.forEach((value, index) => assert.ok(
      Math.abs(value - expected[i].elements[index]) < 1e-5,
      `world matrix differs at ${index} (singular=${singular})`));
  }
  transformedRoot.position.x += 5;
  ancestor.updateMatrixWorld(true);
  transformedBatch.getMatrixAt(0, instance);
  const moved = new THREE.Matrix4().multiplyMatrices(transformedBatch.matrixWorld, instance);
  const expectedOffset = new THREE.Vector3(5, 0, 0).transformDirection(ancestor.matrixWorld).multiplyScalar(5);
  const actualOffset = new THREE.Vector3().setFromMatrixPosition(moved)
    .sub(new THREE.Vector3().setFromMatrixPosition(expected[0]));
  assert.ok(actualOffset.distanceTo(expectedOffset) < 1e-5, 'batch follows root motion');
}

console.log('ok - MeshBatching content dedup and BatchedMesh grouping');
