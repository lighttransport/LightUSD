// SPDX-License-Identifier: Apache-2.0
// Keep authored visibility on hierarchy nodes. Guide meshes are initially
// hidden by the renderer's default policy, so their own flag is reversible.
export function createPurposeFilter(root) {
  const meshes = [], batches = [];
  root.traverse(object => {
    if (object.isBatchedMesh && object.userData.batchedInstances) {
      for (const [id, item] of object.userData.batchedInstances) batches.push({object, id, purpose:item.userData?.usdMesh?.purpose || 'default', path:item.userData?.['primMeta.absPath'] || item.userData?.usdMesh?.primPath || item.name, visible:object.getVisibleAt(id)});
    } else if (object.isMesh || object.isPoints || object.isLine) {
      const purpose = object.userData.usdMesh?.purpose || 'default';
      let parent = object.parent;
      while (parent && !parent.userData?.usdPointInstancer) parent = parent.parent;
      const path = parent?.userData?.usdPointInstancer?.primPath || object.userData['primMeta.absPath'] || object.userData.usdMesh?.primPath || object.userData.usdPoints?.primPath || object.name;
      meshes.push({object, purpose, path, layers:object.layers.mask, visible:purpose === 'guide' ? true : object.visible});
    }
  });
  return (enabled, hiddenPaths = new Set()) => {
    const hidden = path => [...hiddenPaths].some(parent => path === parent || path?.startsWith(`${parent}/`));
    for (const {object, purpose, path, layers, visible} of meshes) {
      object.visible = visible && enabled.has(purpose);
      object.layers.mask = hidden(path) ? 0 : layers;
    }
    for (const {object, id, purpose, path, visible} of batches) object.setVisibleAt(id, visible && enabled.has(purpose) && !hidden(path));
  };
}
