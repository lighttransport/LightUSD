// SPDX-License-Identifier: Apache-2.0
import * as THREE from 'three';

const ENVIRONMENT_BOUNDS_NAME = /(?:^|[\/._\-\s])(?:sky(?:box|dome)?|background|environment(?:dome|sphere|box)|env(?:dome|sphere|box))(?:$|[\/._\-\s])/i;

function boundsGeometryObjects(root) {
  const all = [], content = [];
  root.traverse(object => {
    if (!object.geometry) return;
    all.push(object);
    const metadata = object.userData?.usdMesh;
    const names = [metadata?.primName, metadata?.primPath, object.name];
    if (!names.some(name => typeof name === 'string' && ENVIRONMENT_BOUNDS_NAME.test(name))) {
      content.push(object);
    }
  });
  // Keep sky-only files frameable, while avoiding distant sky shells pulling
  // ordinary scenes far away from their useful geometry.
  return content.length ? content : all;
}

// Box3's precise path does not account for BatchedMesh instance transforms.
// Match its per-vertex bounds for normal meshes, and apply each multi-draw
// instance matrix to its own vertex range. Point instancers use their existing
// object-level bounds, just as Box3 does for InstancedMesh.
function boundsForObjects(root, objects, force = true, cache = null) {
  root.updateMatrixWorld(force);
  const result = new THREE.Box3(), point = new THREE.Vector3();
  const box = new THREE.Box3(), local = new THREE.Matrix4(), transform = new THREE.Matrix4();
  for (const object of objects) {
    const geometry = object.geometry;
    if (!geometry) continue;
    const cached = cache?.get(object);
    if (cached && cached.geometry === geometry && cached.matrix.equals(object.matrixWorld)) {
      result.union(cached.bounds);
      continue;
    }
    const objectBounds = cache ? new THREE.Box3() : result;
    const position = geometry.getAttribute('position');
    if (object.isBatchedMesh && position && object.userData.batchedInstances instanceof Map) {
      for (const id of object.userData.batchedInstances.keys()) {
        const range = object.getGeometryRangeAt(object.getGeometryIdAt(id));
        object.getMatrixAt(id, local); transform.multiplyMatrices(object.matrixWorld, local);
        for (let i = range.vertexStart; i < range.vertexStart + range.vertexCount; i++) {
          point.fromBufferAttribute(position, i).applyMatrix4(transform); objectBounds.expandByPoint(point);
        }
      }
    } else if (position && !object.isInstancedMesh && !object.isBatchedMesh) {
      for (let i = 0; i < position.count; i++) {
        if (object.isMesh) object.getVertexPosition(i, point); else point.fromBufferAttribute(position, i);
        point.applyMatrix4(object.matrixWorld); objectBounds.expandByPoint(point);
      }
    } else {
      if (object.boundingBox !== undefined) {
        if (object.boundingBox === null) object.computeBoundingBox();
        if (object.boundingBox) objectBounds.union(box.copy(object.boundingBox).applyMatrix4(object.matrixWorld));
      } else {
        if (geometry.boundingBox === null) geometry.computeBoundingBox();
        if (geometry.boundingBox) objectBounds.union(box.copy(geometry.boundingBox).applyMatrix4(object.matrixWorld));
      }
    }
    if (cache) {
      cache.set(object, {geometry, matrix:object.matrixWorld.clone(), bounds:objectBounds});
      result.union(objectBounds);
    }
  }
  return result;
}

export function computeViewerBounds(root) {
  return boundsForObjects(root, boundsGeometryObjects(root));
}

// Used only while sampling animation with frozen, known-static local matrices.
// Reuse precise world bounds for objects outside every animated subtree;
// skinned and morphable geometry must always be evaluated at each pose.
export function createViewerBoundsSampler(root, {targets = null, fixedBoundsCache = null} = {}) {
  const dynamicNodes = new Set(), fixed = [], moving = [];
  const framedObjects = new Set(boundsGeometryObjects(root));
  root.traverse(object => {
    const animated = targets ? targets.has(object.name) || targets.has(object.uuid) : object.matrixAutoUpdate;
    const dynamic = dynamicNodes.has(object.parent) || animated || object.isBone || object.isSkinnedMesh;
    if (dynamic) dynamicNodes.add(object);
    if (object.geometry && framedObjects.has(object)) {
      const morphable = Object.values(object.geometry.morphAttributes || {}).some(attributes => attributes.length);
      (dynamic || morphable || object.isInstancedMesh || object.isBatchedMesh ? moving : fixed).push(object);
    }
  });
  const fixedBounds = boundsForObjects(root, fixed, true, fixedBoundsCache);
  return () => boundsForObjects(root, moving, false).union(fixedBounds);
}
