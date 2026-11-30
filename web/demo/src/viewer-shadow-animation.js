// SPDX-License-Identifier: Apache-2.0
import * as THREE from 'three';

// Only skip an animation shadow update when every track resolves to a subtree
// without a caster or a bone. Unresolved bindings and material tracks remain
// conservative: shared materials and skinning can affect distant objects.
export function classifyShadowAnimations(root, clips) {
  return clips.map(clip => {
    for (const track of clip.tracks || []) {
      let parsed;
      try { parsed = THREE.PropertyBinding.parseTrackName(track.name); } catch { return true; }
      if (!parsed.nodeName || parsed.objectName === 'material' || parsed.objectName === 'materials') return true;
      const target = THREE.PropertyBinding.findNode(root, parsed.nodeName);
      if (!target) return true;
      let affects = false;
      target.traverse(object => { if (object.isBone || object.isSkinnedMesh || (object.isMesh && object.castShadow)) affects = true; });
      if (affects) return true;
    }
    return false;
  });
}
