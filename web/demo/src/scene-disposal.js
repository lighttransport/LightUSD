// SPDX-License-Identifier: Apache-2.0
// Dispose scene-owned GPU resources once, including textures shared by meshes
// or referenced through shader uniforms. Call only for an owned scene tree.
export function disposeSceneResources(root, {preserveTextures = []} = {}) {
  const preservedTextures = new Set(preserveTextures);
  const geometries = new Set(), materials = new Set(), textures = new Set(),
    skeletons = new Set(), batches = new Set(), instances = new Set();
  const collectTexture = value => {
    if (value?.isTexture) textures.add(value);
    else if (Array.isArray(value)) value.forEach(collectTexture);
  };
  root?.traverse?.(object => {
    // BatchedMesh.dispose() owns its geometry and internal data textures.
    if (object.geometry && !object.isBatchedMesh) geometries.add(object.geometry);
    if (object.skeleton) skeletons.add(object.skeleton);
    if (object.isBatchedMesh) batches.add(object);
    if (object.isInstancedMesh) instances.add(object);
    for (const material of (Array.isArray(object.material) ? object.material : [object.material])) {
      if (!material || materials.has(material)) continue;
      materials.add(material);
      for (const value of Object.values(material)) collectTexture(value);
      for (const uniform of Object.values(material.uniforms || {})) collectTexture(uniform?.value);
    }
  });
  for (const texture of textures) if (!preservedTextures.has(texture)) texture.dispose();
  for (const material of materials) material.dispose();
  for (const geometry of geometries) geometry.dispose();
  for (const skeleton of skeletons) skeleton.dispose();
  for (const batch of batches) batch.dispose();
  for (const instance of instances) instance.dispose();
}
