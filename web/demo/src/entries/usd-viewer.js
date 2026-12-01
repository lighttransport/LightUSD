import * as THREE from 'three';
import { Timer } from 'three';
import { OrbitControls } from 'three/examples/jsm/controls/OrbitControls.js';
import { HDRLoader } from 'three/examples/jsm/loaders/HDRLoader.js';
import { LightUSDLoader } from 'lightusd/LightUSDLoader.js';
import { LightUSDLoaderUtils } from 'lightusd/LightUSDLoaderUtils.js';
import { buildCoreScene } from '../core-scene.js';
import { setLightUSD as setMaterialXLightUSD } from 'lightusd/LightUSDMaterialX.js';
import { extractSkinnedMeshData } from 'lightusd/USDSceneSkinningData.js';
import { buildSkeletonDataFromUSD } from 'lightusd/USDSkeletonData.js';
import { applyUSDSceneSkinningPipeline } from 'lightusd/USDSceneSkinningPipeline.js';
import { extractUSDSceneAnimations } from 'lightusd/USDSceneAnimationPipeline.js';
import { buildNodeIndexMap } from 'lightusd/USDAnimationConverter.js';
import { getUSDSceneMetadata } from 'lightusd/USDSceneMetadata.js';
import {
  AssetBudget, FileAssetResolver, HttpAssetResolver, chooseRootFile, composeLayer,
  formatBytes, viewerAssetLimit
} from '../online-usd-viewer.js';
import { applyUSDMaterialFeatures } from '../usd-material-features.js';
import { sourceUrl } from '../usd-assets-source.js';
import { applyOpenChessPieceMaterials } from '../openchess-piece-materials.js';
import { cacheViewerTransforms, createClipTransformController } from '../viewer-transform-cache.js';
import { batchViewerPointInstances } from '../viewer-point-instances.js';
import { batchViewerStaticMeshes } from '../viewer-static-batches.js';
import { computeViewerBounds, createViewerBoundsSampler } from '../viewer-bounds.js';
import { disposeSceneResources } from '../scene-disposal.js';
import { formatLoadTimings, formatConversionTimings, createFrameDiagnostics } from '../viewer-diagnostics.js';
import { createSceneIndex, identityFromIntersection, selectionBounds } from '../viewer-scene-inspector.js';
import { composeInWorker } from '../viewer-worker-client.js';
import { createPurposeFilter } from '../viewer-purpose.js';
import { inspectRootVariants } from '../viewer-variants.js';
import { classifyShadowAnimations } from '../viewer-shadow-animation.js';
import { sampleAnimationBounds } from '../viewer-animation-bounds.js';

// Three.js r183 provides the ACES 1.x-era filmic approximation but not the
// ACES 2 rendering transform. Reuse the compact WebGL approximation from the
// OpenChess demo: a modern shoulder plus highlight chroma compression.
const ACES2_APPROX_GLSL = `
vec3 CustomToneMapping( vec3 color ) {
  color = max( color * toneMappingExposure, vec3( 0.0 ) );
  float peak = max( max( color.r, color.g ), color.b );
  float chromaCompression = 1.0 / ( 1.0 + 0.18 * peak * peak );
  float luminance = dot( color, vec3( 0.2126, 0.7152, 0.0722 ) );
  color = mix( vec3( luminance ), color, chromaCompression );
  color = ( color * ( 2.51 * color + 0.03 ) ) /
          ( color * ( 2.43 * color + 0.59 ) + 0.14 );
  return clamp( color, 0.0, 1.0 );
}`;
THREE.ShaderChunk.tonemapping_pars_fragment = THREE.ShaderChunk.tonemapping_pars_fragment
  .replace('vec3 CustomToneMapping( vec3 color ) { return color; }', ACES2_APPROX_GLSL);

const TONE_MAPS = {
  aces2: THREE.CustomToneMapping,
  aces1: THREE.ACESFilmicToneMapping,
  srgb: THREE.NoToneMapping,
  raw: THREE.NoToneMapping
};

const sampleUrl = path => sourceUrl('usd-wg', path, {local: __LIGHTUSD_ASSETS_LOCAL__});
const REMOTE_SAMPLES = [
  ['Choose a usd-assets sample…', ''],
  ['Cesium Man (animated USDZ)', sampleUrl('test_assets/USDZ/CesiumMan/CesiumMan.usdz')],
  ['Teapot (payload + UsdPreviewSurface)', sampleUrl('full_assets/Teapot/Teapot.usd')],
  ['OpenChessSet (MaterialX)', sampleUrl('full_assets/OpenChessSet/chess_set.usda')],
  ['Damaged Helmet (GitHub API)', sampleUrl('test_assets/USDZ/DamagedHelmet/DamagedHelmet.usdz')]
];

const root = document.getElementById('demo-root');
root.innerHTML = `
<div class="demo-shell">
  <header class="demo-toolbar"><div><a class="demo-back" href="./">Demos</a><h1>Online USD Viewer</h1>
    <p>Drop a USD file or folder. References and payloads load together.</p></div>
    <div class="demo-actions"><button id="open-btn">Open USD</button><button id="folder-btn">Open Folder</button><button id="reload-btn">Reload</button><button id="clear-btn">Clear</button><button id="fit-btn">Fit</button><button id="save-image">Save PNG</button><button id="save-view">Save view</button></div>
  </header>
  <main class="demo-main"><section class="viewport-wrap"><div id="viewport" class="viewport"></div><div id="drop-zone" class="drop-hint">Drop USD, USDZ, or a folder here</div><div id="status" class="status">Choose a USD file, folder, or URL below.</div><div id="fetch-progress" role="status" aria-live="polite" style="display:none;position:absolute;left:18px;right:18px;bottom:18px;padding:8px 10px;background:rgba(10,12,18,.86);border:1px solid rgba(148,163,184,.25);border-radius:6px"><div id="fetch-progress-label" style="font-size:.76rem;color:#cbd5e1;margin-bottom:5px">Fetching asset…</div><div style="height:5px;background:#263244;border-radius:4px;overflow:hidden"><div id="fetch-progress-fill" role="progressbar" aria-label="Loading progress" style="height:100%;width:0;background:#38bdf8;transition:width .12s ease"></div></div></div>
    <div id="timeline" class="timeline-bar" hidden><button id="play-btn">Play</button><label>Clip <select id="clip-select"></select></label><label>Speed <select id="speed-select"><option>0.25</option><option>0.5</option><option selected>1</option><option>2</option><option>4</option></select>×</label><input id="scrub" type="range" min="0" max="1" step="0.001" value="0"><span class="muted">F current · A all</span></div>
  </section><aside class="info-panel" style="overflow:auto"><h2>Source</h2><select id="sample-select" style="width:100%">${REMOTE_SAMPLES.map(([label, url]) => `<option value="${url}">${label}</option>`).join('')}</select><input id="url-input" placeholder="https://…/scene.usd" style="width:100%;box-sizing:border-box;margin-top:8px"><button id="url-btn" style="margin-top:8px">Load URL</button><p id="source-note" class="muted">GitHub-hosted assets use the GitHub Contents API. Other hosts still need CORS; 403/429 responses are shown here.</p>
    <h2>Shading</h2><p class="muted">Authored material networks are selected automatically.</p><label style="display:block;margin-top:8px;font-size:.8rem;color:#cbd5e1">Environment<select id="environment-select" style="width:100%;margin-top:4px"><option value="goegap">Goegap HDRI (default)</option><option value="sunsky">Synthetic Sun / Sky</option><option value="furnace">White Furnace</option></select></label><label id="dome-environment-control" hidden style="align-items:center;gap:7px;margin-top:8px;font-size:.8rem;color:#cbd5e1"><input id="use-dome-environment" type="checkbox" checked> Use USD DomeLight environment</label><label style="display:block;margin-top:8px;font-size:.8rem;color:#cbd5e1">Rotation <span id="environment-rotation-value">0°</span><input id="environment-rotation" type="range" min="-180" max="180" step="1" value="0" style="width:100%"></label><label style="display:block;margin-top:8px;font-size:.8rem;color:#cbd5e1">Lighting intensity <span id="environment-intensity-value">1.00</span><input id="environment-intensity" type="range" min="0" max="4" step="0.05" value="1" style="width:100%"></label><label style="display:block;margin-top:8px;font-size:.8rem;color:#cbd5e1">Background intensity <span id="background-intensity-value">1.00</span><input id="background-intensity" type="range" min="0" max="2" step="0.05" value="1" style="width:100%"></label><label style="display:block;margin-top:8px;font-size:.8rem;color:#cbd5e1">Background blur <span id="background-blur-value">0.00</span><input id="background-blur" type="range" min="0" max="1" step="0.01" value="0" style="width:100%"></label><label style="display:flex;align-items:center;gap:7px;margin-top:8px;font-size:.8rem;color:#cbd5e1"><input id="background-visible" type="checkbox" checked> Show background</label><label style="display:flex;align-items:center;gap:7px;margin-top:6px;font-size:.8rem;color:#cbd5e1"><input id="ground-visible" type="checkbox"> Show ground plane</label><label style="display:flex;align-items:center;gap:7px;margin-top:6px;font-size:.8rem;color:#cbd5e1"><input id="environment-shadow" type="checkbox" checked> Soft contact shadow</label><label style="display:block;margin-top:8px;font-size:.8rem;color:#cbd5e1">AOV<select id="aov-select" style="width:100%;margin-top:4px"><option value="beauty">Beauty</option><option value="baseColor">Base Color</option><option value="normal">Normal</option><option value="roughness">Roughness</option><option value="metalness">Metalness</option><option value="occlusion">Ambient Occlusion</option><option value="emission">Emission</option><option value="opacity">Opacity</option></select></label><label style="display:block;margin-top:8px;font-size:.8rem;color:#cbd5e1">Display transform<select id="tone-map-select" style="width:100%;margin-top:4px"><option value="aces2">ACES 2.0 (approx)</option><option value="aces1">ACES 1.x Filmic</option><option value="srgb">sRGB</option><option value="raw">RAW (linear)</option></select></label><label style="display:block;margin-top:8px;font-size:.8rem;color:#cbd5e1">Exposure <span id="exposure-value">0.0 EV</span><input id="exposure" type="range" min="-4" max="4" step="0.1" value="0" style="width:100%"></label>
    <h2>Scene</h2><dl><dt>Source</dt><dd id="stat-source">—</dd><dt>Budget</dt><dd id="stat-budget">—</dd><dt>Meshes</dt><dd id="stat-meshes">—</dd><dt>Materials</dt><dd id="stat-materials">—</dd><dt>Textures</dt><dd id="stat-textures">—</dd><dt>Animations</dt><dd id="stat-anims">—</dd><dt>Playback FPS</dt><dd id="stat-fps">—</dd><dt>Composition</dt><dd id="stat-compose">—</dd></dl>
    <details id="scene-panel"><summary>Scene tree</summary><p class="muted">Select a prim in the tree or click it in the viewport.</p><input id="scene-filter" type="search" placeholder="Filter prim paths" aria-label="Filter prim paths" style="width:100%"><div id="scene-tree" style="max-height:22rem;overflow:auto"></div><div id="prim-details" class="muted">No prim selected.</div><pre id="material-details" class="muted" style="white-space:pre-wrap;overflow-wrap:anywhere"></pre><button id="frame-selection" type="button">Frame selected</button><button id="toggle-prim" type="button">Hide selected</button><button id="clear-selection" type="button">Clear selection</button><p><label><input type="checkbox" data-purpose="default" checked> Default</label> <label><input type="checkbox" data-purpose="render" checked> Render</label> <label><input type="checkbox" data-purpose="proxy" checked> Proxy</label> <label><input type="checkbox" data-purpose="guide"> Guide</label></p><label>Authored camera <select id="authored-camera"><option value="">Free camera</option></select></label><p class="muted">Selecting a camera copies its current view.</p></details>
    <details id="variant-panel"><summary>Variants</summary><p class="muted">Find choices in the composed scene. Choices in unselected branches appear after selecting their parent.</p><button id="discover-variants" type="button">Find variants</button><div id="variant-options"></div></details><details id="diagnostics-panel"><summary>Load diagnostics</summary><p id="load-warnings" class="muted" style="white-space:pre-wrap;overflow-wrap:anywhere">No scene loaded.</p></details>
    <details id="performance-panel"><summary>Performance</summary><p id="load-timings" class="muted">Load a scene to see timings.</p><p id="conversion-timings" class="muted"></p><p id="build-timings" class="muted"></p><p id="frame-timings" class="muted">CPU frame timings appear during interaction or playback.</p><p class="muted">Render submission is CPU time; GPU execution may continue afterward.</p><label>Pixel ratio <select id="pixel-ratio"><option value="auto">Auto (up to 2)</option><option value="0.5">0.5</option><option value="1">1</option><option value="1.5">1.5</option><option value="2">2</option></select></label><label> Shadow quality <select id="shadow-quality"><option value="0">Off</option><option value="512">Low</option><option value="1024">Medium</option><option value="2048" selected>High</option></select></label><label style="display:block">Texture decode concurrency (next load) <select id="texture-concurrency"><option value="0">Auto</option><option value="1">1</option><option value="2">2</option><option value="4">4</option></select></label><label style="display:block"><input id="material-dedup" type="checkbox" checked> Deduplicate materials (next load)</label><label style="display:block"><input id="multi-draw" type="checkbox"> Multi-draw batching (next load)</label><label style="display:block"><input id="batch-culling" type="checkbox" checked> Cull objects inside batches (next load)</label><label style="display:block">Local USDZ loading (next load) <select id="usdz-memory"><option value="auto">Auto</option><option value="range">Read file ranges</option><option value="buffered">Read full file</option></select></label><label style="display:block"><input id="worker-load" type="checkbox"> Load in worker (experimental)</label></details>
  </aside></main><dialog id="load-error-dialog" aria-labelledby="load-error-title"><h2 id="load-error-title">USD input limit exceeded</h2><p id="load-error-message"></p><form method="dialog"><button>Close</button></form></dialog><input id="file-input" type="file" accept=".usd,.usda,.usdc,.usdz" hidden><input id="folder-input" type="file" webkitdirectory directory multiple hidden>
</div>`;

const $ = (id) => document.getElementById(id);
const sidebar = root.querySelector('.info-panel');
const shadingHeading = [...sidebar.querySelectorAll('h2')].find(heading => heading.textContent === 'Shading');
for (const id of ['scene-panel', 'variant-panel', 'diagnostics-panel', 'performance-panel']) sidebar.insertBefore($(id), shadingHeading);
const sceneLogger = { log() {}, warn: (...args) => console.warn(...args), error: (...args) => console.error(...args) };
const viewport = $('viewport');
const scene = new THREE.Scene(); scene.matrixAutoUpdate = false; scene.updateMatrix(); scene.background = new THREE.Color(0x0e0e10);
const camera = new THREE.PerspectiveCamera(45, 1, 0.01, 200); camera.position.set(3, 2.5, 4);
const renderer = new THREE.WebGLRenderer({ antialias: true }); renderer.setPixelRatio(Math.min(devicePixelRatio, 2)); renderer.outputColorSpace = THREE.SRGBColorSpace; renderer.toneMapping = THREE.CustomToneMapping; renderer.shadowMap.enabled = true; renderer.shadowMap.type = THREE.PCFShadowMap; viewport.appendChild(renderer.domElement);
const pmremGenerator = new THREE.PMREMGenerator(renderer);
let renderNeeded = true, renderFrame = null;
function invalidateRender() {
  renderNeeded = true;
  if (renderFrame === null) renderFrame = requestAnimationFrame(animate);
}
const controls = new OrbitControls(camera, renderer.domElement); controls.enableDamping = true;
controls.addEventListener('change', invalidateRender);
renderer.domElement.addEventListener('webglcontextrestored', invalidateRender);
document.addEventListener('visibilitychange', () => { if (!document.hidden) invalidateRender(); });
// UI changes can affect camera, lighting, display transforms, or animation.
for (const type of ['click', 'input', 'change']) root.addEventListener(type, invalidateRender);
// Keep helper lights restrained: the PMREM environment is the primary source
// for PreviewSurface specular. Strong unfiltered lights wash out roughness-mip
// differences and make rough surfaces look polished.
// PMREM already supplies diffuse ambient light. Keep only a very faint fill;
// a stronger hemisphere light flattens curved surfaces and normal-map detail.
scene.add(new THREE.HemisphereLight(0xdde8f6, 0x24272c, 0.05)); const key = new THREE.DirectionalLight(0xffffff, 1.1); key.position.set(4, 6, 5); key.castShadow = true; key.shadow.autoUpdate = false; key.shadow.needsUpdate = true; key.shadow.mapSize.set(2048, 2048); key.shadow.bias = -0.00015; key.shadow.normalBias = 0.025; key.shadow.radius = 5; key.shadow.blurSamples = 16; scene.add(key); scene.add(key.target);
const grid = new THREE.GridHelper(10, 20, 0x44444a, 0x26262b); grid.visible = false; scene.add(grid);
const groundPlane = new THREE.Mesh(new THREE.PlaneGeometry(1, 1), new THREE.MeshStandardMaterial({ color: 0x30343b, metalness: 0, roughness: 0.92 })); groundPlane.name = 'ViewerGroundPlane'; groundPlane.rotation.x = -Math.PI / 2; groundPlane.receiveShadow = true; groundPlane.visible = false; groundPlane.renderOrder = -1; scene.add(groundPlane);
const world = new THREE.Group(); world.matrixAutoUpdate = false; world.updateMatrix(); scene.add(world);
$('pixel-ratio').onchange = event => {
  const ratio = event.target.value === 'auto' ? Math.min(devicePixelRatio, 2) : Number(event.target.value);
  renderer.setPixelRatio(ratio); invalidateRender();
};
$('shadow-quality').onchange = event => {
  const size = Number(event.target.value), enabled = size > 0;
  if (renderer.shadowMap.enabled !== enabled) {
    renderer.shadowMap.enabled = enabled;
    world.traverse(object => { for (const material of (Array.isArray(object.material) ? object.material : [object.material])) if (material) material.needsUpdate = true; });
  }
  if (enabled && key.shadow.mapSize.x !== size) {
    key.shadow.map?.dispose(); key.shadow.map = null; key.shadow.mapSize.set(size, size);
  }
  key.shadow.needsUpdate = true; invalidateRender();
};

const state = { loader: null, record: null, resolver: null, budget: null, sourceName: '', environmentPreset: 'goegap', environmentRotation: 0, environmentIntensity: 1, backgroundIntensity: 1, backgroundBlur: 0, backgroundVisible: true, groundVisible: false, environmentShadow: true, aov: 'beauty', toneMap: 'aces2', exposureEV: 0, generation: 0, mixer: null, actions: [], clips: [], clipTransformController: null, shadowClipDirty: [], preparingAnimation: false, playing: false, duration: 0, animationFPS: 24, playbackSpeed: 1, textureManager: null, domeEnvironment: null, useDomeEnvironment: true, activeEnvironment: null, animationBounds: null, framingBounds: null, loadProgressInterval: 0 };
const frameDiagnostics = createFrameDiagnostics();
let loadTimings = null;
let activeLoad = null;
let sourceContext = null;
let loadQueue = Promise.resolve();
function queueLoad(...args) {
  const pending = loadQueue.then(() => loadBytes(...args));
  loadQueue = pending.catch(() => {});
  return pending;
}
async function reloadSource(stage = 'Reloading scene') {
  const source = sourceContext;
  if (!source) { status('Load a scene first.'); return; }
  const token = ++state.generation; activeLoad?.abort(); activeLoad = new AbortController();
  loadTimings = {start:performance.now(), download:0}; beginProgress(stage);
  try { await retireScene({preserveSource:true}); if (token === state.generation) { source.resolver.signal = activeLoad.signal; await queueLoad(source.bytes, source.filename, source.resolver, source.budget, source.label, token); } }
  catch (error) { if (token === state.generation) { reportLoadError(error); } }
}
let sceneIndex = createSceneIndex(null), selectedIdentity = null;
let purposeFilter = null;
const expandedPaths = new Set();
const hiddenPaths = new Set();
const raycaster = new THREE.Raycaster(), pointer = new THREE.Vector2();
const selectionOutline = new THREE.Box3Helper(new THREE.Box3(), 0x38bdf8);
selectionOutline.visible = false; selectionOutline.material.depthTest = false; selectionOutline.renderOrder = 1000; scene.add(selectionOutline);
let lastSelectionUpdate = 0;
let pointerDown = null;
function updateSelectionHighlight() {
  const box = selectionBounds(world, selectedIdentity);
  selectionOutline.visible = !box.isEmpty();
  if (selectionOutline.visible) selectionOutline.box.copy(box);
}
function showSceneTree() {
  const container = $('scene-tree'); container.replaceChildren();
  const query = $('scene-filter').value.trim().toLowerCase();
  const visible = query ? new Set() : null;
  let truncated = false;
  if (visible) {
    let matches = 0;
    for (const path of sceneIndex.byPath.keys()) {
      if (!path.toLowerCase().includes(query)) continue;
      if (++matches > 500) { truncated = true; break; }
      for (let current = path; current; current = current.slice(0, current.lastIndexOf('/'))) visible.add(current);
    }
  }
  const stack = sceneIndex.roots.slice().reverse().map(entry => ({entry, depth:0}));
  let rows = 0;
  while (stack.length && rows < 1000) {
    const {entry, depth} = stack.pop();
    if (visible && !visible.has(entry.path)) continue;
    const row = document.createElement('div'); row.style.cssText = `display:flex;align-items:center;padding-left:${depth * 12}px`;
    if (entry.children.length) {
      const toggle = document.createElement('button'); toggle.type = 'button'; toggle.textContent = expandedPaths.has(entry.path) || query ? '▾' : '▸';
      toggle.setAttribute('aria-label', `Toggle ${entry.path}`); toggle.onclick = () => { if (expandedPaths.has(entry.path)) expandedPaths.delete(entry.path); else expandedPaths.add(entry.path); showSceneTree(); }; row.append(toggle);
    }
    const button = document.createElement('button'); button.type = 'button'; button.textContent = `${entry.name} (${entry.type})`;
    button.title = entry.path; button.dataset.primPath = entry.path; button.setAttribute('aria-pressed', String(selectedIdentity?.path === entry.path));
    button.onclick = () => selectPrim({path:entry.path}); row.append(button); container.append(row); rows++;
    if (expandedPaths.has(entry.path) || query) for (let i = entry.children.length - 1; i >= 0; i--) stack.push({entry:entry.children[i], depth:depth + 1});
  }
  if (stack.length || truncated) { const message = document.createElement('p'); message.textContent = 'Showing a subset; refine the path filter to find more prims.'; container.append(message); }
}
function selectPrim(identity) {
  selectedIdentity = identity;
  const entry = identity && sceneIndex.byPath.get(identity.path);
  const textures = entry ? Object.entries(entry.texturePaths || {}).filter(([, path]) => path).map(([slot, path]) => `${slot}: ${path}`).join(', ') : '';
  $('prim-details').textContent = identity ? `${identity.path}${entry ? ` · ${entry.type} · ${entry.visible === null ? 'visibility unavailable' : entry.visible ? 'visible' : 'hidden'}${entry.purpose ? ` · purpose ${entry.purpose}` : ''}${Number.isFinite(entry.materialId) && entry.materialId >= 0 ? ` · material ${entry.materialId}` : ''}${entry.uvSets?.length ? ` · UV ${entry.uvSets.join(', ')}` : ''}` : ''}${Number.isFinite(identity.instanceIndex) ? ` · instance ${identity.instanceIndex} (visibility applies to the instancer)` : ''}${identity.prototypePath ? ` · prototype ${identity.prototypePath}` : ''}${textures ? ` · textures ${textures}` : ''}` : 'No prim selected.';
  const lines = [];
  if (entry?.localMatrix?.length === 16) lines.push(`Local transform: ${Array.from(entry.localMatrix, value => Number(value).toPrecision(4)).join(' ')}`);
  if (entry?.material) {
    for (const [name, value] of Object.entries(entry.material)) {
      if (value === null || ['string','number','boolean'].includes(typeof value)) lines.push(`${name}: ${value}`);
      else if (Array.isArray(value) && value.length <= 4 && value.every(item => typeof item === 'number')) lines.push(`${name}: ${value.join(', ')}`);
    }
  }
  $('material-details').textContent = lines.join('\n');
  $('toggle-prim').disabled = !identity?.path;
  $('toggle-prim').textContent = hiddenPaths.has(identity?.path) ? 'Show selected' : 'Hide selected';
  for (const button of $('scene-tree').querySelectorAll('[data-prim-path]')) button.setAttribute('aria-pressed', String(button.dataset.primPath === identity?.path));
  updateSelectionHighlight();
  invalidateRender();
}
function installSceneIndex(layer, primInfo) {
  sceneIndex = createSceneIndex(layer, primInfo); expandedPaths.clear(); hiddenPaths.clear();
  for (const entry of sceneIndex.roots) expandedPaths.add(entry.path);
  selectPrim(null); showSceneTree();
}
$('scene-filter').oninput = showSceneTree;
$('clear-selection').onclick = () => selectPrim(null);
$('toggle-prim').onclick = () => {
  const path = selectedIdentity?.path; if (!path) return;
  if (hiddenPaths.has(path)) hiddenPaths.delete(path); else hiddenPaths.add(path);
  applyPurposeFilter(); selectPrim(selectedIdentity);
};
$('discover-variants').onclick = async () => {
  const source = sourceContext, token = state.generation;
  if (!source) { $('variant-options').textContent = 'Load a scene first.'; return; }
  if (progressState) { $('variant-options').textContent = 'Wait for the current load to finish.'; return; }
  $('discover-variants').disabled = true; $('variant-options').textContent = 'Inspecting root layer…';
  try {
    const loader = await ensureLoader();
    const sourceURI = source.resolver instanceof HttpAssetResolver ? source.label : source.filename;
    const variants = source.variants?.sets || await inspectRootVariants(loader.native_, source.bytes, sourceURI, source.sourceLayers);
    if (token !== state.generation || source !== sourceContext) return;
    $('variant-options').replaceChildren();
    if (!variants.length) $('variant-options').textContent = 'No variants found in the composed scene.';
    if (source.variants?.truncated) $('variant-options').textContent = 'The variant list was truncated. ';
    for (const variant of variants) {
      const key = `${variant.primPath}{${variant.setName}}`;
      const label = document.createElement('label'); label.style.display = 'block'; label.textContent = `${variant.primPath} · ${variant.setName} `;
      const select = document.createElement('select'); select.dataset.variantKey = key;
      for (const value of variant.variants || []) select.add(new Option(value, value));
      select.value = source.variantOverrides[key] ?? variant.selected ?? '';
      select.onchange = async () => {
        source.variantOverrides[key] = select.value;
        await reloadSource('Recomposing variant');
      };
      label.append(select); $('variant-options').append(label);
    }
  } catch (error) { if (token === state.generation) $('variant-options').textContent = `Variant inspection failed: ${error.message}`; }
  finally { $('discover-variants').disabled = false; }
};
function applyPurposeFilter() {
  const enabled = new Set([...root.querySelectorAll('[data-purpose]:checked')].map(input => input.dataset.purpose));
  purposeFilter?.(enabled, hiddenPaths); key.shadow.needsUpdate = true;
  if (selectedIdentity) updateSelectionHighlight(); invalidateRender();
}
for (const input of root.querySelectorAll('[data-purpose]')) input.addEventListener('change', applyPurposeFilter);
$('authored-camera').onchange = event => {
  const index = Number(event.target.value);
  if (!event.target.value) { camera.fov = 45; camera.updateProjectionMatrix(); invalidateRender(); return; }
  const record = state.record?.layer?.cameras?.[index];
  let node = null; world.traverse(object => { if (object.userData['primMeta.absPath'] === record?.primPath) node = object; });
  if (!record || !node || record.type !== 'perspective' || !(record.fovY > 0)) { status('This authored camera is unavailable or not perspective.'); return; }
  world.updateMatrixWorld(true);
  const scale = new THREE.Vector3(); node.matrixWorld.decompose(camera.position, camera.quaternion, scale);
  camera.fov = THREE.MathUtils.radToDeg(record.fovY);
  if (record.nearClip > 0 && record.farClip > record.nearClip) { camera.near = record.nearClip; camera.far = record.farClip; }
  camera.updateProjectionMatrix();
  const direction = new THREE.Vector3(0, 0, -1).applyQuaternion(camera.quaternion);
  controls.target.copy(camera.position).add(direction); controls.update(); invalidateRender();
};
$('frame-selection').onclick = () => {
  const box = selectionBounds(world, selectedIdentity);
  if (box.isEmpty()) return;
  const center = box.getCenter(new THREE.Vector3()), radius = Math.max(box.getSize(new THREE.Vector3()).length() * 0.5, 0.01);
  const direction = camera.position.clone().sub(controls.target).normalize();
  camera.position.copy(center).addScaledVector(direction, radius / Math.sin(THREE.MathUtils.degToRad(camera.fov / 2)) * 1.2);
  controls.target.copy(center); controls.update(); invalidateRender();
};
renderer.domElement.addEventListener('pointerdown', event => { pointerDown = {x:event.clientX, y:event.clientY, button:event.button}; });
renderer.domElement.addEventListener('pointerup', event => {
  if (!pointerDown || pointerDown.button !== 0 || Math.hypot(event.clientX - pointerDown.x, event.clientY - pointerDown.y) > 4) { pointerDown = null; return; }
  pointerDown = null; const rect = renderer.domElement.getBoundingClientRect();
  pointer.set((event.clientX - rect.left) / rect.width * 2 - 1, -(event.clientY - rect.top) / rect.height * 2 + 1);
  raycaster.setFromCamera(pointer, camera);
  const hit = raycaster.intersectObject(world, true)[0];
  selectPrim(identityFromIntersection(hit));
});
function showTimings(layer) {
  $('load-timings').textContent = formatLoadTimings(loadTimings);
  const detail = formatConversionTimings(layer?.getStats?.()?.timings);
  $('conversion-timings').textContent = detail ? `Convert: ${detail}` : '';
  $('build-timings').textContent = loadTimings?.buildDetail ? `Build: ${Object.entries(loadTimings.buildDetail).map(([key, value]) => `${key} ${(value / 1000).toFixed(2)} s`).join(' · ')}` : '';
}
function status(message) { $('status').textContent = message; }
let progressState = null;
let profilingEnabled = false;
let lastProfileStage = '';
let profileFrameCount = 0;
function profileMarker(name) {
  if (profilingEnabled) console.timeStamp(`LightUSD: ${name}`);
}
function renderProgress() {
  const box = $('fetch-progress'), fill = $('fetch-progress-fill'), label = $('fetch-progress-label');
  if (!progressState) { box.style.display = 'none'; return; }
  const { stage, detail, loaded, total, percentage, started } = progressState;
  const elapsed = Math.floor((performance.now() - started) / 1000);
  const percent = Number.isFinite(percentage) ? Math.max(0, Math.min(100, percentage))
    : total > 0 ? Math.max(0, Math.min(100, loaded / total * 100)) : null;
  box.style.display = 'block';
  fill.style.width = percent === null ? '35%' : `${percent}%`;
  fill.style.opacity = percent === null ? '.65' : '1';
  fill.classList.toggle('indeterminate', percent === null);
  if (percent === null) fill.removeAttribute('aria-valuenow');
  else fill.setAttribute('aria-valuenow', String(Math.round(percent)));
  const amount = total > 0 && (stage === 'Downloading' || stage === 'Reading file') ? ` — ${formatBytes(loaded)} / ${formatBytes(total)}` : '';
  label.textContent = `${stage}${detail ? `: ${detail}` : ''}${amount}${percent === null ? '' : ` · ${Math.round(percent)}%`} · ${elapsed}s`;
}
function beginProgress(stage) {
  if ($('load-error-dialog').open) $('load-error-dialog').close();
  endProgress();
  $('timeline').hidden = true;
  lastProfileStage = '';
  profileMarker('load start');
  progressState = {stage, detail:'', loaded:0, total:0, percentage:null, started:performance.now()};
  renderProgress();
  state.loadProgressInterval = window.setInterval(renderProgress, 1000);
}
function setProgress(stage, detail = '', info = {}) {
  if (!progressState) return;
  if (stage !== lastProfileStage) { profileMarker(`load ${stage}`); lastProfileStage = stage; }
  Object.assign(progressState, {stage, detail, loaded:Number(info.loaded) || 0,
    total:Number(info.total) || 0, percentage:Number.isFinite(info.percentage) ? info.percentage : null});
  renderProgress();
}
function endProgress() {
  if (progressState) profileMarker('load end');
  clearInterval(state.loadProgressInterval);
  state.loadProgressInterval = 0;
  progressState = null;
  renderProgress();
  $('timeline').hidden = !state.clips.length;
}
function reportLoadError(error) {
  status(`Failed: ${error.message}`);
  if (error?.code === 'ASSET_BUDGET_EXCEEDED') {
    $('load-error-message').textContent = error.message;
    if (!$('load-error-dialog').open) $('load-error-dialog').showModal();
  }
  endProgress();
}
function fetchProgress(info) {
  if (!info) return;
  setProgress('Downloading', info.assetPath || 'asset', info);
}
function stat(id, value) { $(id).textContent = value; }
function updateStats(layer, composition = 'references') {
  stat('stat-source', state.sourceName || '—'); stat('stat-budget', state.budget?.label() || '—'); stat('stat-compose', composition);
  stat('stat-meshes', layer?.numMeshes?.() ?? '—'); stat('stat-materials', layer?.numMaterials?.() ?? '—'); stat('stat-textures', layer?.numTextures?.() ?? '—'); stat('stat-anims', state.clips.length || 0);
}
let loaderPromise = null;
async function ensureLoader() {
  if (state.loader) return state.loader;
  if (!loaderPromise) {
    status('Initializing LightUSD…');
    loaderPromise = (async () => {
      const loader = new LightUSDLoader(null, { maxMemoryLimitMB: 512 });
      await loader.init({ backend: 'core', useZstdCompressedWasm: false, useMemory64: false });
      LightUSDLoaderUtils.setLightUSD(loader.native_); setMaterialXLightUSD(loader.native_); loader.setMaxMemoryLimitMB?.(512);
      state.loader = loader;
      return loader;
    })().catch(error => { loaderPromise = null; throw error; });
  }
  return loaderPromise;
}
function clearWorld() {
  invalidateRender();
  key.shadow.needsUpdate = true;
  state.textureManager?.abort?.(); state.textureManager?.reset?.(); state.textureManager = null;
  state.mixer?.stopAllAction?.(); state.mixer = null; state.actions = []; state.clips = []; state.shadowClipDirty = []; state.clipTransformController = null; state.duration = 0; state.playing = false; state.animationBounds = null; state.framingBounds = null; $('timeline').hidden = true; $('play-btn').textContent = 'Play'; $('scrub').value = '0';
  disposeSceneResources(world, {preserveTextures:[scene.environment, scene.background, state.activeEnvironment?.texture, state.activeEnvironment?.sourceTexture]});
  while (world.children.length) world.remove(world.children[0]);
  purposeFilter = null; $('authored-camera').replaceChildren(new Option('Free camera', ''));
  installSceneIndex(null);
}
function disposeRecord(record) {
  if (!record) return Promise.resolve();
  if (record.disposing) return record.disposing;
  const finish = () => record.layer?.delete?.();
  if (record.building) record.disposing = record.building.then(result => result?.textureReady, () => null).then(finish, finish);
  else if (record.textureReady) record.disposing = record.textureReady.then(finish, finish);
  else { finish(); record.disposing = Promise.resolve(); }
  return record.disposing;
}
let retiredScene = Promise.resolve();
function retireScene({preserveSource = false} = {}) {
  const record = state.record, resolver = state.resolver, pending = loadQueue;
  clearWorld();
  releaseDomeEnvironment();
  state.record = null; state.resolver = null; state.budget = null; state.sourceName = '';
  if (!preserveSource) { sourceContext = null; $('variant-options').replaceChildren(); }
  const released = disposeRecord(record);
  retiredScene = Promise.allSettled([retiredScene, pending, released]).then(() => {
    if (!preserveSource) resolver?.clearCache?.();
  });
  return retiredScene;
}
function releaseDomeEnvironment() {
  const dome = state.domeEnvironment;
  state.domeEnvironment = null;
  $('dome-environment-control').hidden = true;
  if (!dome) return;
  if (state.activeEnvironment === dome) activateEnvironment(null);
  dome.sourceTexture?.dispose?.();
  dome.texture?.dispose?.();
  void selectEnvironment(state.environmentPreset);
}
function resetViewer() {
  state.generation++;
  activeLoad?.abort(); activeLoad = null;
  sourceContext = null; $('variant-options').replaceChildren();
  clearWorld();
  releaseDomeEnvironment();
  disposeRecord(state.record);
  state.resolver?.clearCache?.();
  state.record = null; state.resolver = null; state.budget = null; state.sourceName = '';
  state.animationFPS = 24; state.playbackSpeed = 1;
  $('speed-select').value = '1'; $('sample-select').value = ''; $('url-input').value = '';
  for (const id of ['stat-source', 'stat-budget', 'stat-meshes', 'stat-materials', 'stat-textures', 'stat-anims', 'stat-fps', 'stat-compose']) stat(id, '—');
  endProgress();
  loadTimings = null; frameDiagnostics.reset();
  $('load-timings').textContent = 'Load a scene to see timings.'; $('conversion-timings').textContent = ''; $('build-timings').textContent = '';
  $('frame-timings').textContent = 'CPU frame timings appear during interaction or playback.';
  $('load-warnings').textContent = 'No scene loaded.';
  status('Scene cleared. Choose a USD file, folder, or URL.');
}
function currentSceneBounds() {
  return computeViewerBounds(world);
}
function animatedSceneBounds(useCachedStaticBounds = false) {
  if (!state.mixer || !state.actions.length) return currentSceneBounds();
  if (state.animationBounds) return state.animationBounds.clone();
  const snapshots = state.actions.map((action) => ({
    time: action.time, enabled: action.enabled, paused: action.paused,
    weight: action.getEffectiveWeight(), running: action.isRunning()
  }));
  const result = new THREE.Box3();
  state.actions.forEach((action) => action.stop());
  state.actions.forEach((action) => {
    const duration = Math.max(action.getClip().duration, 0);
    action.reset().play(); action.enabled = true; action.paused = false; action.setEffectiveWeight(1);
    // Only this clip is active while sampling. Other animated nodes stay at
    // their restored pose and can be included in the fixed bounds.
    let sampleBounds = currentSceneBounds;
    if (useCachedStaticBounds) {
      const targets = new Set();
      for (const track of action.getClip().tracks) targets.add(THREE.PropertyBinding.parseTrackName(track.name).nodeName);
      sampleBounds = createViewerBoundsSampler(world, {targets});
    }
    const samples = Math.max(2, Math.min(24, Math.ceil(duration) + 1));
    for (let index = 0; index < samples; index++) {
      action.time = duration * index / (samples - 1);
      state.mixer.update(0);
      result.union(sampleBounds());
    }
    action.stop();
  });
  state.actions.forEach((action, index) => {
    const saved = snapshots[index];
    action.reset(); action.enabled = saved.enabled; action.paused = saved.paused;
    action.setEffectiveWeight(saved.weight); action.time = saved.time;
    if (saved.running) action.play();
  });
  state.mixer.update(0);
  state.animationBounds = result.clone();
  return result;
}
function updateShadowFrustum(box, center, radius) {
  const rotation = THREE.MathUtils.degToRad(state.environmentRotation);
  const direction = new THREE.Vector3(0.55, 0.9, 0.45)
    .applyAxisAngle(new THREE.Vector3(0, 1, 0), rotation).normalize();
  key.target.position.copy(center); key.position.copy(center).addScaledVector(direction, radius * 4);
  key.target.updateMatrixWorld(true); key.updateMatrixWorld(true);
  key.shadow.camera.position.copy(key.position);
  key.shadow.camera.lookAt(center);
  key.shadow.camera.updateMatrixWorld(true);
  const lightBox = new THREE.Box3();
  for (const x of [box.min.x, box.max.x]) for (const y of [box.min.y, box.max.y]) for (const z of [box.min.z, box.max.z]) {
    lightBox.expandByPoint(new THREE.Vector3(x, y, z).applyMatrix4(key.shadow.camera.matrixWorldInverse));
  }
  const pad = Math.max(radius * 0.08, 0.01);
  Object.assign(key.shadow.camera, {
    left: lightBox.min.x - pad, right: lightBox.max.x + pad,
    bottom: lightBox.min.y - pad, top: lightBox.max.y + pad,
    near: Math.max(0.01, -lightBox.max.z - pad),
    far: Math.max(0.02, -lightBox.min.z + pad)
  });
  key.shadow.camera.updateProjectionMatrix(); key.shadow.needsUpdate = true;
}
function fitScene(mode = 'current') {
  if (state.preparingAnimation) { status('Preparing animation bounds…'); return; }
  const box = mode === 'all' ? animatedSceneBounds() : currentSceneBounds();
  if (box.isEmpty()) return;
  state.framingBounds = box.clone();
  const size = box.getSize(new THREE.Vector3()); const center = box.getCenter(new THREE.Vector3()); const radius = Math.max(size.length() * 0.5, 0.1); const floorY = box.min.y - radius * 0.01; grid.position.y = floorY; groundPlane.position.set(center.x, floorY - radius * 0.002, center.z); groundPlane.scale.setScalar(radius * 8); camera.near = Math.max(radius / 100, 0.001); camera.far = radius * 100; const fitDistance = radius / Math.sin(THREE.MathUtils.degToRad(camera.fov * 0.5)) * 1.12; const viewDirection = new THREE.Vector3(1.4, .9, 1.6).normalize(); camera.position.copy(center).addScaledVector(viewDirection, fitDistance); camera.lookAt(center); controls.target.copy(center); controls.update(); updateEnvironmentDisplay();
}
function updateEnvironmentDisplay() {
  invalidateRender();
  const environment = state.activeEnvironment;
  const rotation = THREE.MathUtils.degToRad(state.environmentRotation);
  scene.environmentRotation.set(0, rotation, 0);
  scene.backgroundRotation.set(0, rotation, 0);
  scene.background = state.backgroundVisible ? (environment?.sourceTexture || new THREE.Color(0x0e0e10)) : new THREE.Color(0x0e0e10);
  scene.backgroundBlurriness = state.backgroundBlur;
  scene.backgroundIntensity = state.backgroundIntensity;
  grid.visible = state.groundVisible;
  groundPlane.visible = state.groundVisible;
  groundPlane.receiveShadow = state.environmentShadow && state.aov === 'beauty';
  // Keep the shadow camera stable over the full motion range even when the
  // view itself is fitted tightly to the current pose.
  const lightBounds = state.animationBounds?.clone()
    || state.framingBounds?.clone() || currentSceneBounds();
  if (!lightBounds.isEmpty()) {
    const center = lightBounds.getCenter(new THREE.Vector3());
    const radius = Math.max(lightBounds.getSize(new THREE.Vector3()).length() * 0.5, 0.1);
    updateShadowFrustum(lightBounds, center, radius);
  }
  key.intensity = 1.1 * state.environmentIntensity;
  world.traverse((object) => {
    if (object.isMesh) { object.castShadow = true; object.receiveShadow = true; }
    const materials = Array.isArray(object.material) ? object.material : [object.material];
    materials.forEach((material) => { if (material && 'envMapIntensity' in material) material.envMapIntensity = (environment?.intensity ?? 1) * state.environmentIntensity; });
  });
}
function activateEnvironment(environment) {
  invalidateRender();
  state.activeEnvironment = environment;
  scene.environment = environment?.texture || null;
  world.traverse((object) => {
    const materials = Array.isArray(object.material) ? object.material : [object.material];
    materials.forEach((material) => {
      if (!material) return;
      if ('envMap' in material) material.envMap = scene.environment;
      if ('envMapIntensity' in material) material.envMapIntensity = (environment?.intensity ?? 1) * state.environmentIntensity;
      material.needsUpdate = true;
    });
  });
  updateEnvironmentDisplay();
}
function srgbByte(value) {
  const encoded = value <= 0.0031308 ? value * 12.92 : 1.055 * Math.pow(value, 1 / 2.4) - 0.055;
  return Math.round(Math.max(0, Math.min(1, encoded)) * 255);
}
function makeSyntheticSunSky() {
  const width = 256; const height = 128; const data = new Uint8Array(width * height * 4);
  const sun = new THREE.Vector3(-0.35, 0.78, 0.48).normalize();
  for (let y = 0; y < height; y++) {
    // Three's equirectangular background/PMREM paths address DataTexture rows
    // bottom-to-top. Generate in that storage order so sky remains above the
    // horizon in both paths without relying on DataTexture.flipY.
    const elevation = Math.PI * (y / (height - 1) - 0.5);
    for (let x = 0; x < width; x++) {
      const azimuth = (x / width - 0.5) * Math.PI * 2;
      const direction = new THREE.Vector3(Math.cos(elevation) * Math.sin(azimuth), Math.sin(elevation), Math.cos(elevation) * Math.cos(azimuth));
      const sky = Math.max(0, direction.y);
      const horizon = Math.pow(1 - Math.abs(direction.y), 2);
      let color = direction.y < 0 ? new THREE.Color(0.025, 0.03, 0.04) : new THREE.Color(0.08 + sky * 0.28 + horizon * 0.12, 0.16 + sky * 0.38 + horizon * 0.16, 0.28 + sky * 0.5 + horizon * 0.2);
      const sunAmount = Math.max(0, direction.dot(sun));
      const glow = Math.pow(sunAmount, 180) * 6 + Math.pow(sunAmount, 18) * 0.35;
      color = new THREE.Color(color.r + glow, color.g + glow * 0.82, color.b + glow * 0.45);
      const offset = (y * width + x) * 4;
      data[offset] = srgbByte(color.r); data[offset + 1] = srgbByte(color.g); data[offset + 2] = srgbByte(color.b); data[offset + 3] = 255;
    }
  }
  const sourceTexture = new THREE.DataTexture(data, width, height, THREE.RGBAFormat, THREE.UnsignedByteType);
  sourceTexture.colorSpace = THREE.SRGBColorSpace; sourceTexture.mapping = THREE.EquirectangularReflectionMapping; sourceTexture.needsUpdate = true;
  return sourceTexture;
}
function makeWhiteFurnace() {
  const sourceTexture = new THREE.DataTexture(new Uint8Array(32 * 16 * 4).fill(255), 32, 16, THREE.RGBAFormat, THREE.UnsignedByteType);
  sourceTexture.colorSpace = THREE.SRGBColorSpace; sourceTexture.mapping = THREE.EquirectangularReflectionMapping; sourceTexture.needsUpdate = true;
  return sourceTexture;
}
const environmentCache = new Map();
const environmentPromises = new Map();
async function loadEnvironmentPreset(key) {
  if (environmentCache.has(key)) return environmentCache.get(key);
  if (environmentPromises.has(key)) return environmentPromises.get(key);
  const promise = (async () => {
    let sourceTexture;
    if (key === 'sunsky') sourceTexture = makeSyntheticSunSky();
    else if (key === 'furnace') sourceTexture = makeWhiteFurnace();
    else {
      sourceTexture = await new HDRLoader().loadAsync('./assets/textures/goegap_1k.hdr');
      sourceTexture.mapping = THREE.EquirectangularReflectionMapping;
    }
    const environment = { sourceTexture, texture: pmremGenerator.fromEquirectangular(sourceTexture).texture, intensity: key === 'furnace' ? 0.75 : 1.0 };
    environmentCache.set(key, environment);
    return environment;
  })();
  environmentPromises.set(key, promise);
  try { return await promise; } finally { environmentPromises.delete(key); }
}
async function selectEnvironment(key) {
  state.environmentPreset = key;
  try {
    const environment = await loadEnvironmentPreset(key);
    if ((!state.domeEnvironment || !state.useDomeEnvironment) && state.environmentPreset === key) activateEnvironment(environment);
  } catch (error) {
    console.warn(`Environment '${key}' unavailable:`, error);
  }
}
async function applyDomeEnvironment(layer, token = state.generation) {
  state.domeEnvironment?.sourceTexture?.dispose?.();
  state.domeEnvironment?.texture?.dispose?.();
  state.domeEnvironment = null;
  $('dome-environment-control').hidden = true;
  if (!layer?.numLights || layer.numLights() === 0) {
    await selectEnvironment(state.environmentPreset);
    return;
  }
  try {
    const dome = await LightUSDLoaderUtils.loadDomeLightFromUSD(layer, pmremGenerator);
    if (token !== state.generation) { dome?.sourceTexture?.dispose?.(); dome?.texture?.dispose?.(); return; }
    if (!dome?.texture) {
      await selectEnvironment(state.environmentPreset);
      return;
    }
    state.domeEnvironment = dome;
    $('dome-environment-control').hidden = false;
    if (state.useDomeEnvironment) {
      activateEnvironment(dome);
      status(`Using DomeLight environment${dome.name ? `: ${dome.name}` : ''}…`);
    } else {
      await selectEnvironment(state.environmentPreset);
    }
  } catch (error) {
    console.warn('DomeLight environment skipped:', error);
    await selectEnvironment(state.environmentPreset);
  }
}
function aovFragment(mode) {
  if (mode === 'baseColor') return 'vec4 lightusdAov = vec4( diffuseColor.rgb, 1.0 );';
  if (mode === 'normal') return 'vec4 lightusdAov = vec4( normalize( normal ) * 0.5 + 0.5, 1.0 );';
  if (mode === 'roughness') return 'vec4 lightusdAov = vec4( vec3( roughnessFactor ), 1.0 );';
  if (mode === 'metalness') return 'vec4 lightusdAov = vec4( vec3( metalnessFactor ), 1.0 );';
  if (mode === 'emission') return 'vec4 lightusdAov = vec4( totalEmissiveRadiance, 1.0 );';
  if (mode === 'opacity') return 'vec4 lightusdAov = vec4( vec3( diffuseColor.a ), 1.0 );';
  if (mode === 'occlusion') return `
float lightusdAovAO = 1.0;
#ifdef USE_AOMAP
  lightusdAovAO = ambientOcclusion;
#endif
vec4 lightusdAov = vec4( vec3( lightusdAovAO ), 1.0 );`;
  return '';
}
function installAOVHook(material) {
  if (!material || material.userData.lightusdAovHookInstalled) return;
  material.userData.lightusdAovHookInstalled = true;
  const previousCompile = material.onBeforeCompile?.bind(material);
  const previousCacheKey = material.customProgramCacheKey?.bind(material);
  material.onBeforeCompile = (shader, activeRenderer) => {
    if (previousCompile) previousCompile(shader, activeRenderer);
    const fragment = aovFragment(material.userData.lightusdAovMode);
    if (!fragment) return;
    shader.fragmentShader = shader.fragmentShader.replace(
      '#include <opaque_fragment>',
      `${fragment}\n${THREE.ShaderChunk.opaque_fragment}\ngl_FragColor = lightusdAov;`);
  };
  material.customProgramCacheKey = () => {
    const prior = previousCacheKey ? previousCacheKey() : '';
    return `${prior}|lightusd-aov:${material.userData.lightusdAovMode || 'beauty'}`;
  };
}
function updateMaterialDisplay(material) {
  if (!material) return;
  material.userData.lightusdAovMode = state.aov;
  installAOVHook(material);
  material.needsUpdate = true;
}
function updateAllMaterialDisplays() {
  world.traverse((object) => {
    const materials = Array.isArray(object.material) ? object.material : [object.material];
    materials.forEach(updateMaterialDisplay);
  });
}
function applyDisplayTransform() {
  invalidateRender();
  renderer.outputColorSpace = state.toneMap === 'raw'
    ? THREE.LinearSRGBColorSpace : THREE.SRGBColorSpace;
  renderer.toneMapping = state.aov === 'beauty'
    ? TONE_MAPS[state.toneMap] : THREE.NoToneMapping;
  renderer.toneMappingExposure = Math.pow(2, state.exposureEV);
  updateAllMaterialDisplays();
}
function applyMaterialFeatures(material, mapProperty = '') {
  if (!material) return;
  applyUSDMaterialFeatures(material, mapProperty);
  updateMaterialDisplay(material);
}
async function buildScene(layer, openChess = false, resolver = null, token = state.generation) {
  const buildDetail = {}; let stageStart = performance.now();
  clearWorld(); state.clips = [];
  const metadata = getUSDSceneMetadata(layer);
  world.rotation.set(metadata.fileUpAxis === 'Z' ? -Math.PI / 2 : 0, 0, 0);
  world.matrixAutoUpdate = false;
  world.updateMatrix();
  world.updateMatrixWorld(true);
  state.animationFPS = metadata.framesPerSecond;
  stat('stat-fps', `${state.animationFPS} fps`);
  await applyDomeEnvironment(layer, token);
  buildDetail.environment = performance.now() - stageStart; stageStart = performance.now();
  if (token !== state.generation) return {textureReady:Promise.resolve()};
  let building = true;
  let built;
  const textureStart = performance.now();
  try {
    built = await buildCoreScene(layer, {
      envMap: scene.environment,
      awaitTextures: false,
      pruneEmptyNodes: true,
      textureConcurrency: Number($('texture-concurrency').value) || null,
      onProgress: (info) => { if (token !== state.generation) return; if (info.currentTexture) { key.shadow.needsUpdate = true; invalidateRender(); setProgress('Loading textures', info.currentTexture, info); } else if (building) { status(info.message || 'Building scene…'); setProgress('Building scene', info.message || '', info); } },
    });
  } finally { building = false; }
  buildDetail.scene = performance.now() - stageStart; stageStart = performance.now();
  const textureTiming = built.textureReady.then(() => performance.now() - textureStart, () => performance.now() - textureStart);
  const rootNode = built.node;
  let attached = false;
  const discard = () => {
    if (attached && rootNode.parent === world && state.record?.layer === layer) {
      clearWorld();
    } else if (!attached || rootNode.parent) {
      built.textureManager?.abort?.(); built.textureManager?.reset?.(); rootNode.removeFromParent(); disposeSceneResources(rootNode);
    }
    return {textureReady:built.textureReady, textureTiming};
  };
  if (token !== state.generation) return discard();
  if (openChess) {
    await built.textureReady;
    if (token !== state.generation) return discard();
    if (token === state.generation) setProgress('Loading chess materials');
    const result = await applyOpenChessPieceMaterials(rootNode, resolver, __LIGHTUSD_ASSETS_LOCAL__);
    if (token !== state.generation) return discard();
    rootNode.userData.openChessTexturedMaterials = result.texturedMaterials;
  }
  state.textureManager = built.textureManager;
  installSceneIndex(layer, state.record?.variants?.prims);
  world.add(rootNode);
  attached = true;
  invalidateRender();
  rootNode.traverse((object) => {
    const materials = Array.isArray(object.material) ? object.material : [object.material];
    materials.forEach((item) => applyMaterialFeatures(item));
  });
  if (token === state.generation) setProgress('Preparing animation');
  try {
    const skin = extractSkinnedMeshData(layer, { logger: sceneLogger, verbose: false }); const skel = buildSkeletonDataFromUSD(layer, { logger: sceneLogger, hasSkinnedMeshData: skin.hasSkinnedMeshData });
    const nodeIndexMap = built.nodeIndexMap || buildNodeIndexMap(rootNode);
    applyUSDSceneSkinningPipeline({ threeNode: rootNode, characterGroup: world, helperScene: scene, skeletonDataArray: skel.skeletonDataArray, allSkinnedMeshUSDData: skin.allSkinnedMeshUSDData, skinnedMeshDataByName: skin.skinnedMeshDataByName, usdScene: layer, showMesh: true, textureLoadingManager: built.textureManager, logger: sceneLogger });
    const anim = extractUSDSceneAnimations(layer, { boneMaps: skel.boneMaps, nodeIndexMap, timeCodesPerSecond: metadata.timeCodesPerSecond, logger: sceneLogger }); state.clips = [...anim.usdAnimations, ...anim.usdNodeAnimations];
  } catch (error) { console.warn('Animation extraction skipped:', error); }
  if (state.clips.length) {
    state.mixer = new THREE.AnimationMixer(world); state.mixer.timeScale = state.animationFPS * state.playbackSpeed; state.actions = state.clips.map((clip) => state.mixer.clipAction(clip)); state.duration = state.clips[0]?.duration || 0; $('clip-select').replaceChildren(...state.clips.map((clip, i) => new Option(clip.name || `Clip ${i}`, String(i)))); state.actions[0]?.play(); state.playing = true; $('play-btn').textContent = 'Pause';
  }
  buildDetail.animation = performance.now() - stageStart; stageStart = performance.now();
  // Keep animated targets, bones, and skinned meshes live; cache only local
  // matrices with no animation binding. World transforms still propagate.
  const cache = cacheViewerTransforms(rootNode, world, state.clips);
  if (state.actions.length) {
    state.preparingAnimation = true; $('timeline').inert = true; world.visible = false;
    try {
      state.animationBounds = await sampleAnimationBounds({root:world, mixer:state.mixer, actions:state.actions,
        useCachedStaticBounds:!cache.reason, isCancelled:() => token !== state.generation,
        onProgress:(current, total) => { if (token === state.generation) setProgress('Preparing animation', `clip ${current} / ${total}`); }});
    } catch (error) {
      if (error?.name !== 'AbortError') { discard(); throw error; }
      return discard();
    } finally {
      state.preparingAnimation = false; $('timeline').inert = false; world.visible = true;
    }
    if (token !== state.generation) return discard();
  }
  buildDetail.bounds = performance.now() - stageStart; stageStart = performance.now();
  if (!cache.reason) batchViewerPointInstances(rootNode);
  if (!cache.reason && $('multi-draw').checked && renderer.extensions.has('WEBGL_multi_draw')) batchViewerStaticMeshes(rootNode, {perObjectCulling:$('batch-culling').checked});
  purposeFilter = createPurposeFilter(rootNode); applyPurposeFilter();
  for (const [index, camera] of (layer.cameras || []).entries()) $('authored-camera').add(new Option(camera.primPath || `Camera ${index + 1}`, String(index)));
  if (!cache.reason && state.actions.length) {
    state.clipTransformController = createClipTransformController(world, state.clips);
    state.clipTransformController?.select(0);
  }
  fitScene('current'); updateStats(layer, 'references and payloads'); invalidateRender();
  buildDetail.batchAndFit = performance.now() - stageStart;
  state.shadowClipDirty = classifyShadowAnimations(world, state.clips);
  if (token === state.generation && state.textureManager?.isLoading) setProgress('Loading textures');
  return {textureReady: built.textureReady, textureTiming, buildDetail};
}
async function loadBytes(bytes, filename, resolver, budget, label, token) {
  if (token !== state.generation) return;
  state.budget = budget; state.resolver = resolver; state.sourceName = label || filename;
  setProgress('Initializing', filename);
  try {
    // Paint the indeterminate indicator before entering a synchronous WASM
    // parse so long files never look like a frozen page.
    await new Promise((resolve) => requestAnimationFrame(() => resolve()));
    if (token !== state.generation) return;
    status(`Parsing ${filename}…`); await ensureLoader();
    if (token !== state.generation) return;
    setProgress('Composing', filename);
    await new Promise(resolve => requestAnimationFrame(resolve));
    if (token !== state.generation) return;
    const openChess = /\/full_assets\/OpenChessSet\/chess_set\.usda(?:[?#]|$)/i.test(state.sourceName);
    const missing = [];
    let assetBatch = null;
    const options = { loader: state.loader, bytes, filename, resolver, budget, collectPrimInfo:true, signal:activeLoad?.signal, variantOverrides:sourceContext?.variantOverrides || {}, onStatus: message => { if (token === state.generation) { if (message.startsWith('Asset missing (skipped):')) missing.push(message.slice('Asset missing (skipped):'.length).trim()); status(message); if (!assetBatch) setProgress('Composing', message); } }, onProgress: info => {
      if (token !== state.generation) return;
      if (info.phase === 'asset-batch') {
        assetBatch = info;
        setProgress('Fetching referenced files', `${info.completedFiles} / ${info.totalFiles}`, {percentage:100 * info.completedFiles / info.totalFiles});
      } else if (assetBatch && info.assetPath) {
        setProgress('Fetching referenced files', `${assetBatch.completedFiles} / ${assetBatch.totalFiles} · ${info.assetPath}`, {percentage:100 * assetBatch.completedFiles / assetBatch.totalFiles});
      } else {
        assetBatch = null;
        setProgress(info.assetPath ? 'Downloading' : 'Converting', info.assetPath || info.message || filename, info);
      }
    }, renderOptions: {materialDedup:$('material-dedup').checked, cacheMaterials:true, dedupGeometry:false, batchNodes:!openChess, scopeMeshCopies:true} };
    const record = $('worker-load').checked ? await composeInWorker(options) : await composeLayer(options);
    if (token !== state.generation) { disposeRecord(record); resolver.clearCache?.(); return; }
    if (sourceContext) { sourceContext.sourceLayers = record.sourceLayers; sourceContext.variants = record.variants; }
    loadTimings.composition = record.compositionMs; loadTimings.conversion = record.conversionMs;
    disposeRecord(state.record); state.record = record; status(`Building ${filename}…`); setProgress('Building scene', filename);
    const buildStart = performance.now();
    record.building = buildScene(record.layer, openChess, resolver, token);
    const {textureReady, textureTiming, buildDetail} = await record.building;
    record.textureReady = textureReady;
    if (token !== state.generation) return;
    loadTimings.build = performance.now() - buildStart; loadTimings.total = performance.now() - loadTimings.start;
    loadTimings.buildDetail = buildDetail;
    showTimings(record.layer);
    const unsupported = record.layer.unsupportedRenderables || [];
    const warnings = [...missing.map(path => `Missing asset: ${path}`), ...unsupported.map(item => `Unsupported renderable: ${item.primPath || item.path || item.type || 'unknown'}`)];
    if (record.variants?.primsTruncated) warnings.push('Composed prim list truncated; the tree also includes available render nodes.');
    $('load-warnings').textContent = warnings.length ? warnings.slice(0, 50).join('\n') + (warnings.length > 50 ? `\n…and ${warnings.length - 50} more.` : '') : 'No missing assets or unsupported renderables reported.';
    status(`Loaded ${filename} — references and payloads ready.${warnings.length ? ` ${warnings.length} load diagnostic(s); see Load diagnostics.` : ''}`);
    await textureReady;
    if (token === state.generation) { loadTimings.textures = await textureTiming; showTimings(record.layer); }
  } finally {
    if (token === state.generation) endProgress();
  }
}
async function loadFile(file, files = [file]) {
  const token = ++state.generation;
  activeLoad?.abort(); activeLoad = new AbortController();
  loadTimings = {start:performance.now()};
  beginProgress('Reading file');
  const progress = info => { if (token === state.generation) setProgress('Reading file', info.assetPath || '', info); };
  try {
    await retireScene();
    if (token !== state.generation) return;
    const budget = new AssetBudget(viewerAssetLimit(location.hostname));
    if (files.length > 1) for (const item of files) budget.claim(item.webkitRelativePath || item.name, item.size);
    const rootFile = files.length > 1 ? chooseRootFile(files) : file;
    if (files.length === 1) budget.claim(rootFile.name, rootFile.size);
    progress({assetPath:rootFile.name, loaded:0, total:rootFile.size});
    await new Promise(resolve => requestAnimationFrame(resolve));
    const memoryMode = $('usdz-memory').value;
    const ranged = files.length === 1 && /\.usdz$/i.test(rootFile.name) &&
      (memoryMode === 'range' || (memoryMode === 'auto' && rootFile.size >= 64 * 1024 * 1024));
    const bytes = ranged ? rootFile : new Uint8Array(await rootFile.arrayBuffer());
    if (token === state.generation) loadTimings.download = performance.now() - loadTimings.start;
    progress({assetPath:rootFile.name, loaded:ranged ? 0 : bytes.byteLength, total:rootFile.size});
    const resolver = new FileAssetResolver(files, budget, progress);
    resolver.signal = activeLoad.signal;
    if (token === state.generation) { sourceContext = {bytes, filename:rootFile.name, resolver, budget, label:rootFile.webkitRelativePath || rootFile.name, variantOverrides:{}}; $('variant-options').replaceChildren(); }
    await queueLoad(bytes, rootFile.name, resolver, budget, rootFile.webkitRelativePath || rootFile.name, token);
  } catch (error) { if (token === state.generation) { console.error(error); reportLoadError(error); } }
}
async function loadURL(url) {
  const token = ++state.generation;
  activeLoad?.abort(); activeLoad = new AbortController();
  loadTimings = {start:performance.now()};
  beginProgress('Downloading');
  const progress = info => { if (token === state.generation) fetchProgress(info); };
  try {
    await retireScene();
    if (token !== state.generation) return;
    const budget = new AssetBudget(viewerAssetLimit(location.hostname));
    const clean = new URL(url, document.baseURI);
    const resolver = new HttpAssetResolver(new URL('.', clean).href, budget,
      message => { if (token === state.generation) status(message); }, progress, {githubRawDependencies:true, signal:activeLoad.signal});
    const [, bytes] = await resolver.resolveAsync(clean.href);
    if (token === state.generation) loadTimings.download = performance.now() - loadTimings.start;
    if (token === state.generation) { sourceContext = {bytes, filename:clean.pathname.split('/').pop() || 'scene.usd', resolver, budget, label:clean.href, variantOverrides:{}}; $('variant-options').replaceChildren(); }
    await queueLoad(bytes, clean.pathname.split('/').pop() || 'scene.usd', resolver, budget, clean.href, token);
  } catch (error) { if (token === state.generation) { console.error(error); reportLoadError(error); } }
}
$('open-btn').onclick = () => $('file-input').click(); $('folder-btn').onclick = () => $('folder-input').click(); $('reload-btn').onclick = () => reloadSource(); $('clear-btn').onclick = resetViewer; $('fit-btn').onclick = () => fitScene('current');
function downloadBlob(blob, filename) {
  const url = URL.createObjectURL(blob), link = document.createElement('a');
  link.href = url; link.download = filename; link.click();
  setTimeout(() => URL.revokeObjectURL(url), 1000);
}
$('save-image').onclick = () => {
  if (state.preparingAnimation) { status('Preparing animation bounds…'); return; }
  try {
    renderer.render(scene, camera);
    renderer.domElement.toBlob(blob => {
      if (blob) downloadBlob(blob, 'lightusd-view.png');
      else status('Could not capture the current view.');
    }, 'image/png');
  } catch (error) { status(`Could not capture the current view: ${error.message}`); }
};
$('save-view').onclick = () => {
  const settings = {source:state.sourceName, camera:{position:camera.position.toArray(), quaternion:camera.quaternion.toArray(),
    target:controls.target.toArray(), fov:camera.fov, near:camera.near, far:camera.far},
    environment:{preset:state.environmentPreset, useDome:state.useDomeEnvironment && !!state.domeEnvironment, rotation:state.environmentRotation, intensity:state.environmentIntensity,
      backgroundIntensity:state.backgroundIntensity, backgroundBlur:state.backgroundBlur, backgroundVisible:state.backgroundVisible,
      groundVisible:state.groundVisible, contactShadow:state.environmentShadow},
    display:{aov:state.aov, toneMap:state.toneMap, exposureEV:state.exposureEV,
      pixelRatio:renderer.getPixelRatio(), shadows:renderer.shadowMap.enabled ? key.shadow.mapSize.x : 0},
    animation:{clip:selectedAction()?.getClip().name || null, time:selectedAction()?.time || 0, fps:state.animationFPS},
    selection:selectedIdentity};
  downloadBlob(new Blob([JSON.stringify(settings, null, 2)], {type:'application/json'}), 'lightusd-view.json');
};
$('sample-select').onchange = (event) => { $('url-input').value = event.target.value; }; $('url-btn').onclick = () => { if ($('url-input').value.trim()) loadURL($('url-input').value.trim()); }; $('environment-select').onchange = (event) => selectEnvironment(event.target.value);
$('use-dome-environment').onchange = (event) => {
  state.useDomeEnvironment = event.target.checked;
  if (state.useDomeEnvironment && state.domeEnvironment) activateEnvironment(state.domeEnvironment);
  else void selectEnvironment(state.environmentPreset);
};
$('environment-rotation').oninput = (event) => { state.environmentRotation = Number(event.target.value); $('environment-rotation-value').textContent = `${state.environmentRotation.toFixed(0)}°`; updateEnvironmentDisplay(); };
$('environment-intensity').oninput = (event) => { state.environmentIntensity = Number(event.target.value); $('environment-intensity-value').textContent = state.environmentIntensity.toFixed(2); updateEnvironmentDisplay(); };
$('background-intensity').oninput = (event) => { state.backgroundIntensity = Number(event.target.value); $('background-intensity-value').textContent = state.backgroundIntensity.toFixed(2); updateEnvironmentDisplay(); };
$('background-blur').oninput = (event) => { state.backgroundBlur = Number(event.target.value); $('background-blur-value').textContent = state.backgroundBlur.toFixed(2); updateEnvironmentDisplay(); };
$('background-visible').onchange = (event) => { state.backgroundVisible = event.target.checked; updateEnvironmentDisplay(); };
$('ground-visible').onchange = (event) => { state.groundVisible = event.target.checked; updateEnvironmentDisplay(); };
$('environment-shadow').onchange = (event) => { state.environmentShadow = event.target.checked; updateEnvironmentDisplay(); };
$('aov-select').onchange = (event) => { state.aov = event.target.value; applyDisplayTransform(); updateEnvironmentDisplay(); };
$('tone-map-select').onchange = (event) => { state.toneMap = event.target.value; applyDisplayTransform(); };
$('exposure').oninput = (event) => { state.exposureEV = Number(event.target.value); $('exposure-value').textContent = `${state.exposureEV.toFixed(1)} EV`; applyDisplayTransform(); };
$('file-input').onchange = () => { const f = $('file-input').files?.[0]; if (f) loadFile(f); $('file-input').value = ''; }; $('folder-input').onchange = () => { const files = [...($('folder-input').files || [])]; if (files.length) loadFile(chooseRootFile(files), files); $('folder-input').value = ''; };
const drop = $('drop-zone'); viewport.ondragover = (event) => { event.preventDefault(); drop.classList.add('active'); }; viewport.ondragleave = () => drop.classList.remove('active'); viewport.ondrop = (event) => { event.preventDefault(); drop.classList.remove('active'); const files = [...(event.dataTransfer?.files || [])]; if (files.length) loadFile(chooseRootFile(files), files); };
window.addEventListener('keydown', (event) => {
  if (event.ctrlKey || event.metaKey || event.altKey || event.repeat) return;
  const target = event.target;
  if (target instanceof HTMLInputElement || target instanceof HTMLSelectElement || target instanceof HTMLTextAreaElement) return;
  if (event.key.toLowerCase() === 'f') { event.preventDefault(); fitScene('current'); }
  if (event.key.toLowerCase() === 'a') { event.preventDefault(); fitScene('all'); }
});
function selectedAction() { return state.actions[Number($('clip-select').value)] || null; }
$('play-btn').onclick = () => {
  state.playing = !state.playing;
  $('play-btn').textContent = state.playing ? 'Pause' : 'Play';
  if (state.playing) selectedAction()?.play();
};
$('speed-select').onchange = event => {
  state.playbackSpeed = Number(event.target.value);
  if (state.mixer) state.mixer.timeScale = state.animationFPS * state.playbackSpeed;
};
$('clip-select').onchange = () => {
  state.actions.forEach(action => action.reset().stop());
  state.clipTransformController?.select(Number($('clip-select').value));
  const action = selectedAction();
  state.duration = action?.getClip().duration || 0;
  $('scrub').value = '0';
  action?.play();
  state.mixer?.update(0);
  if (selectedIdentity) updateSelectionHighlight();
  key.shadow.needsUpdate = true;
};
$('scrub').oninput = event => {
  const action = selectedAction();
  if (!action) return;
  const lastSampleTime = Math.max(0, state.duration - 1e-6);
  action.time = Math.min(Number(event.target.value) * state.duration, lastSampleTime);
  // Apply the selected pose immediately even while playback is paused.
  state.mixer?.update(0);
  if (selectedIdentity) updateSelectionHighlight();
  key.shadow.needsUpdate = true;
};

window.__usdViewer = { loadFile, loadURL, loadFolder: (files) => loadFile(chooseRootFile(files), files), state, world, renderer, key, camera,
  setProfiling(enabled) { profilingEnabled = Boolean(enabled); lastProfileStage = ''; profileFrameCount = 0; } };
function resizeRenderer() {
  const width = Math.max(1, Math.floor(viewport.clientWidth || viewport.getBoundingClientRect().width));
  const height = Math.max(1, Math.floor(viewport.clientHeight || viewport.getBoundingClientRect().height));
  const pixelRatio = Math.min(window.devicePixelRatio || 1, 2);
  if (renderer.getPixelRatio() !== pixelRatio) renderer.setPixelRatio(pixelRatio);
  const targetWidth = Math.floor(width * pixelRatio);
  const targetHeight = Math.floor(height * pixelRatio);
  if (renderer.domElement.width !== targetWidth || renderer.domElement.height !== targetHeight) {
    renderer.setSize(width, height, false);
    renderer.setViewport(0, 0, width, height);
    camera.aspect = width / height;
    camera.updateProjectionMatrix();
    invalidateRender();
  }
}
window.addEventListener('resize', resizeRenderer);
const resizeObserver = new ResizeObserver(resizeRenderer); resizeObserver.observe(viewport);
const timer = new Timer(); timer.connect(document);
let lastTimelineUpdate = 0;
function animate(timestamp) {
  renderFrame = null;
  const traceFrame = profilingEnabled && profileFrameCount++ % 30 === 0;
  if (traceFrame) profileMarker('frame start');
  const measure = $('performance-panel').open;
  const frameStart = measure ? performance.now() : 0;
  let mixerMs = 0, renderMs = 0;
  timer.update(timestamp);
  const dt = Math.min(timer.getDelta(), 0.05);
  if (state.playing && state.mixer && !state.preparingAnimation) {
    const start = measure ? performance.now() : 0;
    state.mixer.update(dt);
    if (measure) mixerMs = performance.now() - start;
    if (selectedIdentity && timestamp - lastSelectionUpdate >= 200) { updateSelectionHighlight(); lastSelectionUpdate = timestamp; }
    if (state.shadowClipDirty?.[Number($('clip-select').value)] !== false) key.shadow.needsUpdate = true;
    if (state.duration && timestamp - lastTimelineUpdate >= 100) {
      $('scrub').value = String((state.actions[Number($('clip-select').value)]?.time || 0) / state.duration);
      lastTimelineUpdate = timestamp;
    }
  }
  controls.update();
  if (renderNeeded || (state.playing && state.mixer && !state.preparingAnimation)) {
    renderNeeded = false;
    const start = measure ? performance.now() : 0;
    renderer.render(scene, camera);
    if (traceFrame) profileMarker('render submitted');
    if (measure) renderMs = performance.now() - start;
  }
  if (measure) {
    const action = selectedAction();
    const text = frameDiagnostics.sample({frame:performance.now() - frameStart, mixer:mixerMs, render:renderMs, now:performance.now(), renderer,
      clip:action?.getClip().name, tracks:action?.getClip().tracks.length || 0, multiDraw:renderer.extensions.has('WEBGL_multi_draw'),
      wasmBytes:state.loader?.native_?.HEAPU8?.byteLength, jsBytes:performance.memory?.usedJSHeapSize});
    if (text) $('frame-timings').textContent = text;
  }
  if (traceFrame) profileMarker('frame end');
  if (state.playing && state.mixer && !state.preparingAnimation) invalidateRender();
}
void selectEnvironment('goegap');
applyDisplayTransform();
invalidateRender();
