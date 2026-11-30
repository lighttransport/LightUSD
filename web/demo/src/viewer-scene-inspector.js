// SPDX-License-Identifier: Apache-2.0
import * as THREE from 'three';
// Build the inspection tree from the adapter, not the optimized Three graph.
export function createSceneIndex(layer, primInfo = []) {
  const byPath = new Map(), roots = [];
  for (const prim of primInfo || []) {
    const path = prim?.primPath;
    if (!path || byPath.has(path)) continue;
    byPath.set(path, {path, name:path.split('/').pop(), type:prim.typeName || 'untyped', visible:null, children:[]});
  }
  for (const node of layer?.nodes || []) {
    const path = node?.primPath || node?.absPath;
    if (!path) continue;
    const existing = byPath.get(path);
    if (existing) {
      existing.visible = node.visible !== false; existing.materialId = node.materialId;
      existing.dataId = node.dataId; existing.localMatrix = node.localMatrix;
      continue;
    }
    byPath.set(path, {path, name:node.name || node.primName || path.split('/').pop(),
      type:node.type || node.nodeType || 'unknown', visible:node.visible !== false,
      materialId:node.materialId, dataId:node.dataId, localMatrix:node.localMatrix, children:[]});
  }
  for (const entry of byPath.values()) {
    const parentPath = entry.path.slice(0, entry.path.lastIndexOf('/'));
    const parent = byPath.get(parentPath);
    if (parent) parent.children.push(entry); else roots.push(entry);
  }
  for (const mesh of layer?.meshes || []) {
    const entry = byPath.get(mesh.primPath);
    if (entry) {
      entry.materialId = mesh.materialId;
      entry.purpose = mesh.purpose || 'default';
      entry.texturePaths = mesh.texturePaths || {};
      entry.material = mesh.material || null;
      entry.uvSets = [mesh.uv0?.length ? 'UV0' : null].filter(Boolean);
    }
  }
  for (const material of layer?.materials || []) {
    const entry = byPath.get(material.primPath);
    if (!entry) continue;
    entry.materialId = material.id;
    entry.material = material.material || null;
    entry.texturePaths = material.texturePaths || {};
  }
  return {byPath, roots};
}

// Identity survives both BatchedMesh and point-instancer consolidation.
export function identityFromIntersection(hit) {
  const object = hit?.object;
  if (!object) return null;
  const entry = object.userData?.batchedInstances?.get?.(hit.batchId);
  const data = entry?.userData || object.userData || {};
  const point = data.usdPointInstances?.[hit.instanceId] || data.usdPointInstance;
  if (point) {
    let parent = object.parent;
    while (parent && !parent.userData?.usdPointInstancer) parent = parent.parent;
    return {path:parent?.userData?.usdPointInstancer?.primPath || point.instancerPath || point.primPath || '',
      instanceIndex:point.instanceIndex, prototypePath:point.meshPath || point.prototypePath || ''};
  }
  const path = data['primMeta.absPath'] || data.primPath || data.usd?.primPath || entry?.name || object.name;
  return path ? {path} : null;
}

// Return bounds for the selected source prim even when its draw is batched.
export function selectionBounds(root, selection) {
  const result = new THREE.Box3(), part = new THREE.Box3(), matrix = new THREE.Matrix4(), transform = new THREE.Matrix4();
  const selectedPath = selection?.path;
  if (!selectedPath) return result;
  const matches = path => path && (path === selectedPath || path.startsWith(`${selectedPath}/`));
  root.updateMatrixWorld();
  root.traverse(object => {
    const geometry = object.geometry;
    if (!geometry) return;
    if (object.isBatchedMesh) {
      for (const [id, item] of object.userData.batchedInstances || []) {
        if (!matches(item.userData?.['primMeta.absPath'] || item.userData?.primPath || item.name)) continue;
        const position = geometry.getAttribute('position'), range = object.getGeometryRangeAt(object.getGeometryIdAt(id));
        object.getMatrixAt(id, matrix); transform.multiplyMatrices(object.matrixWorld, matrix); part.makeEmpty();
        const point = new THREE.Vector3();
        for (let i = range.vertexStart; i < range.vertexStart + range.vertexCount; i++) part.expandByPoint(point.fromBufferAttribute(position, i).applyMatrix4(transform));
        result.union(part);
      }
    } else if (object.isInstancedMesh && object.userData.usdPointInstances) {
      for (let id = 0; id < object.count; id++) {
        const identity = identityFromIntersection({object, instanceId:id});
        if (!matches(identity?.path) || (Number.isFinite(selection.instanceIndex) && identity.instanceIndex !== selection.instanceIndex)) continue;
        if (!geometry.boundingBox) geometry.computeBoundingBox();
        object.getMatrixAt(id, matrix); transform.multiplyMatrices(object.matrixWorld, matrix);
        result.union(part.copy(geometry.boundingBox).applyMatrix4(transform));
      }
    } else {
      const identity = identityFromIntersection({object});
      if (matches(identity?.path) && (!Number.isFinite(selection.instanceIndex) || identity.instanceIndex === selection.instanceIndex)) result.union(part.setFromObject(object, true));
    }
  });
  return result;
}
