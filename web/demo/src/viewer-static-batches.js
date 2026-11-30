// SPDX-License-Identifier: Apache-2.0
import * as THREE from 'three';

// Batch static descendants only within their nearest live transform. The
// common ancestor remains in the hierarchy, so its animation still moves the
// batch. Keep unusual materials, partial geometry and dynamic meshes intact.
export function batchViewerStaticMeshes(root, {maxExtraBytes = 64 * 1024 * 1024, perObjectCulling = true} = {}) {
  const candidates = new Map();
  root.traverse(mesh => {
    const material = mesh.material, geometry = mesh.geometry;
    if (!mesh.isMesh || mesh.isSkinnedMesh || mesh.isInstancedMesh || mesh.isBatchedMesh || !mesh.visible || mesh.children.length ||
        mesh.matrixAutoUpdate || mesh.userData?.usdPointInstance || !geometry?.index || !material || Array.isArray(material) ||
        !material.isMeshStandardMaterial || material.transparent || !material.depthWrite ||
        material.blending !== THREE.NormalBlending || material.transmission > 0 || material.wireframe || material.alphaHash || material.alphaToCoverage || geometry.groups.length ||
        !geometry.index.array || geometry.index.isInterleavedBufferAttribute ||
        Object.values(geometry.morphAttributes || {}).some(attributes => attributes.length) ||
        mesh.onBeforeRender !== THREE.Object3D.prototype.onBeforeRender) return;
    if (geometry.drawRange.start !== 0 || (geometry.drawRange.count !== Infinity && geometry.drawRange.count !== geometry.index.count)) return;
    const attributes = Object.entries(geometry.attributes).sort(([a],[b]) => a.localeCompare(b));
    if (!geometry.attributes.position || attributes.some(([, attr]) => attr.isInterleavedBufferAttribute || attr.isInstancedBufferAttribute || !attr.array || attr.count !== geometry.attributes.position.count)) return;
    let anchor = root;
    for (let node = mesh; node && node !== root; node = node.parent) {
      if (!node.visible) return;
      if (node.matrixAutoUpdate || node.isBone || node.isSkinnedMesh) { anchor = node; break; }
    }
    if (anchor === mesh || anchor.isSkinnedMesh) return;
    const relative = new THREE.Matrix4();
    for (let node = mesh; node !== anchor; node = node.parent) relative.premultiply(node.matrix);
    const determinant = relative.determinant();
    if (!Number.isFinite(determinant) || determinant <= 0) return;
    const layout = attributes.map(([name, attr]) => [name, attr.itemSize, attr.normalized, attr.array.constructor.name, attr.gpuType].join(':')).join(',');
    const key = [anchor.uuid, material.uuid, layout, geometry.index.array.constructor.name,
      mesh.castShadow, mesh.receiveShadow, mesh.renderOrder, mesh.layers.mask, mesh.frustumCulled].join('|');
    if (!candidates.has(key)) candidates.set(key, []);
    candidates.get(key).push({mesh, anchor, relative});
  });
  let batched = 0, draws = 0, extraBytes = 0;
  const replacedGeometry = new Set();
  for (const items of candidates.values()) {
    if (items.length < 2) continue;
    const first = items[0].mesh;
    let vertices = 0, indices = 0, bytes = 0;
    for (const {mesh} of items) {
      vertices += mesh.geometry.attributes.position.count;
      indices += mesh.geometry.index.count;
      for (const attr of Object.values(mesh.geometry.attributes)) bytes += attr.array.byteLength;
    }
    bytes += indices * 4;
    if (!Number.isSafeInteger(bytes) || extraBytes + bytes > maxExtraBytes) continue;
    let batch;
    try {
      batch = new THREE.BatchedMesh(items.length, vertices, indices, first.material);
      batch.name = `${first.name}:multi-draw`;
      batch.castShadow = first.castShadow; batch.receiveShadow = first.receiveShadow;
      batch.renderOrder = first.renderOrder; batch.layers.mask = first.layers.mask; batch.frustumCulled = first.frustumCulled;
      batch.perObjectFrustumCulled = first.frustumCulled && perObjectCulling;
      // Candidates are opaque; avoid per-frame depth sorting within the batch.
      batch.sortObjects = false;
      batch.updateMatrix(); batch.matrixAutoUpdate = false;
      batch.userData.batchedInstances = new Map();
      for (const {mesh, relative} of items) {
        const geometryId = batch.addGeometry(mesh.geometry);
        const id = batch.addInstance(geometryId);
        batch.setMatrixAt(id, relative);
        batch.userData.batchedInstances.set(id, {name:mesh.name, userData:{...mesh.userData}});
      }
      batch.computeBoundingSphere();
    } catch (error) {
      batch?.dispose();
      continue;
    }
    for (const {mesh} of items) { replacedGeometry.add(mesh.geometry); mesh.removeFromParent(); }
    items[0].anchor.add(batch);
    extraBytes += bytes; batched += items.length; draws++;
  }
  if (replacedGeometry.size) {
    let graphRoot = root;
    while (graphRoot.parent) graphRoot = graphRoot.parent;
    graphRoot.traverse(object => { if (object.geometry && !object.isBatchedMesh) replacedGeometry.delete(object.geometry); });
    for (const geometry of replacedGeometry) geometry.dispose();
  }
  return {batched, draws, extraBytes};
}
