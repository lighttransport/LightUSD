import * as THREE from 'three';
import { Timer } from 'three';
import { OrbitControls } from 'three/examples/jsm/controls/OrbitControls.js';
import { HDRLoader } from 'three/examples/jsm/loaders/HDRLoader.js';
import { LightUSDLoader } from 'lightusd/LightUSDLoader.js';
import { LightUSDLoaderUtils } from 'lightusd/LightUSDLoaderUtils.js';
import { buildCoreScene } from './core-scene.js';
import { setLightUSD as setMaterialXLightUSD } from 'lightusd/LightUSDMaterialX.js';
import { extractSkinnedMeshData } from 'lightusd/USDSceneSkinningData.js';
import { buildSkeletonDataFromUSD } from 'lightusd/USDSkeletonData.js';
import { applyUSDSceneSkinningPipeline } from 'lightusd/USDSceneSkinningPipeline.js';
import { extractUSDSceneAnimations } from 'lightusd/USDSceneAnimationPipeline.js';
import { buildNodeIndexMap } from 'lightusd/USDAnimationConverter.js';
import { getUSDSceneMetadata } from 'lightusd/USDSceneMetadata.js';
import {
  AssetBudget, FileAssetResolver, HttpAssetResolver, chooseRootFile, composeLayer,
  viewerAssetLimit
} from './online-usd-viewer.js';
import { applyUSDMaterialFeatures } from './usd-material-features.js';
import { applyOpenChessPieceMaterials } from './openchess-piece-materials.js';
import { cacheViewerTransforms, createClipTransformController } from './viewer-transform-cache.js';
import { batchViewerPointInstances, createPointInstanceOrbitPreview } from './viewer-point-instances.js';
import { batchViewerStaticMeshes } from './viewer-static-batches.js';
import { computeViewerBounds } from './viewer-bounds.js';
import { disposeSceneResources } from './scene-disposal.js';
import { formatLoadTimings, formatConversionTimings, createFrameDiagnostics } from './viewer-diagnostics.js';
import { createSceneIndex, identityFromIntersection, selectionBounds } from './viewer-scene-inspector.js';
import { createPurposeFilter } from './viewer-purpose.js';
import { inspectRootVariants } from './viewer-variants.js';
import { classifyShadowAnimations } from './viewer-shadow-animation.js';
import { sampleAnimationBounds } from './viewer-animation-bounds.js';
import {
  normalizePeakRssTargetMiB,
} from './viewer-performance-settings.js';

const HTML_BUILD_ID = __LIGHTUSD_HTML_BUILD_ID__;
const WASM_BUILD_ID = __LIGHTUSD_WASM_BUILD_ID__;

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

export function startViewer(platform) {
  const { ui, canvas, input, baseURI, nextPaint } = platform;
  const $ = ui.field.bind(ui);
  let peakRssTargetMiB = normalizePeakRssTargetMiB($('rss-target-mib').value);
  $('rss-target-mib').onchange = event => {
    peakRssTargetMiB = normalizePeakRssTargetMiB(event.currentTarget.value);
    event.currentTarget.value = String(peakRssTargetMiB);
    $('rss-target-note').textContent = `Target: ${peakRssTargetMiB} MiB process peak RSS. Measure RSS externally; this value does not set a runtime memory cap.`;
  };
  $('rss-target-mib').onchange({currentTarget:$('rss-target-mib')});
  $('build-identities').textContent = `HTML/JS build: ${HTML_BUILD_ID}\nWASM artifacts: ${WASM_BUILD_ID}`;
  const sceneLogger = { log() {}, warn: (...args) => console.warn(...args), error: (...args) => console.error(...args) };
  const scene = new THREE.Scene(); scene.matrixAutoUpdate = false; scene.updateMatrix(); scene.background = new THREE.Color(0x0e0e10);
  const camera = new THREE.PerspectiveCamera(45, 1, 0.01, 200); camera.position.set(3, 2.5, 4);
  const renderer = new THREE.WebGLRenderer({ canvas, antialias: true }); renderer.setPixelRatio(Math.min(platform.pixelRatio(), 2)); renderer.outputColorSpace = THREE.SRGBColorSpace; renderer.toneMapping = THREE.CustomToneMapping; renderer.shadowMap.enabled = true; renderer.shadowMap.type = THREE.PCFShadowMap;
  const pmremGenerator = new THREE.PMREMGenerator(renderer);
  let renderNeeded = true, renderFrame = null;
  function invalidateRender() {
    renderNeeded = true;
    if (state.deferRenderUntilTextures) return;
    if (renderFrame === null) renderFrame = requestAnimationFrame(animate);
  }
  const controls = new OrbitControls(camera, input); controls.enableDamping = true;
  let orbitPreview = null, lastCameraMotion = -Infinity, settleTimer;
  controls.addEventListener('change', () => {
    lastCameraMotion = performance.now();
    invalidateRender();
    if (orbitPreview) {
      clearTimeout(settleTimer);
      settleTimer = setTimeout(invalidateRender, 150);
    }
  });
  canvas.addEventListener('webglcontextrestored', invalidateRender);
  // Keep helper lights restrained: the PMREM environment is the primary source
  // for PreviewSurface specular. Strong unfiltered lights wash out roughness-mip
  // differences and make rough surfaces look polished.
  // PMREM already supplies diffuse ambient light. Keep only a very faint fill;
  // a stronger hemisphere light flattens curved surfaces and normal-map detail.
  const fillLight = new THREE.HemisphereLight(0xdde8f6, 0x24272c, 0.05);
  scene.add(fillLight); const key = new THREE.DirectionalLight(0xffffff, 1.1); key.position.set(4, 6, 5); key.castShadow = true; key.shadow.autoUpdate = false; key.shadow.needsUpdate = true; key.shadow.mapSize.set(2048, 2048); key.shadow.bias = -0.00015; key.shadow.normalBias = 0.025; key.shadow.radius = 5; key.shadow.blurSamples = 16; scene.add(key); scene.add(key.target);
  const grid = new THREE.GridHelper(10, 20, 0x44444a, 0x26262b); grid.visible = false; scene.add(grid);
  const groundPlane = new THREE.Mesh(new THREE.PlaneGeometry(1, 1), new THREE.MeshStandardMaterial({ color: 0x30343b, metalness: 0, roughness: 0.92 })); groundPlane.name = 'ViewerGroundPlane'; groundPlane.rotation.x = -Math.PI / 2; groundPlane.receiveShadow = true; groundPlane.visible = false; groundPlane.renderOrder = -1; scene.add(groundPlane);
  const world = new THREE.Group(); world.matrixAutoUpdate = false; world.updateMatrix(); scene.add(world);
  $('pixel-ratio').onchange = () => {
    resizeRenderer();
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

  const state = { loader: null, record: null, resolver: null, budget: null, sourceName: '', environmentPreset: 'goegap', environmentRotation: 0, environmentIntensity: 1, backgroundIntensity: 1, backgroundBlur: 0, backgroundVisible: true, groundVisible: false, environmentShadow: true, aov: 'beauty', toneMap: 'aces2', exposureEV: 0, generation: 0, mixer: null, actions: [], clips: [], clipTransformController: null, shadowClipDirty: [], preparingAnimation: false, playing: false, duration: 0, animationFPS: 24, playbackSpeed: 1, textureManager: null, domeEnvironment: null, useDomeEnvironment: true, animationBounds: null, framingBounds: null, deferRenderUntilTextures: false };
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
    const items = [];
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
      items.push({path:entry.path, name:`${entry.name} (${entry.type})`, depth,
        expandable:entry.children.length > 0, expanded:Boolean(expandedPaths.has(entry.path) || query)});
      rows++;
      if (expandedPaths.has(entry.path) || query) for (let i = entry.children.length - 1; i >= 0; i--) stack.push({entry:entry.children[i], depth:depth + 1});
    }
    ui.tree(items, Boolean(stack.length || truncated), selectedIdentity?.path);
  }
  function toggleTreePath(path) {
    if (expandedPaths.has(path)) expandedPaths.delete(path);
    else expandedPaths.add(path);
    showSceneTree();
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
    ui.selected(selectedIdentity?.path);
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
      ui.variants(variants.map(variant => {
        const key = `${variant.primPath}{${variant.setName}}`;
        return {key, label:`${variant.primPath} · ${variant.setName}`, choices:variant.variants,
          selected:source.variantOverrides[key] ?? variant.selected ?? ''};
      }));
    } catch (error) { if (token === state.generation) $('variant-options').textContent = `Variant inspection failed: ${error.message}`; }
    finally { $('discover-variants').disabled = false; }
  };
  async function selectVariant(key, value) {
    if (!sourceContext || progressState) return;
    sourceContext.variantOverrides[key] = value;
    await reloadSource('Recomposing variant');
  }
  function applyPurposeFilter() {
    orbitPreview?.setActive(false);
    purposeFilter?.(ui.purposes(), hiddenPaths); key.shadow.needsUpdate = true;
    if (selectedIdentity) updateSelectionHighlight();
    invalidateRender();
  }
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
  input.addEventListener('pointerdown', event => { pointerDown = {x:event.clientX, y:event.clientY, button:event.button}; });
  input.addEventListener('pointercancel', () => { pointerDown = null; });
  input.addEventListener('pointerup', event => {
    if (!pointerDown || pointerDown.button !== 0 || Math.hypot(event.clientX - pointerDown.x, event.clientY - pointerDown.y) > 4) { pointerDown = null; return; }
    pointerDown = null; const rect = input.getBoundingClientRect();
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
  let progressState = null, pendingPresentation = null;
  let profilingEnabled = false;
  let lastProfileStage = '';
  let profileFrameCount = 0;
  function profileMarker(name) {
    if (profilingEnabled) console.timeStamp(`LightUSD: ${name}`);
  }
  function beginProgress(stage) {
    if ($('load-error-dialog').open) $('load-error-dialog').close();
    endProgress();
    $('timeline').hidden = true;
    lastProfileStage = '';
    profileMarker('load start');
    progressState = {stage, detail:'', loaded:0, total:0, percentage:null, started:Date.now()};
    platform.progress(progressState);
  }
  function setProgress(stage, detail = '', info = {}) {
    if (!progressState) return;
    if (stage !== lastProfileStage) { profileMarker(`load ${stage}`); lastProfileStage = stage; }
    Object.assign(progressState, {stage, detail, loaded:Number(info.loaded) || 0,
      total:Number(info.total) || 0, percentage:Number.isFinite(info.percentage) ? info.percentage : null});
    platform.progress(progressState);
  }
  function endProgress() {
    pendingPresentation = null;
    if (progressState) profileMarker('load end');
    progressState = null;
    platform.progress(null);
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
    state.preparingAnimation = false;
    canCacheMotionBounds = false;
    $('timeline').inert = false;
    $('fit-motion-btn').hidden = true;
    $('fit-motion-btn').disabled = false;
    clearTimeout(settleTimer);
    orbitPreview?.dispose();
    orbitPreview = null;
    state.deferRenderUntilTextures = false;
    invalidateRender();
    key.shadow.needsUpdate = true;
    state.textureManager?.abort?.(); state.textureManager?.reset?.(); state.textureManager = null;
    state.mixer?.stopAllAction?.(); state.mixer = null; state.actions = []; state.clips = []; state.shadowClipDirty = []; state.clipTransformController = null; state.duration = 0; state.playing = false; state.animationBounds = null; state.framingBounds = null; $('timeline').hidden = true; updatePlaybackButton(); $('scrub').value = '0';
    disposeSceneResources(world, {preserveTextures:[scene.environment, scene.background, state.activeEnvironment?.texture, state.activeEnvironment?.sourceTexture]});
    while (world.children.length) world.remove(world.children[0]);
    purposeFilter = null; $('authored-camera').replaceChildren(ui.option('Free camera', ''));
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
  let canCacheMotionBounds = false;
  async function fitMotion() {
    if (progressState || state.preparingAnimation) return;
    if (!state.actions.length || state.animationBounds) {
      fitBox(state.animationBounds ?? currentSceneBounds());
      return;
    }
    const token = state.generation;
    state.preparingAnimation = true;
    $('timeline').inert = true;
    $('fit-motion-btn').disabled = true;
    status('Sampling motion bounds…');
    profileMarker('motion bounds start');
    try {
      const bounds = await sampleAnimationBounds({root:world, mixer:state.mixer, actions:state.actions,
        useCachedStaticBounds:canCacheMotionBounds, isCancelled:() => token !== state.generation,
        onProgress:(current, total) => {
          if (token === state.generation) status(`Sampling motion bounds: clip ${current} / ${total}`);
        }});
      if (token !== state.generation) return;
      state.animationBounds = bounds;
      fitBox(bounds);
      status('Framed the sampled animation range.');
    } catch (error) {
      if (token === state.generation && error?.name !== 'AbortError') {
        status(`Could not frame animation: ${error.message}`);
      }
    } finally {
      profileMarker('motion bounds end');
      if (token === state.generation) {
        state.preparingAnimation = false;
        $('timeline').inert = false;
        $('fit-motion-btn').disabled = false;
        invalidateRender();
      }
    }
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
    if (mode === 'all') return fitMotion();
    if (!state.preparingAnimation) fitBox(currentSceneBounds());
  }
  function fitBox(box) {
    if (box.isEmpty()) return;
    state.framingBounds = box.clone();
    const size = box.getSize(new THREE.Vector3()); const center = box.getCenter(new THREE.Vector3()); const radius = Math.max(size.length() * 0.5, 0.1); const floorY = box.min.y - radius * 0.01; grid.position.y = floorY; groundPlane.position.set(center.x, floorY - radius * 0.002, center.z); groundPlane.scale.setScalar(radius * 8); camera.near = Math.max(radius / 100, 0.001); camera.far = radius * 100; camera.updateProjectionMatrix(); const fitDistance = radius / Math.sin(THREE.MathUtils.degToRad(camera.fov * 0.5)) * 1.12; const viewDirection = new THREE.Vector3(1.4, .9, 1.6).normalize(); camera.position.copy(center).addScaledVector(viewDirection, fitDistance); camera.lookAt(center); controls.target.copy(center); controls.update(); updateEnvironmentDisplay();
  }
  function environmentIntensity(environment = state.activeEnvironment) {
    const authored = environment?.intensity ?? 1;
    const solid = environment === state.domeEnvironment && environment?.constantColor;
    const peak = solid ? Math.max(...environment.constantColor, 0) : 0;
    const gain = solid && $('balance-usd-dome').checked && authored * peak > 1
      ? 1 / peak : authored;
    return gain * state.environmentIntensity;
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
    scene.environmentIntensity = environmentIntensity(environment);
    $('balance-dome-control').hidden = !(environment && environment === state.domeEnvironment && environment.constantColor);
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
    const authoredDome = environment && environment === state.domeEnvironment;
    key.intensity = authoredDome ? 0 : 1.1 * state.environmentIntensity;
    key.visible = !authoredDome;
    fillLight.visible = !authoredDome;
    world.traverse((object) => {
      if (object.isMesh) { object.castShadow = true; object.receiveShadow = true; }
      const materials = Array.isArray(object.material) ? object.material : [object.material];
      materials.forEach((material) => { if (material && 'envMapIntensity' in material) material.envMapIntensity = environmentIntensity(environment); });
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
        if ('envMapIntensity' in material) material.envMapIntensity = environmentIntensity(environment);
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
        sourceTexture = await new HDRLoader().loadAsync(new URL('./assets/textures/goegap_1k.hdr', baseURI).href);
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
    // A large scene can spend seconds in each shadow-map render. Defer its
    // first draw until textures finish instead of redrawing for every image.
    state.deferRenderUntilTextures = (built.textureManager?.total || 0) >= 64
      || (layer.numMeshes?.() || 0) >= 1000;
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
      state.mixer = new THREE.AnimationMixer(world); state.mixer.timeScale = state.animationFPS * state.playbackSpeed; state.actions = state.clips.map((clip) => state.mixer.clipAction(clip)); $('clip-select').replaceChildren(...state.clips.map((clip, i) => ui.option(clip.name || `Clip ${i}`, String(i)))); syncPlaybackActions(); state.playing = true; updatePlaybackButton();
    }
    buildDetail.animation = performance.now() - stageStart; stageStart = performance.now();
    // Keep animated targets, bones, and skinned meshes live; cache only local
    // matrices with no animation binding. World transforms still propagate.
    const cache = cacheViewerTransforms(rootNode, world, state.clips);
    canCacheMotionBounds = !cache.reason;
    $('fit-motion-btn').hidden = !state.actions.length;
    buildDetail.bounds = performance.now() - stageStart; stageStart = performance.now();
    profileMarker('batching start');
    if (!cache.reason) batchViewerPointInstances(rootNode);
    if (!cache.reason && $('multi-draw').checked && renderer.extensions.has('WEBGL_multi_draw')) batchViewerStaticMeshes(rootNode, {perObjectCulling:$('batch-culling').checked});
    buildDetail.batching = performance.now() - stageStart;
    profileMarker('batching end');
    stageStart = performance.now();
    purposeFilter = createPurposeFilter(rootNode); applyPurposeFilter();
    for (const [index, camera] of (layer.cameras || []).entries()) $('authored-camera').add(ui.option(camera.primPath || `Camera ${index + 1}`, String(index)));
    if (!cache.reason && state.actions.length) {
      state.clipTransformController = createClipTransformController(world, state.clips);
      if (allClipsEnabled()) state.clipTransformController?.restore();
      else state.clipTransformController?.select(0);
    }
    buildDetail.sceneControls = performance.now() - stageStart;
    profileMarker('initial pose fit start');
    stageStart = performance.now();
    fitScene('current'); updateStats(layer, 'references and payloads'); invalidateRender();
    buildDetail.initialFit = performance.now() - stageStart;
    profileMarker('initial pose fit end');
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
      await nextPaint();
      if (token !== state.generation) return;
      status(`Parsing ${filename}…`); await ensureLoader();
      if (token !== state.generation) return;
      setProgress('Composing', filename);
      await nextPaint();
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
          if (info.stage === 'root-read') {
            setProgress('Reading USD root layer', '', {loaded:info.loaded, total:info.total});
            return;
          }
          if (info.stage === 'native-load') {
            setProgress('Parsing and converting USD', info.message, info);
            return;
          }
          setProgress(info.assetPath ? 'Downloading' : 'Converting', info.assetPath || info.message || filename, info);
        }
      }, renderOptions: {materialDedup:$('material-dedup').checked, cacheMaterials:true, dedupGeometry:false, batchNodes:!openChess, scopeMeshCopies:true, lowMemoryMode:$('low-memory-mode').checked} };
      const record = await composeLayer(options);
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
      if (token === state.generation) {
        loadTimings.textures = await textureTiming;
        if (state.deferRenderUntilTextures && !state.clips.length && $('orbit-preview').checked && world.children.length) {
          orbitPreview = createPointInstanceOrbitPreview(world.children[0]);
          lastCameraMotion = -Infinity;
        }
        if (state.deferRenderUntilTextures) {
          pendingPresentation = token;
          setProgress('Rendering first frame');
        }
        state.deferRenderUntilTextures = false;
        key.shadow.needsUpdate = true;
        invalidateRender();
        showTimings(record.layer);
      }
    } finally {
      if (token === state.generation) {
        state.deferRenderUntilTextures = false;
        if (pendingPresentation !== token) endProgress();
        invalidateRender();
      }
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
      const budget = new AssetBudget(viewerAssetLimit(new URL(baseURI).hostname));
      if (files.length > 1) for (const item of files) budget.claim(item.webkitRelativePath || item.name, item.size);
      const rootFile = files.length > 1 ? chooseRootFile(files) : file;
      if (files.length === 1) budget.claim(rootFile.name, rootFile.size);
      progress({assetPath:rootFile.name, loaded:0, total:rootFile.size});
      await nextPaint();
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
      const budget = new AssetBudget(viewerAssetLimit(new URL(baseURI).hostname));
      const clean = new URL(url, baseURI);
      const resolver = new HttpAssetResolver(new URL('.', clean).href, budget,
        message => { if (token === state.generation) status(message); }, progress, {githubRawDependencies:true, signal:activeLoad.signal});
      const [, bytes] = await resolver.resolveAsync(clean.href);
      if (token === state.generation) loadTimings.download = performance.now() - loadTimings.start;
      if (token === state.generation) { sourceContext = {bytes, filename:clean.pathname.split('/').pop() || 'scene.usd', resolver, budget, label:clean.href, variantOverrides:{}}; $('variant-options').replaceChildren(); }
      await queueLoad(bytes, clean.pathname.split('/').pop() || 'scene.usd', resolver, budget, clean.href, token);
    } catch (error) { if (token === state.generation) { console.error(error); reportLoadError(error); } }
  }
  $('fit-btn').onclick = () => fitScene('current');
  $('fit-motion-btn').onclick = () => fitScene('all');
  $('save-image').onclick = async () => {
    if (state.preparingAnimation) { status('Preparing animation bounds…'); return; }
    try {
      if (orbitPreview?.setActive(false)) invalidateRender();
      renderer.render(scene, camera);
      const blob = await platform.capture();
      if (blob) ui.download(blob, 'lightusd-view.png');
      else status('Could not capture the current view.');
    } catch (error) { status(`Could not capture the current view: ${error.message}`); }
  };
  $('save-view').onclick = () => {
    const settings = {source:state.sourceName, camera:{position:camera.position.toArray(), quaternion:camera.quaternion.toArray(),
      target:controls.target.toArray(), fov:camera.fov, near:camera.near, far:camera.far},
      environment:{preset:state.environmentPreset, useDome:state.useDomeEnvironment && !!state.domeEnvironment, rotation:state.environmentRotation, intensity:state.environmentIntensity,
        backgroundIntensity:state.backgroundIntensity, backgroundBlur:state.backgroundBlur, backgroundVisible:state.backgroundVisible, balanceUsdDome:$('balance-usd-dome').checked,
        groundVisible:state.groundVisible, contactShadow:state.environmentShadow},
      display:{aov:state.aov, toneMap:state.toneMap, exposureEV:state.exposureEV,
        pixelRatio:renderer.getPixelRatio(), shadows:renderer.shadowMap.enabled ? key.shadow.mapSize.x : 0},
      animation:{clip:selectedAction()?.getClip().name || null, time:selectedAction()?.time || 0, fps:state.animationFPS, playAllClips:allClipsEnabled()},
      selection:selectedIdentity};
    ui.download(new Blob([JSON.stringify(settings, null, 2)], {type:'application/json'}), 'lightusd-view.json');
  };
  $('sample-select').onchange = (event) => { $('url-input').value = event.target.value; }; $('environment-select').onchange = (event) => selectEnvironment(event.target.value);
  $('balance-usd-dome').onchange = updateEnvironmentDisplay;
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
  function selectedAction() { return state.actions[Number($('clip-select').value)] || null; }
  function allClipsEnabled() { return $('play-all-clips').checked; }
  function updatePlaybackButton() {
    const suffix = allClipsEnabled() ? ' All' : '';
    $('play-btn').textContent = state.playing ? `Pause${suffix}` : `Play${suffix}`;
  }
  function syncPlaybackActions({resetSelected = false} = {}) {
    const selectedIndex = Number($('clip-select').value) || 0;
    if (allClipsEnabled()) state.clipTransformController?.restore();
    else state.clipTransformController?.select(selectedIndex);
    state.actions.forEach((action, index) => {
      if (allClipsEnabled() || index === selectedIndex) {
        if (resetSelected && index === selectedIndex) action.reset();
        action.play();
      } else {
        action.stop();
      }
    });
    const action = selectedAction();
    state.duration = action?.getClip().duration || 0;
    $('scrub').value = state.duration ? String((action?.time || 0) / state.duration) : '0';
    state.mixer?.update(0);
    if (selectedIdentity) updateSelectionHighlight();
    key.shadow.needsUpdate = true;
    invalidateRender();
  }
  $('play-btn').onclick = () => {
    state.playing = !state.playing;
    if (state.playing) syncPlaybackActions();
    updatePlaybackButton();
  };
  $('play-all-clips').onchange = () => {
    syncPlaybackActions();
    updatePlaybackButton();
  };
  $('speed-select').onchange = event => {
    state.playbackSpeed = Number(event.target.value);
    if (state.mixer) state.mixer.timeScale = state.animationFPS * state.playbackSpeed;
  };
  $('clip-select').onchange = () => {
    syncPlaybackActions({resetSelected:!allClipsEnabled()});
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
    invalidateRender();
  };

  const api = {
    loadFile, loadURL, reloadSource, resetViewer, fitScene, applyPurposeFilter,
    selectPrim, toggleTreePath, selectVariant,
    loadFolder: files => files.length && loadFile(chooseRootFile(files), files),
    state, world, renderer, key, camera,
    buildInfo: Object.freeze({html: HTML_BUILD_ID, wasm: WASM_BUILD_ID}),
    getPerformanceSettings: () => ({peakRssTargetMiB, lowMemoryMode: $('low-memory-mode').checked, playAllClips:allClipsEnabled()}),
    setProfiling(enabled) { profilingEnabled = Boolean(enabled); lastProfileStage = ''; profileFrameCount = 0; },
    setVisible(visible) { timer.reset(); if (visible) invalidateRender(); },
    resize() { resizeRenderer(); },
  };
  function resizeRenderer() {
    const width = Math.max(1, Math.floor(input.clientWidth));
    const height = Math.max(1, Math.floor(input.clientHeight));
    const ratio = $('pixel-ratio').value;
    const pixelRatio = ratio === 'auto' ? Math.min(platform.pixelRatio(), 2) : Number(ratio);
    renderer.setPixelRatio(pixelRatio);
    renderer.setSize(width, height, false);
    camera.aspect = width / height;
    camera.updateProjectionMatrix();
    invalidateRender();
  }
  const timer = new Timer();
  if (platform.visibilityDocument) timer.connect(platform.visibilityDocument);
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
      const shadowDirty = allClipsEnabled()
        ? state.shadowClipDirty.some(dirty => dirty !== false)
        : state.shadowClipDirty?.[Number($('clip-select').value)] !== false;
      if (shadowDirty) key.shadow.needsUpdate = true;
      if (state.duration && timestamp - lastTimelineUpdate >= 100) {
        $('scrub').value = String((state.actions[Number($('clip-select').value)]?.time || 0) / state.duration);
        lastTimelineUpdate = timestamp;
      }
    }
    controls.update();
    const previewing = !!orbitPreview && state.aov === 'beauty' && performance.now() - lastCameraMotion < 150;
    if (orbitPreview?.setActive(previewing)) {
      renderNeeded = true;
    }
    if (!state.preparingAnimation && !state.deferRenderUntilTextures && (renderNeeded || (state.playing && state.mixer))) {
      renderNeeded = false;
      const start = measure || platform.frame ? performance.now() : 0;
      const shadowDirty = key.shadow.needsUpdate;
      if (previewing) key.shadow.needsUpdate = false;
      try { renderer.render(scene, camera); }
      finally { if (previewing) key.shadow.needsUpdate = shadowDirty; }
      if (pendingPresentation === state.generation) {
        profileMarker('first complete frame submitted');
        endProgress();
      }
      renderMs = start ? performance.now() - start : 0;
      platform.frame?.(renderer.info.render, renderMs);
      if (traceFrame) profileMarker('render submitted');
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
  void selectEnvironment($('environment-select').value || 'goegap');
  applyDisplayTransform();
  invalidateRender();

  resizeRenderer();
  return api;
}
