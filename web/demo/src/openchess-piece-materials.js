import * as THREE from 'three';
import { sourceUrl } from './usd-assets-source.js';

// The stage's MaterialX bindings are not yet fully represented by the core
// render stream. Reconstruct the piece texture bindings from the public asset
// naming convention, as the original OpenChess raster demo does.
export async function applyOpenChessPieceMaterials(root, resolver, local) {
  const textures = new Map(), materials = new Map();
  async function texture(path, color = false) {
    if (!textures.has(path)) textures.set(path, (async () => {
      try {
        const url = sourceUrl('usd-wg', `full_assets/OpenChessSet/${path}`, {local});
        const [, bytes] = await resolver.resolveAsync(url);
        const objectURL = URL.createObjectURL(new Blob([bytes], {type:'image/jpeg'}));
        try {
          const result = await new THREE.TextureLoader().loadAsync(objectURL);
          result.colorSpace = color ? THREE.SRGBColorSpace : THREE.NoColorSpace;
          result.wrapS = result.wrapT = THREE.RepeatWrapping;
          result.flipY = true;
          return result;
        } finally { URL.revokeObjectURL(objectURL); }
      } catch { return null; }
    })());
    return textures.get(path);
  }
  async function material(side, piece, glass) {
    const key = `${side}:${piece}:${glass}`;
    if (!materials.has(key)) materials.set(key, (async () => {
      if (glass) return new THREE.MeshPhysicalMaterial({color:side === 'black' ? 0x4c8073 : 0xfffbd3, roughness:0.12, transmission:0.92, thickness:0.018, ior:1.48});
      const prefix = `assets/${piece[0].toUpperCase()}${piece.slice(1)}/tex/${piece}`;
      const choose = async (...paths) => { for (const path of paths) { const found = await texture(path, path.includes('base_color')); if (found) return found; } return null; };
      const [map, normalMap, roughnessMap, metalnessMap] = await Promise.all([
        choose(`${prefix}_${side}_base_color.jpg`),
        choose(`${prefix}_${side}_normal.jpg`, `${prefix}_shared_normal.jpg`),
        choose(`${prefix}_${side}_roughness.jpg`, `${prefix}_shared_roughness.jpg`),
        choose(`${prefix}_shared_metallic.jpg`),
      ]);
      const result = new THREE.MeshPhysicalMaterial({color:0xffffff, roughness:0.38, metalness:metalnessMap ? 0.15 : 0, map, normalMap, roughnessMap, metalnessMap});
      result.name = `OpenChess ${side} ${piece}`;
      return result;
    })());
    return materials.get(key);
  }
  const jobs = [], replaced = new Set();
  root.traverse(object => {
    if (!object.isMesh) return;
    const path = object.userData?.usdPointInstance?.meshPath || object.userData?.usdMesh?.primPath || object.userData?.['primMeta.absPath'] || object.name || '';
    const side = path.includes('/Black/') ? 'black' : path.includes('/White/') ? 'white' : '';
    const match = path.match(/\/(King|Queen|Bishop[^/]*|Knight[^/]*|Rook[^/]*|Pawn)(?:\/|:)/i);
    if (!side || !match) return;
    const piece = match[1].replace(/[LR]$/i, '').toLowerCase();
    for (const old of (Array.isArray(object.material) ? object.material : [object.material])) if (old) replaced.add(old);
    jobs.push(material(side, piece, piece === 'pawn' && /Geom_Top/i.test(path)).then(value => { object.material = value; }));
  });
  await Promise.all(jobs);
  const used = new Set();
  root.traverse(object => { for (const item of (Array.isArray(object.material) ? object.material : [object.material])) if (item) used.add(item); });
  const retainedTextures = new Set([...used].flatMap(item => Object.values(item).filter(value => value?.isTexture)));
  const discardedTextures = new Set();
  for (const old of replaced) if (!used.has(old)) {
    for (const value of Object.values(old)) if (value?.isTexture && !retainedTextures.has(value)) discardedTextures.add(value);
    old.dispose();
  }
  for (const texture of discardedTextures) texture.dispose();
  const resolved = await Promise.all(materials.values());
  return { meshes: jobs.length, texturedMaterials: resolved.filter(item => item.map).length };
}
