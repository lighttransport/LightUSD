import * as THREE from 'three';
import { OrbitControls } from 'three/addons/controls/OrbitControls.js';
import { LightUSDLoader } from 'lightusd/LightUSDLoader.js';
import { buildThreeNode } from 'lightusd/RenderSceneUtils.js';
import { flattenOverHttp } from 'lightusd-js/http-asset-resolver.js';
import { createSimReadyShading } from '../simready-shading.js';
import { createDemoRenderer } from '../demo-renderer.js';
import { disposeSceneResources } from '../scene-disposal.js';
import { loadSimReadyCatalog, createSimReadyResolver } from '../simready-catalog.js';
import { collectBodies, createJointPose, createDropSimulation, findDropInput } from '../simready-physics.js';

const $ = id => document.getElementById(id);
const setStatus = message => { $('asset-status').textContent = message; };
const pageSize = 28;
const scene = new THREE.Scene();
scene.background = new THREE.Color(0x172127);
const movingRoot = new THREE.Group();
scene.add(movingRoot);
const camera = new THREE.PerspectiveCamera(42, 1, 0.01, 1000);
camera.position.set(3, 2, 3);
const viewport = createDemoRenderer($('viewport'), camera);
const { renderer } = viewport;
const shading = createSimReadyShading(scene, renderer);
const orbit = new OrbitControls(camera, renderer.domElement);
orbit.enableDamping = true;
scene.add(new THREE.HemisphereLight(0xf1f8ff, 0x5e6763, 0.35));
const key = new THREE.DirectionalLight(0xfff3e4, 1);
key.position.set(4, 6, 3);
scene.add(key);
const grid = new THREE.GridHelper(1, 20, 0x52736f, 0x35494c);
scene.add(grid);

let assets = [], page = 0, selected, selection, current, loaderPromise, mujocoPromise;
let drop, running = false, lastFrame = 0;
const catalogSignal = new AbortController();

function loadModule() {
  loaderPromise ??= (async () => {
    const loader = new LightUSDLoader(null, { maxMemoryLimitMB: 256 });
    await loader.init({ backend: 'core', useMemory64: false, useZstdCompressedWasm: false });
    return loader;
  })().catch(error => { loaderPromise = undefined; throw error; });
  return loaderPromise;
}

function renderCatalog() {
  const query = $('asset-search').value.trim().toLowerCase().replaceAll(' ', '_');
  const rows = assets.filter(asset => asset.name.toLowerCase().includes(query));
  const pages = Math.ceil(rows.length / pageSize);
  page = Math.max(0, Math.min(page, pages - 1));
  $('asset-page').textContent = pages ? `${page + 1} / ${pages}` : 'No matches';
  $('previous').disabled = page === 0;
  $('next').disabled = page + 1 >= pages;
  const items = rows.slice(page * pageSize, (page + 1) * pageSize).map(asset => {
    const li = document.createElement('li');
    const button = document.createElement('button');
    const thumbnail = document.createElement('span');
    thumbnail.className = 'asset-thumbnail';
    thumbnail.setAttribute('aria-hidden', 'true');
    if (asset.thumbnail) {
      const image = document.createElement('img');
      image.alt = '';
      image.loading = 'lazy';
      image.decoding = 'async';
      image.crossOrigin = 'anonymous';
      image.addEventListener('error', () => image.remove(), { once: true });
      image.src = asset.thumbnail;
      thumbnail.append(image);
    }
    const label = document.createElement('span');
    label.textContent = asset.base ? asset.name : `${asset.name} · Preview unavailable`;
    button.append(thumbnail, label);
    if (asset === selected) button.setAttribute('aria-current', 'true');
    button.onclick = () => selectAsset(asset);
    li.append(button);
    return li;
  });
  $('asset-list').replaceChildren(...items);
}

async function refreshCatalog() {
  $('retry-catalog').hidden = true;
  $('catalog-status').textContent = 'Loading catalog…';
  try {
    const { rows, warnings } = await loadSimReadyCatalog(catalogSignal.signal);
    assets = rows;
    $('catalog-status').textContent = [`${rows.filter(asset => asset.base).length.toLocaleString()} web previews`, ...warnings].join(' · ');
    $('retry-catalog').hidden = !warnings.length;
    for (const [button, name] of [['example-drop', 'box_cube_a06'], ['example-joints', 'appliance_dishwasher_a01']]) {
      const sample = rows.find(asset => asset.name === name && asset.base);
      $(button).disabled = !sample;
      $(button).onclick = () => sample && selectAsset(sample);
    }
    renderCatalog();
    const first = rows.find(asset => asset.name === selected?.name && asset.base) ||
      rows.find(asset => asset.name === 'box_cube_a06' && asset.base) || rows.find(asset => asset.base);
    if (first) await selectAsset(first);
  } catch (error) {
    if (catalogSignal.signal.aborted) return;
    $('catalog-status').textContent = `Could not load catalog. ${error.message}`;
    $('retry-catalog').hidden = false;
  }
}

function clearAsset() {
  running = false;
  lastFrame = 0;
  drop?.dispose();
  drop = null;
  movingRoot.position.set(0, 0, 0);
  movingRoot.quaternion.identity();
  if (current) {
    current.textureManager?.reset();
    current.root.removeFromParent();
    disposeSceneResources(current.root);
  }
  current = null;
  for (const id of ['joint-panel', 'drop-panel', 'retry-asset']) $(id).hidden = true;
  for (const id of ['fit', 'colliders', 'reset-drop']) $(id).disabled = true;
  $('play-drop').disabled = false;
  $('play-drop').textContent = 'Drop';
  $('drop-time').textContent = '0.00 s';
  delete $('drop-time').dataset.contact;
  $('colliders').checked = false;
  $('physics-status').textContent = '';
  delete $('asset-status').dataset.texturesLoaded;
  $('joint-controls').replaceChildren();
}

function fitView() {
  if (!current) return;
  const { bounds } = current;
  const center = bounds.getCenter(new THREE.Vector3());
  const size = bounds.getSize(new THREE.Vector3()).length();
  const distance = Math.max(size / (2 * Math.tan(THREE.MathUtils.degToRad(camera.fov / 2))), 0.001)
    * 1.25 / Math.min(1, camera.aspect);
  orbit.target.copy(center);
  camera.position.copy(center).addScaledVector(new THREE.Vector3(1, 0.7, 1.3).normalize(), distance);
  camera.near = Math.max(0.0001, distance / 1000);
  camera.far = Math.max(10, distance * 25);
  camera.updateProjectionMatrix();
  orbit.update();
}

function physicsSnapshot(loader, bytes) {
  const converter = new loader.native_.USDZConverterNative();
  try {
    if (!converter.loadFromBinary(bytes, 'asset.usdc')) return null;
    return JSON.parse(converter.extractPhysicsSceneJSON());
  } catch {
    return null;
  } finally {
    converter.delete();
  }
}

function setupJoints(pose) {
  $('joint-panel').hidden = !pose;
  if (!pose) return;
  const reset = [];
  for (const step of pose.controls) {
    const label = document.createElement('label');
    const title = document.createElement('span');
    title.textContent = step.joint.label || step.joint.id;
    const slider = document.createElement('input');
    slider.type = 'range';
    slider.min = step.min;
    slider.max = step.max;
    slider.step = 'any';
    slider.setAttribute('aria-label', title.textContent);
    const value = document.createElement('output');
    const update = () => {
      slider.value = step.value;
      const angle = step.joint.type === 'revolute';
      value.textContent = `${step.value.toFixed(angle ? 1 : 3)} ${angle ? '°' : 'm'}${step.limited ? '' : ' · Preview range'}`;
    };
    slider.oninput = () => { step.value = slider.valueAsNumber; pose.apply(); update(); };
    update();
    reset.push(update);
    label.append(title, slider, value);
    $('joint-controls').append(label);
  }
  $('reset-joints').onclick = () => { pose.reset(); reset.forEach(update => update()); };
}

async function selectAsset(asset) {
  selection?.abort();
  selection = new AbortController();
  const { signal } = selection;
  selected = asset;
  clearAsset();
  renderCatalog();
  $('asset-name').textContent = asset.name;
  $('asset-source').href = asset.source;
  $('asset-source').textContent = asset.revision ? `NVIDIA source · ${asset.revision.slice(0, 8)}` : 'NVIDIA source';
  if (!asset.base) { setStatus('A lightweight USD preview is unavailable for this asset.'); return; }

  const update = message => { if (!signal.aborted) setStatus(message); };
  const resolver = createSimReadyResolver(asset, signal, update);
  const sidecar = asset.articulation ? resolver.resolveAsync('articulation.json').then(
    ([, bytes]) => JSON.parse(new TextDecoder().decode(bytes)),
  ).catch(() => null) : Promise.resolve(null);
  let root;
  try {
    update('Loading lightweight USD…');
    const [loader, [, bytes]] = await Promise.all([loadModule(), resolver.resolveAsync('asset.usdc')]);
    signal.throwIfAborted();
    const { rootBytes } = await flattenOverHttp({
      renderer: { native: loader.native_ }, rootBytes: bytes, filename: 'asset.usdc',
      resolver, packageAssets: false, onStatus: update,
      variantOverrides: asset.textures.length ? { "/Asset{textures}": "web" } : {},
    });
    const layer = await loader.parseAsync(rootBytes, 'asset.usdc', {
      signal, maxMemoryLimitMB: 256, mergeMeshes: false, flattenRenderTree: false,
      computeTangents: false, preferPreviewSurface: true,
    });
    signal.throwIfAborted();
    const { node, textureManager } = buildThreeNode(layer, {
      skipTextures: !asset.textures.length, lazyTextures: true, showCurves: false,
    });
    root = node;
    root.updateMatrixWorld(true);
    const guides = [];
    const bounds = new THREE.Box3();
    root.traverse(object => {
      if (!object.isMesh) return;
      if (object.userData.usdMesh?.purpose === 'guide') {
        guides.push(object);
        return;
      }
      if (!object.visible) return;
      object.geometry.computeBoundingBox();
      bounds.union(object.geometry.boundingBox.clone().applyMatrix4(object.matrixWorld));
    });
    if (bounds.isEmpty()) throw new Error('The USD preview contains no visible meshes');
    const groups = collectBodies(root);
    const art = await sidecar;
    signal.throwIfAborted();

    const snapshot = guides.length && groups.size === 1 ? physicsSnapshot(loader, rootBytes) : null;
    const input = findDropInput(root, groups, snapshot, guides, asset.recordedMass);
    const metadata = layer.getSceneMetadata();
    const pose = metadata.upAxis === 'Y' && metadata.metersPerUnit === 1
      ? createJointPose(root, groups, art) : null;
    const colliderSet = new Set(guides);
    const guideMaterial = guides.length ? new THREE.MeshBasicMaterial({ color: 0x79e2d0, wireframe: true, depthTest: false }) : null;
    const replaced = new Set();
    root.traverse(object => {
      if (!colliderSet.has(object)) return;
      for (const material of [object.material].flat()) replaced.add(material);
      object.material = guideMaterial;
    });
    root.traverse(object => {
      if (!colliderSet.has(object)) for (const material of [object.material].flat()) replaced.delete(material);
    });
    for (const material of replaced) material?.dispose();

    for (const task of textureManager?.tasks || []) {
      for (const { material, mapProperty } of task.bindings) {
        const authored = material.userData.coreMaterial;
        if (mapProperty === 'map' && authored?.baseColor) material.color.fromArray(authored.baseColor);
        if (mapProperty === 'metalnessMap') material.metalness = authored?.metallic ?? 0;
        if (mapProperty === 'roughnessMap') material.roughness = authored?.roughness ?? 0.5;
      }
    }
    movingRoot.add(root);
    const dropInput = metadata.upAxis === 'Y' && metadata.metersPerUnit === 1 ? input : null;
    if (dropInput) bounds.max.y += Math.max(0, 0.25 - dropInput.bottom);
    current = { root, bounds, dropInput, textureManager };
    root = null;
    grid.position.set(bounds.getCenter(new THREE.Vector3()).x, dropInput ? 0 : bounds.min.y,
      bounds.getCenter(new THREE.Vector3()).z);
    grid.scale.setScalar(bounds.getSize(new THREE.Vector3()).length() * 3);
    $('fit').disabled = false;
    $('colliders').disabled = !guides.length;
    $('colliders').onchange = () => {
      for (const guide of guides) guide.visible = $('colliders').checked;
    };
    setupJoints(pose);
    $('drop-panel').hidden = !dropInput;
    $('physics-status').textContent = pose || dropInput ? '' : 'This preview has no supported physics controls.';
    fitView();
    update('Lightweight USD loaded.');
    if (textureManager?.total) requestAnimationFrame(() => requestAnimationFrame(() => {
      if (signal.aborted) return;
      textureManager.startLoading({
        concurrency: 4,
        loadTexture: task => shading.loadTexture(task, resolver, asset.textures, signal),
        onTextureLoaded(material, texture, task) {
          for (const binding of task.bindings) {
            if (binding.material !== material || material[binding.mapProperty] !== texture) continue;
            if (binding.mapProperty === 'map') material.color.setRGB(1, 1, 1);
            if (binding.mapProperty === 'metalnessMap') material.metalness = 1;
            if (binding.mapProperty === 'roughnessMap') material.roughness = 1;
            if (binding.mapProperty === 'normalMap' && texture.userData.flipTextureV)
              material.normalScale.y = -Math.abs(material.normalScale.y);
          }
        },
        onProgress(progress) {
          if (!signal.aborted) $('asset-status').dataset.texturesLoaded = progress.loaded;
        },
      }).catch(error => {
        if (!signal.aborted) console.warn('SimReady textures:', error);
      });
    }));
  } catch (error) {
    if (signal.aborted) return;
    update(`Could not load preview. ${error.message}`);
    $('retry-asset').hidden = false;
  } finally {
    if (root) disposeSceneResources(root);
  }
}

async function playDrop() {
  if (!current?.dropInput) return;
  if (!drop) {
    const source = current;
    $('play-drop').disabled = true;
    $('physics-status').textContent = 'Loading MuJoCo WASM…';
    try {
      mujocoPromise ??= import('@lighttransport/mujoco-wasm').then(({ default: init }) => init())
        .catch(error => { mujocoPromise = undefined; throw error; });
      const mj = await mujocoPromise;
      if (current !== source) return;
      drop = createDropSimulation(mj, movingRoot, source.dropInput);
      resetDrop();
      $('reset-drop').disabled = false;
      $('physics-status').textContent = 'MuJoCo preview with convex colliders.';
    } catch (error) {
      if (current === source) $('physics-status').textContent = `Drop test unavailable. ${error.message}`;
      return;
    } finally {
      if (current === source) $('play-drop').disabled = false;
    }
  }
  running = !running;
  lastFrame = 0;
  $('play-drop').textContent = running ? 'Pause' : 'Resume';
}

function resetDrop() {
  if (!drop) return;
  drop.reset();
  running = false;
  lastFrame = 0;
  $('play-drop').textContent = 'Drop';
  $('drop-time').textContent = '0.00 s';
  delete $('drop-time').dataset.contact;
}

$('asset-search').oninput = () => { page = 0; renderCatalog(); };
$('previous').onclick = () => { page--; renderCatalog(); };
$('next').onclick = () => { page++; renderCatalog(); };
$('retry-catalog').onclick = refreshCatalog;
$('retry-asset').onclick = () => selected && selectAsset(selected);
$('fit').onclick = fitView;
$('play-drop').onclick = playDrop;
$('reset-drop').onclick = resetDrop;
renderer.setAnimationLoop(now => {
  if (running && drop) {
    if (lastFrame) {
      const { time, contact } = drop.step((now - lastFrame) / 1000);
      $('drop-time').textContent = `${time.toFixed(2)} s${contact ? ' · Floor contact' : ''}`;
      $('drop-time').dataset.contact = String(contact);
    }
    lastFrame = now;
  }
  orbit.update();
  renderer.render(scene, camera);
});
window.addEventListener('pagehide', event => {
  if (event.persisted) return;
  selection?.abort();
  catalogSignal.abort();
  clearAsset();
  orbit.dispose();
  disposeSceneResources(grid);
  shading.dispose();
  viewport.dispose();
});
refreshCatalog();
