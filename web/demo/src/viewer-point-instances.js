// SPDX-License-Identifier: Apache-2.0
import * as THREE from 'three';

// Consolidate only the viewer's synthetic point-instance draws. Each group
// shares a parent, geometry and material, so animated ancestor transforms
// remain live. Keep transparent, morphed and negatively scaled draws separate.
export function batchViewerPointInstances(root) {
  const groups = [];
  root.traverse(object => { if (object.userData?.usdPointInstancer) groups.push(object); });
  let batched = 0, draws = 0;
  for (const parent of groups) {
    const candidates = new Map();
    for (const mesh of parent.children) {
      const material = mesh.material;
      if (!mesh.isMesh || mesh.isInstancedMesh || mesh.isSkinnedMesh || !mesh.visible || mesh.children.length || mesh.matrixAutoUpdate || !mesh.userData?.usdPointInstance ||
          !mesh.geometry || !material || Array.isArray(material) || !material.isMeshStandardMaterial || material.transparent ||
          !material.depthWrite || material.blending !== THREE.NormalBlending || material.transmission > 0 ||
          Object.values(mesh.geometry.morphAttributes || {}).some(attributes => attributes.length) ||
          mesh.onBeforeRender !== THREE.Object3D.prototype.onBeforeRender) continue;
      if (mesh.matrixAutoUpdate) mesh.updateMatrix();
      const determinant = mesh.matrix.determinant();
      if (!Number.isFinite(determinant) || determinant <= 0) continue;
      const key = [mesh.geometry.uuid, material.uuid, mesh.castShadow, mesh.receiveShadow, mesh.renderOrder, mesh.layers.mask, mesh.frustumCulled].join(':');
      if (!candidates.has(key)) candidates.set(key, []);
      candidates.get(key).push(mesh);
    }
    for (const meshes of candidates.values()) {
      if (meshes.length < 2) continue;
      const first = meshes[0], batch = new THREE.InstancedMesh(first.geometry, first.material, meshes.length);
      batch.name = `${first.name}:batch`;
      batch.castShadow = first.castShadow; batch.receiveShadow = first.receiveShadow;
      batch.renderOrder = first.renderOrder; batch.layers.mask = first.layers.mask; batch.frustumCulled = first.frustumCulled;
      batch.userData.usdPointInstance = first.userData.usdPointInstance;
      batch.userData.usdPointInstances = meshes.map(mesh => ({...mesh.userData.usdPointInstance}));
      meshes.forEach((mesh, index) => { batch.setMatrixAt(index, mesh.matrix); parent.remove(mesh); });
      batch.instanceMatrix.needsUpdate = true;
      batch.computeBoundingSphere();
      parent.add(batch);
      batched += meshes.length; draws++;
    }
  }
  return {batched, draws};
}
