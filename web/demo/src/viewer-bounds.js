// SPDX-License-Identifier: Apache-2.0
import * as THREE from 'three';

// Box3's precise path does not account for BatchedMesh instance transforms.
// Match its per-vertex bounds for normal meshes, and apply each multi-draw
// instance matrix to its own vertex range. Point instancers use their existing
// object-level bounds, just as Box3 does for InstancedMesh.
function boundsForObjects(root, objects, force = true) {
  root.updateMatrixWorld(force);
  const result = new THREE.Box3(), point = new THREE.Vector3();
  const box = new THREE.Box3(), local = new THREE.Matrix4(), transform = new THREE.Matrix4();
  for (const object of objects) {
    const geometry = object.geometry;
    if (!geometry) continue;
    const position = geometry.getAttribute('position');
    if (object.isBatchedMesh && position && object.userData.batchedInstances instanceof Map) {
      for (const id of object.userData.batchedInstances.keys()) {
        const range = object.getGeometryRangeAt(object.getGeometryIdAt(id));
        object.getMatrixAt(id, local); transform.multiplyMatrices(object.matrixWorld, local);
        for (let i = range.vertexStart; i < range.vertexStart + range.vertexCount; i++) {
          point.fromBufferAttribute(position, i).applyMatrix4(transform); result.expandByPoint(point);
        }
      }
    } else if (position && !object.isInstancedMesh && !object.isBatchedMesh) {
      for (let i = 0; i < position.count; i++) {
        if (object.isMesh) object.getVertexPosition(i, point); else point.fromBufferAttribute(position, i);
        point.applyMatrix4(object.matrixWorld); result.expandByPoint(point);
      }
    } else {
      if (object.boundingBox !== undefined) {
        if (object.boundingBox === null) object.computeBoundingBox();
        if (object.boundingBox) result.union(box.copy(object.boundingBox).applyMatrix4(object.matrixWorld));
      } else {
        if (geometry.boundingBox === null) geometry.computeBoundingBox();
        if (geometry.boundingBox) result.union(box.copy(geometry.boundingBox).applyMatrix4(object.matrixWorld));
      }
    }
  }
  return result;
}

export function computeViewerBounds(root) {
  const objects = [];
  root.traverse(object => { if (object.geometry) objects.push(object); });
  return boundsForObjects(root, objects);
}

// Used only while sampling animation with frozen, known-static local matrices.
// Reuse precise world bounds for objects outside every animated subtree;
// skinned and morphable geometry must always be evaluated at each pose.
export function createViewerBoundsSampler(root, {targets = null} = {}) {
  const dynamicNodes = new Set(), fixed = [], moving = [];
  root.traverse(object => {
    const animated = targets ? targets.has(object.name) || targets.has(object.uuid) : object.matrixAutoUpdate;
    const dynamic = dynamicNodes.has(object.parent) || animated || object.isBone || object.isSkinnedMesh;
    if (dynamic) dynamicNodes.add(object);
    if (object.geometry) {
      const morphable = Object.values(object.geometry.morphAttributes || {}).some(attributes => attributes.length);
      (dynamic || morphable ? moving : fixed).push(object);
    }
  });
  const fixedBounds = boundsForObjects(root, fixed);
  return () => boundsForObjects(root, moving, false).union(fixedBounds);
}
