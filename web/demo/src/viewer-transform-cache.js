// SPDX-License-Identifier: Apache-2.0
import * as THREE from 'three';

// Cache only local matrices with no animation binding. World matrices remain
// automatic so changes to animated ancestors continue to reach descendants.
// If a track cannot be resolved, leave the scene untouched rather than guess.
export function cacheViewerTransforms(root, animationRoot, clips) {
  const targets = new Set();
  for (const clip of clips) for (const track of clip.tracks || []) {
    let parsed;
    try { parsed = THREE.PropertyBinding.parseTrackName(track.name); }
    catch { return {cached:0, reason:'unresolved animation track'}; }
    const name = parsed.nodeName;
    if (!name || name === '.' || name === -1) {
      // The mixer may animate its root directly.
      animationRoot.matrixAutoUpdate = true;
      return {cached:0, reason:'animation targets root'};
    }
    targets.add(name);
  }
  if (targets.has(animationRoot.uuid) || (animationRoot.name && targets.has(animationRoot.name))) animationRoot.matrixAutoUpdate = true;
  const resolved = new Set();
  animationRoot.traverse(object => {
    if (targets.has(object.uuid)) resolved.add(object.uuid);
    if (targets.has(object.name)) resolved.add(object.name);
  });
  if ([...targets].some(target => !resolved.has(target))) return {cached:0, reason:'unresolved animation target'};
  let cached = 0;
  root.traverse(object => {
    if (!object.matrixAutoUpdate || object.isBone || object.isSkinnedMesh || targets.has(object.uuid) || targets.has(object.name)) return;
    object.updateMatrix();
    object.matrixAutoUpdate = false;
    cached++;
  });
  return {cached, reason:''};
}

// The viewer plays one clip at a time. Nodes targeted only by other clips do
// not need to rebuild local/world matrices on every frame. Keep bones and
// skinned meshes live, and restore all candidates if the clip is unknown.
export function createClipTransformController(animationRoot, clips) {
  const targetsByClip = [];
  try {
    for (const clip of clips) {
      const targets = new Set();
      for (const track of clip.tracks || []) {
        const name = THREE.PropertyBinding.parseTrackName(track.name).nodeName;
        if (!name || name === '.' || name === -1) return null;
        targets.add(name);
      }
      targetsByClip.push(targets);
    }
  } catch { return null; }
  const candidates = [];
  animationRoot.traverse(object => {
    if (object.matrixAutoUpdate && !object.isBone && !object.isSkinnedMesh) candidates.push(object);
  });
  function setLive(object, live) {
    if (object.matrixAutoUpdate === live) return;
    // AnimationMixer.stop() can restore a pose before this transition.
    if (!live) object.updateMatrix();
    object.matrixAutoUpdate = live;
  }
  return {
    select(index) {
      const targets = targetsByClip[index];
      for (const object of candidates) setLive(object, !targets || targets.has(object.name) || targets.has(object.uuid));
    },
    restore() { for (const object of candidates) setLive(object, true); },
  };
}
