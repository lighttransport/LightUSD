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

// Alpha blending needs a depth-sorted draw per instance. During camera
// movement, use cutout materials for large sets of textured instance draws.
// Restore the original meshes for the settled frame, inspection and export.
export function createPointInstanceOrbitPreview(root, {minimum = 512} = {}) {
  const groups = [];
  root.traverse(object => { if (object.userData?.usdPointInstancer) groups.push(object); });
  const entries = [];
  const materials = new Map();
  for (const parent of groups) {
    const candidates = new Map();
    for (const mesh of parent.children) {
      const material = mesh.material;
      if (!mesh.isMesh || mesh.isInstancedMesh || mesh.isSkinnedMesh || !mesh.visible ||
          mesh.children.length || mesh.matrixAutoUpdate || !mesh.userData?.usdPointInstance ||
          !mesh.geometry || !material?.isMeshStandardMaterial || !material.transparent ||
          material.depthWrite || !material.alphaMap || material.opacity !== 1 || material.transmission > 0 ||
          material.blending !== THREE.NormalBlending || material.alphaHash || material.wireframe ||
          Object.values(mesh.geometry.morphAttributes || {}).some(attributes => attributes.length) ||
          mesh.onBeforeRender !== THREE.Object3D.prototype.onBeforeRender) continue;
      const determinant = mesh.matrix.determinant();
      if (!Number.isFinite(determinant) || determinant <= 0) continue;
      const key = [mesh.geometry.uuid, material.uuid, mesh.layers.mask, mesh.renderOrder,
        mesh.castShadow, mesh.receiveShadow, mesh.frustumCulled].join(':');
      if (!candidates.has(key)) candidates.set(key, []);
      candidates.get(key).push(mesh);
    }
    for (const meshes of candidates.values()) if (meshes.length >= 2) entries.push({parent, meshes});
  }
  if (entries.reduce((count, entry) => count + entry.meshes.length, 0) < minimum) return null;

  for (const entry of entries) {
    const first = entry.meshes[0], source = first.material;
    let material = materials.get(source);
    if (!material) {
      material = source.clone();
      material.transparent = false;
      material.depthWrite = true;
      material.alphaTest = Math.max(0.5, source.alphaTest);
      material.onBeforeCompile = source.onBeforeCompile.bind(source);
      material.customProgramCacheKey = source.customProgramCacheKey.bind(source);
      materials.set(source, material);
    }
    const batch = new THREE.InstancedMesh(first.geometry, material, entry.meshes.length);
    batch.name = `${first.name}:orbit-preview`;
    batch.receiveShadow = first.receiveShadow;
    batch.castShadow = first.castShadow;
    batch.frustumCulled = first.frustumCulled;
    batch.renderOrder = first.renderOrder;
    batch.raycast = () => {};
    batch.matrixAutoUpdate = false;
    entry.meshes.forEach((mesh, index) => batch.setMatrixAt(index, mesh.matrix));
    batch.instanceMatrix.needsUpdate = true;
    batch.computeBoundingSphere();
    entry.batch = batch;
    entry.originals = new THREE.Group();
    entry.originals.matrixAutoUpdate = false;
    // Move only the candidate draws. The identity transforms leave original
    // selection and visibility paths under the same authored instancer.
    entry.originals.add(...entry.meshes);
    entry.parent.add(entry.originals);
  }

  let active = false;
  function setActive(next) {
    if (next === active) return false;
    active = next;
    for (const {parent, meshes, originals, batch} of entries) {
      originals.visible = !active;
      if (!active) { batch.removeFromParent(); continue; }
      // Purpose and selection edits run with the preview detached.
      batch.layers.mask = meshes[0].layers.mask;
      batch.visible = meshes[0].visible;
      parent.add(batch);
    }
    if (active) for (const [source, material] of materials) {
      if (material.envMap !== source.envMap) {
        material.envMap = source.envMap;
        material.needsUpdate = true;
      }
      material.envMapIntensity = source.envMapIntensity;
    }
    return true;
  }
  return {
    setActive,
    dispose() {
      setActive(false);
      for (const {batch} of entries) batch.dispose();
      for (const material of materials.values()) material.dispose();
    },
  };
}
