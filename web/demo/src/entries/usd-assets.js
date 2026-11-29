import * as THREE from 'three';
import { OrbitControls } from 'three/examples/jsm/controls/OrbitControls.js';
import { LightUSDLoader } from 'lightusd/LightUSDLoader.js';
import { LightUSDLoaderUtils } from 'lightusd/LightUSDLoaderUtils.js';
import { setLightUSD as setMaterialXLightUSD } from 'lightusd/LightUSDMaterialX.js';
import { getUSDSceneMetadata } from 'lightusd/USDSceneMetadata.js';
import { extractUSDSceneAnimations } from 'lightusd/USDSceneAnimationPipeline.js';
import { extractSkinnedMeshData } from 'lightusd/USDSceneSkinningData.js';
import { buildSkeletonDataFromUSD } from 'lightusd/USDSkeletonData.js';
import { applyUSDSceneSkinningPipeline } from 'lightusd/USDSceneSkinningPipeline.js';
import { buildNodeIndexMap } from 'lightusd/USDAnimationConverter.js';
import { buildCoreScene } from '../core-scene.js';
import { disposeSceneResources } from '../scene-disposal.js';
import { AssetBudget, FileAssetResolver, HttpAssetResolver, chooseRootFile, composeLayer, MAX_ASSET_BYTES } from '../online-usd-viewer.js';
import { catalog, verifiedStages, sourceUrl, sourcePage } from '../usd-assets-source.js';
import { applyOpenChessPieceMaterials } from '../openchess-piece-materials.js';

const local = __LIGHTUSD_ASSETS_LOCAL__;
const root = document.getElementById('demo-root');
root.innerHTML = `<div class="demo-shell assets-shell">
<header class="demo-toolbar"><div><a class="demo-back" href="./">Demos</a><h1>${root.dataset.openchess ? 'OpenChessSet' : 'USD Assets Browser'}</h1><p>Explore <a href="https://github.com/lighttransport/lightusd-assets">lightusd-assets</a> and <a href="https://github.com/usd-wg/assets">USD Working Group assets</a> with Three.js WebGL2. Asset licenses vary; see the source links.</p></div><div class="demo-actions"><button id="open">Open USD</button><button id="folder">Open folder</button><button id="fit">Fit</button></div></header>
<main class="assets-main"><aside class="assets-catalog"><div class="assets-toolbar"><div class="assets-categories" id="categories"></div><div class="assets-search-row"><input id="search" type="search" placeholder="Filter by path…" aria-label="Filter assets"><span id="count" class="assets-count"></span></div></div><div id="assets" class="assets-grid"></div><div class="assets-status-bar" id="source-mode"></div></aside>
<section class="assets-viewport-wrap"><div class="assets-canvas-wrap" id="viewport"><div id="placeholder" class="assets-viewer-overlay"><div class="assets-viewer-placeholder"><p>Select a stage to preview, or drop local USD files here.</p></div></div></div><div class="assets-exposure"><label for="exposure">Exposure <output id="exposure-value" for="exposure">+0.7 EV</output></label><input id="exposure" type="range" min="-3" max="3" step="0.1" value="0.7"><button id="exposure-reset" type="button">Reset</button></div><div id="timeline" class="timeline-bar" hidden><button id="play">Pause</button><span id="track-count"></span><input id="scrub" type="range" min="0" max="1" step="0.001" value="0" aria-label="Animation time"><span id="time-label"></span></div><div id="progress" class="assets-status" hidden><span id="progress-label"></span> <progress id="progress-bar" max="100"></progress></div><div id="status" class="assets-status" role="status">Select an asset.</div><div id="details" class="assets-stats" style="padding:12px"></div></section></main>
<input id="file" type="file" accept=".usd,.usda,.usdc,.usdz" hidden><input id="files" type="file" webkitdirectory directory multiple hidden></div>`;
const $ = id => document.getElementById(id);
const renderableStages = verifiedStages();
$('source-mode').textContent = `${local ? 'Local checkout' : 'GitHub'} · ${renderableStages.length} verified renderable stages`;
const categories = [['all','All'], ['lightusd','LightUSD'], ['full_assets','Full assets'], ['test_assets','Test assets'], ['other','Other USD-WG']];
let category = 'all';
let selected = '';
function group(asset) { if (asset.source === 'lightusd') return 'lightusd'; return asset.path.startsWith('full_assets/') ? 'full_assets' : asset.path.startsWith('test_assets/') ? 'test_assets' : 'other'; }
function drawCatalog() {
  $('categories').replaceChildren(...categories.map(([id, label]) => { const button = document.createElement('button'); button.textContent = label; button.className = `cat-btn${id === category ? ' active' : ''}`; button.onclick = () => { category = id; drawCatalog(); }; return button; }));
  const query = $('search').value.toLowerCase().trim();
  const matches = renderableStages.filter(a => (category === 'all' || group(a) === category) && `${a.source}/${a.path}`.toLowerCase().includes(query));
  $('count').textContent = `${matches.length} stages`;
  $('assets').replaceChildren(...matches.map(asset => {
    const button = document.createElement('button'); button.className = 'asset-card' + (selected === `${asset.source}/${asset.path}` ? ' selected' : '');
    button.style.cssText = 'text-align:left;width:100%;flex-direction:column;gap:0;min-width:0;padding:12px;overflow-wrap:anywhere';
    const name = document.createElement('strong'); name.textContent = asset.path.split('/').pop();
    const path = document.createElement('span'); path.className = 'muted'; path.style.cssText = 'display:block;font-size:.72rem;margin-top:5px'; path.textContent = `${asset.source}/${asset.path}`;
    button.append(name, path); button.onclick = () => loadCatalogAsset(asset); return button;
  }));
}
$('search').oninput = drawCatalog; drawCatalog();
const scene = new THREE.Scene(); scene.background = new THREE.Color(0x20242b);
const camera = new THREE.PerspectiveCamera(45, 1, 0.001, 10000); camera.position.set(3, 2, 4);
const renderer = new THREE.WebGLRenderer({ antialias:true }); renderer.setPixelRatio(Math.min(devicePixelRatio, 2)); renderer.outputColorSpace = THREE.SRGBColorSpace; renderer.toneMapping = THREE.ACESFilmicToneMapping;
function updateExposure() { const ev = Number($('exposure').value); renderer.toneMappingExposure = 2 ** ev; $('exposure-value').textContent = `${ev > 0 ? '+' : ''}${ev.toFixed(1)} EV`; }
$('exposure').oninput = updateExposure;
$('exposure-reset').onclick = () => { $('exposure').value = '0.7'; updateExposure(); };
updateExposure();
$('viewport').prepend(renderer.domElement); renderer.domElement.style.cssText = 'width:100%;height:100%;display:block';
const controls = new OrbitControls(camera, renderer.domElement); controls.enableDamping = true;
scene.add(new THREE.HemisphereLight(0xdceaff, 0x505060, 2)); const key = new THREE.DirectionalLight(0xffffff, 2.5); key.position.set(4, 7, 5); scene.add(key);
const world = new THREE.Group(); scene.add(world);
new ResizeObserver(() => { const box = $('viewport'); const w = box.clientWidth, h = box.clientHeight; if (w && h) { renderer.setSize(w, h, false); camera.aspect = w / h; camera.updateProjectionMatrix(); } }).observe($('viewport'));
let mixer = null, actions = [], clips = [], playing = false, duration = 0, activeClip = 0, previousFrame = 0;
renderer.setAnimationLoop(now => {
  const dt = previousFrame ? Math.min((now - previousFrame) / 1000, 0.1) : 0; previousFrame = now;
  if (playing && mixer) { mixer.update(dt); const time = actions[activeClip]?.time || 0; $('scrub').value = duration ? String(time / duration) : '0'; $('time-label').textContent = `${time.toFixed(1)} / ${duration.toFixed(1)}`; }
  controls.update(); renderer.render(scene, camera);
});
$('play').onclick = () => { playing = !playing; $('play').textContent = playing ? 'Pause' : 'Play'; };
$('scrub').oninput = () => { if (!mixer || !actions.length) return; const time = Number($('scrub').value) * duration; for (const action of actions) action.time = Math.min(time, Math.max(0, action.getClip().duration - 1e-6)); mixer.update(0); $('time-label').textContent = `${time.toFixed(1)} / ${duration.toFixed(1)}`; };
let loader, record, textureManager, generation = 0;
let loadQueue = Promise.resolve();
const status = message => { $('status').textContent = message; };
// Keep meaningful diagnostics while suppressing per-mesh/per-animation traces.
const sceneLogger = {log() {}, warn: (...args) => console.warn(...args), error: (...args) => console.error(...args)};
async function ensureLoader() {
  if (!loader) { const instance = new LightUSDLoader(null, {maxMemoryLimitMB:512}); await instance.init({backend:'core', useZstdCompressedWasm:false, useMemory64:false}); LightUSDLoaderUtils.setLightUSD(instance.native_); setMaterialXLightUSD(instance.native_); loader = instance; }
  return loader;
}
function clear() {
  mixer?.stopAllAction(); mixer = null; actions = []; clips = []; playing = false; $('timeline').hidden = true;
  textureManager?.abort?.(); textureManager?.reset?.(); textureManager = null;
  disposeSceneResources(world);
  while (world.children.length) world.remove(world.children[0]);
  const previous = record; record = null;
  if (previous?.textureReady) {
    // Archive bytes are still read by in-flight texture decoders. Abort their
    // manager immediately, then release the adapter once those jobs settle.
    previous.textureReady.then(() => previous.layer?.delete?.(), () => previous.layer?.delete?.());
  } else previous?.layer?.delete?.();
}
function fit() {
  const box = new THREE.Box3().setFromObject(world, true); if (box.isEmpty()) return;
  const center = box.getCenter(new THREE.Vector3()), size = box.getSize(new THREE.Vector3());
  const radius = Math.max(size.length() / 2, 0.01); const halfFov = Math.min(THREE.MathUtils.degToRad(camera.fov / 2), Math.atan(Math.tan(THREE.MathUtils.degToRad(camera.fov / 2)) * camera.aspect)); const distance = radius / Math.sin(halfFov) * 1.2; controls.target.copy(center); camera.position.copy(center).add(new THREE.Vector3(1.5, 1, 2).normalize().multiplyScalar(distance)); camera.near = Math.max(radius / 10000, 0.0001); camera.far = distance + radius * 100; camera.updateProjectionMatrix(); controls.update();
}
$('fit').onclick = fit;
function details(asset, budget, layer, timings) {
  const div = $('details'); div.replaceChildren();
  const text = document.createElement('span'); text.textContent = `${layer.numMeshes?.() ?? '—'} meshes · ${layer.numMaterials?.() ?? '—'} materials · ${budget.label()} fetched`; div.append(text);
  const timing = document.createElement('span'); timing.style.cssText = 'display:block;margin-top:6px'; timing.textContent = `Download ${(timings.download / 1000).toFixed(2)} s · Compose ${(timings.composition / 1000).toFixed(2)} s · Convert ${(timings.conversion / 1000).toFixed(2)} s · Build ${(timings.build / 1000).toFixed(2)} s · Interactive ${(timings.total / 1000).toFixed(2)} s${Number.isFinite(timings.textures) ? ` · Textures ${(timings.textures / 1000).toFixed(2)} s` : ''}`; div.append(timing);
  const conversion = layer.getStats?.()?.timings;
  if (conversion) {
    const detail = document.createElement('span'); detail.style.cssText = 'display:block;margin-top:4px;font-size:.8em;opacity:.75';
    detail.textContent = `Convert: native ${((conversion.nativeBeginMs || 0) / 1000).toFixed(2)} s · scene records ${((conversion.entityCopyMs || 0) / 1000).toFixed(2)} s · meshes ${((conversion.meshCopyMs || 0) / 1000).toFixed(2)} s · animation ${((conversion.animationCopyMs || 0) / 1000).toFixed(2)} s`;
    div.append(detail);
  }
  if (asset) for (const [label, path] of [['Source', asset.path], ['README', asset.readme], ['License', asset.license]]) if (path) { const link = document.createElement('a'); link.href = sourcePage(asset.source, path); link.target = '_blank'; link.rel = 'noopener noreferrer'; link.textContent = label; link.style.marginLeft = '14px'; div.append(link); }
}
function progress(info, token) {
  if (token !== generation) return;
  $('progress').hidden = false; $('progress-label').textContent = info.message || 'Loading…';
  if (Number.isFinite(info.percentage)) $('progress-bar').value = info.percentage;
  else if (info.total > 0) $('progress-bar').value = Math.min(100, info.loaded / info.total * 100);
  else $('progress-bar').removeAttribute('value');
}
async function load(bytes, filename, resolver, budget, asset, token, timings) {
  status(`Initializing LightUSD for ${filename}…`); await new Promise(resolve => requestAnimationFrame(resolve));
  const instance = await ensureLoader();
  const missing = [];
  const next = await composeLayer({loader:instance, bytes, filename, resolver,
    renderOptions: {materialDedup: false, cacheMaterials: true, dedupGeometry: false, batchNodes: !root.dataset.openchess, scopeMeshCopies: true}, onProgress: info => progress(info, token), onStatus: message => { progress({message}, token); if (message.startsWith('Asset missing (skipped):')) missing.push(message.slice('Asset missing (skipped):'.length).trim()); if (token === generation) status(message); }});
  if (token !== generation) { next.layer?.delete?.(); return; }
  status(`Building ${filename}…`);
  let built;
  const buildStart = performance.now();
  const textureStart = performance.now();
  try {
    built = await buildCoreScene(next.layer, {awaitTextures:false, onProgress: info => progress(
      info.currentTexture ? {...info, message:`Loading textures ${info.loaded || 0}/${info.total}`} : info, token)});
  } catch (error) {
    next.layer?.delete?.();
    throw error;
  }
  if (token !== generation) {
    built.textureManager?.abort?.(); built.textureManager?.reset?.(); disposeSceneResources(built.node);
    built.textureReady.then(() => next.layer?.delete?.(), () => next.layer?.delete?.());
    return;
  }
  if (root.dataset.openchess && asset?.path === 'full_assets/OpenChessSet/chess_set.usda') {
    await built.textureReady;
    const pieces = await applyOpenChessPieceMaterials(built.node, resolver, local);
    root.dataset.pieceMaterials = String(pieces.meshes);
    root.dataset.texturedPieceMaterials = String(pieces.texturedMaterials);
  }
  if (token !== generation) { built.textureManager?.abort?.(); built.textureManager?.reset?.(); disposeSceneResources(built.node); built.textureReady.then(() => next.layer?.delete?.(), () => next.layer?.delete?.()); return; }
  clear(); next.textureReady = built.textureReady; record = next; textureManager = built.textureManager;
  const metadata = getUSDSceneMetadata(next.layer);
  world.rotation.set(metadata.fileUpAxis === 'Z' ? -Math.PI / 2 : 0, 0, 0); world.add(built.node); world.updateMatrixWorld(true);
  try {
    const skin = extractSkinnedMeshData(next.layer, {logger:sceneLogger, verbose:false});
    const skel = buildSkeletonDataFromUSD(next.layer, {logger:sceneLogger, hasSkinnedMeshData:skin.hasSkinnedMeshData, useAuthoredRestPose:true});
    const nodeIndexMap = built.nodeIndexMap || buildNodeIndexMap(built.node);
    applyUSDSceneSkinningPipeline({threeNode:built.node, characterGroup:world, helperScene:scene, skeletonDataArray:skel.skeletonDataArray, allSkinnedMeshUSDData:skin.allSkinnedMeshUSDData, skinnedMeshDataByName:skin.skinnedMeshDataByName, usdScene:next.layer, showMesh:true, textureLoadingManager:built.textureManager, logger:sceneLogger});
    const animation = extractUSDSceneAnimations(next.layer, {boneMaps:skel.boneMaps, nodeIndexMap, timeCodesPerSecond:metadata.timeCodesPerSecond, threeRoot:built.node, logger:sceneLogger, verbose:false});
    clips = [...animation.usdAnimations, ...animation.usdNodeAnimations];
    if (clips.length) {
      mixer = new THREE.AnimationMixer(world); mixer.timeScale = metadata.framesPerSecond || 24;
      actions = clips.map(clip => mixer.clipAction(clip)); activeClip = 0; duration = Math.max(...clips.map(clip => clip.duration)); actions.forEach(action => action.play()); mixer.update(0); playing = true;
      $('track-count').textContent = `${clips.length} tracks`; $('scrub').value = '0'; $('play').textContent = 'Pause'; $('timeline').hidden = false;
    }
  } catch (error) { console.warn('Animation setup failed:', error); }
  timings.composition = next.compositionMs; timings.conversion = next.conversionMs; timings.build = performance.now() - buildStart; timings.total = performance.now() - timings.start;
  fit(); $('placeholder').style.display = 'none'; details(asset, budget, next.layer, timings);
  const loadedMessage = `Loaded ${filename}.${next.layer.numMeshes?.() === 0 ? ' No renderable meshes were produced; this may be a non-geometry layer or an unsupported composition.' : ''}${missing.length ? ` Missing assets: ${missing.join(', ')}.` : ''} Drag to orbit, wheel to zoom, right-drag to pan.`;
  status(loadedMessage);
  built.textureReady.then(result => {
    if (token !== generation) return;
    timings.textures = performance.now() - textureStart;
    details(asset, budget, next.layer, timings); $('progress').hidden = true;
    if (result?.failed) status(`${loadedMessage} ${result.failed} texture(s) failed.`);
  }).catch(error => { if (token === generation) { $('progress').hidden = true; status(`${loadedMessage} Texture loading failed: ${error.message}`); } });
}
// The loader shares one WASM module; finish or discard the prior load before
// entering its next composition/build, even when selections arrive quickly.
function queueLoad(bytes, filename, resolver, budget, asset, token, timings) {
  const pending = loadQueue.then(() => token === generation
    ? load(bytes, filename, resolver, budget, asset, token, timings) : undefined);
  loadQueue = pending.catch(() => {});
  return pending;
}
async function loadCatalogAsset(asset) {
  const token = ++generation; const timings = {start:performance.now(), download:0}; selected = `${asset.source}/${asset.path}`; drawCatalog();
  try {
    const url = sourceUrl(asset.source, asset.path, {local}); const budget = new AssetBudget(MAX_ASSET_BYTES);
    const resolver = new HttpAssetResolver(new URL('.', url).href, budget, message => { if (token === generation) status(message); }, info => progress(info, token), {githubRawDependencies:true});
    status(`Fetching ${asset.path}…`); const [, bytes] = await resolver.resolveAsync(url);
    timings.download = performance.now() - timings.start; if (token === generation) await queueLoad(bytes, asset.path.split('/').pop(), resolver, budget, asset, token, timings);
  } catch (error) { if (token === generation) { $('progress').hidden = true; console.error(error); status(`Failed to load ${asset.path}: ${error.message}`); } }
}
async function loadFiles(files) {
  const token = ++generation; const timings = {start:performance.now(), download:0};
  try { const file = chooseRootFile(files), budget = new AssetBudget(MAX_ASSET_BYTES); const resolver = new FileAssetResolver(files, budget); budget.claim(file.webkitRelativePath || file.name, file.size); const bytes = new Uint8Array(await file.arrayBuffer()); timings.download = performance.now() - timings.start; if (token === generation) await queueLoad(bytes, file.name, resolver, budget, null, token, timings); }
  catch (error) { if (token === generation) { $('progress').hidden = true; console.error(error); status(`Failed: ${error.message}`); } }
}
$('open').onclick = () => $('file').click(); $('folder').onclick = () => $('files').click();
for (const id of ['file', 'files']) $(id).onchange = event => { const files = [...event.target.files]; if (files.length) loadFiles(files); event.target.value = ''; };
$('viewport').ondragover = event => event.preventDefault(); $('viewport').ondrop = event => { event.preventDefault(); const files = [...event.dataTransfer.files]; if (files.length) loadFiles(files); };
if (root.dataset.openchess === 'true') {
  const chess = renderableStages.find(item => item.source === 'usd-wg' && item.path === 'full_assets/OpenChessSet/chess_set.usda');
  if (chess) loadCatalogAsset(chess);
  else status('OpenChess is not present in the verified asset catalog.');
}
