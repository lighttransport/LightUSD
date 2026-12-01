// SPDX-License-Identifier: Apache-2.0
import {createRenderer} from 'lightusd-js/src/webgpu-mtlx/renderer.js';
import {loadScene} from '../webgpu-viewer/source.js';

const $ = id => document.getElementById(id);
const viewport = $('viewport');
const diagnostics = new Set();
const state = window.__webgpuViewer = {mode: 'raster', ready: false, revision: 0, samples: 0, paused: false, errors: []};
const params = new URLSearchParams(location.search);
const maxSamples = Math.max(1, Math.min(256, Number.parseInt(params.get('samples'), 10) || 64));
let source, scene, camera, renderer, canvas, activeLoad, frame;
let loading = false, capturing = false;
let animationFrame = 0, rendering = -1, dirty = false;
let generation = 0, edits = new Map(), dragging;

function warn(message) {
  if (diagnostics.has(message)) return;
  diagnostics.add(message);
  const panel = $('diagnostics'), item = document.createElement('li');
  item.textContent = message;
  panel.querySelector('ul').append(item);
  panel.hidden = false;
}
function setStatus(message, preparing = false) {
  const status = $('status');
  status.textContent = message;
  status.parentElement.toggleAttribute('data-preparing', preparing);
}
function report(error) {
  const message = error.message || String(error);
  state.errors.push(message);
  updatePauseButton();
  if ($('status').parentElement.hasAttribute('data-preparing')) setStatus('Rendering stopped');
  $('error').textContent = message;
  $('error').hidden = false;
}
function clearError() {
  $('error').hidden = true;
  state.errors = [];
}
function resize() {
  if (!renderer || !canvas) return;
  const rect = viewport.getBoundingClientRect(), ratio = Math.min(devicePixelRatio, 1.5);
  const width = Math.max(1, Math.min(1440, Math.floor(rect.width * ratio)));
  const height = Math.max(1, Math.min(1440, Math.floor(width / (source?.look ? 1 : rect.width / Math.max(rect.height, 1)))));
  if (width !== canvas.width || height !== canvas.height) {
    renderer.resize(width, height);
    invalidate();
  }
}
const resizeObserver = new ResizeObserver(resize);
resizeObserver.observe(viewport);

async function makeRenderer(mode, target) {
  if (mode === 'mutracer') {
    const {createMuTracer} = await import('../webgpu-viewer/mutracer.js');
    return createMuTracer(target, {maxSamples, warn: message => { if (target === canvas) warn(message); }});
  }
  const instance = await createRenderer(target, {
    lightRT: mode === 'lightrt', rasterOnly: mode === 'raster', maxSamples, resolutionScale: mode === 'raster' ? 1 : 0.5,
    rasterShadows: params.get('rasterShadows') === '1',
    ...(source?.look ? {textureMaxBytes: 96 * 1024 * 1024} : {}),
  });
  instance.setMode('realtime');
  instance.addEventListener('diagnostic', event => { if (target === canvas) warn(event.detail); });
  instance.addEventListener('progress', event => {
    if (target !== canvas || typeof event.detail !== 'string') return;
    state.compilation = {scene: instance.stats.sceneCompilation, physical: instance.stats.physicalCompilation};
    setStatus(event.detail, true);
  });
  const selectPath = () => {
    if (mode === 'lightrt') instance.setMode(instance.scene.requiresSpectral
      ? 'path-spectral' : instance.scene.requiresPhysical ? 'path-physical' : 'path-preview');
  };
  return {
    get samples() { return instance.samples; },
    get adapter() { return instance.stats.adapter; },
    get integrator() { return instance.mode; },
    get frameMilliseconds() { return instance.stats.milliseconds; },
    get compilation() {
      return {scene: instance.stats.sceneCompilation, physical: instance.stats.physicalCompilation};
    },
    async loadScene(next) {
      await instance.loadScene(next);
      selectPath();
    },
    async setMaterialDocument(document, index) {
      await instance.setMaterialDocument(document, index);
      selectPath();
    },
    setCamera: next => instance.setCamera(next),
    setExposure: exposure => instance.setOptions({exposure}),
    resize(width, height) { target.width = width; target.height = height; },
    frame: () => instance.renderStep(),
    async capture() { return (await instance.capture({format: 'png', advance: !state.paused})).bytes; },
    dispose: () => instance.dispose(),
  };
}

function updatePauseButton() {
  const button = $('pause-samples');
  button.hidden = state.mode === 'raster';
  button.disabled = !state.ready || !state.frames || state.errors.length > 0
    || (!state.paused && state.samples >= maxSamples);
  button.textContent = state.paused ? 'Resume' : 'Pause';
}

function showFrameStatus() {
  const name = state.integrator === 'path-preview' ? 'LightRT preview' : $('backend').selectedOptions[0].text;
  let status = `${name} · ${scene.indices.length / 3} triangles`;
  if (state.mode !== 'raster') status += ` · ${state.samples}/${maxSamples} spp`;
  if (state.paused) status += ' · Paused';
  setStatus(status);
  updatePauseButton();
}

function invalidate() {
  dirty = true;
  if (animationFrame || rendering === generation || !state.ready || capturing || state.paused) return;
  animationFrame = requestAnimationFrame(() => {
    animationFrame = 0;
    void renderLoop(generation);
  });
}

async function renderLoop(token) {
  if (token !== generation || !state.ready || capturing || state.paused) return;
  const current = renderer;
  rendering = token;
  dirty = false;
  try {
    frame = current.frame();
    await frame;
    if (token !== generation) return;
    state.samples = current.samples;
    state.integrator = current.integrator;
    state.compilation = current.compilation;
    state.frameMilliseconds = current.frameMilliseconds;
    state.frames++;
    showFrameStatus();
  } catch (error) {
    if (token === generation) report(error);
  } finally {
    if (rendering === token) rendering = -1;
    if (token === generation && !state.errors.length && (dirty || state.mode !== 'raster' && state.samples < maxSamples)) {
      invalidate();
    }
  }
}

async function startRenderer(token) {
  if (token !== generation || !scene) return;
  const mode = $('backend').value;
  state.ready = false;
  state.samples = 0;
  state.frames = 0;
  state.mode = mode;
  state.paused = false;
  updatePauseButton();
  setStatus(`Preparing ${$('backend').selectedOptions[0].text}…`, true);
  const old = renderer;
  renderer = null;
  canvas = null;
  old?.dispose();
  if (token !== generation) return;
  const target = document.createElement('canvas');
  const current = await makeRenderer(mode, target);
  try {
    if (token !== generation) return;
    viewport.replaceChildren(target);
    canvas = target;
    renderer = current;
    resize();
    current.setExposure(Number($('exposure').value));
    const materials = scene.materials.map((material, index) => edits.get(index) ?? material);
    await current.loadScene({...scene, materials});
    if (token !== generation) return;
    current.setCamera(camera);
    state.adapter = current.adapter;
    state.ready = true;
    invalidate();
  } finally {
    if (token !== generation || !state.ready) current.dispose();
  }
}

async function open(next) {
  activeLoad?.abort();
  const controller = activeLoad = new AbortController();
  const token = ++generation;
  state.ready = false;
  state.paused = false;
  updatePauseButton();
  loading = true;
  clearError();
  setStatus('Loading USD…', true);
  try {
    const loaded = await loadScene(next, controller.signal, message => {
      if (token === generation) setStatus(message, true);
    });
    if (token !== generation) return;
    scene = loaded;
    source = next;
    camera = structuredClone(scene.camera);
    edits = new Map();
    diagnostics.clear();
    $('diagnostics').hidden = true;
    $('diagnostics').querySelector('ul').replaceChildren();
    if (scene.authored.geometryDiagnostic) warn(scene.authored.geometryDiagnostic);
    const usedMaterials = new Set(scene.materialIds);
    for (const item of scene.authored.translationDiagnostics) {
      if (usedMaterials.has(scene.authored.materialPaths[item.path])) warn(`${item.path} · ${item.error}`);
    }
    for (const item of scene.authored.textureDiagnostics) {
      const dimensions = item.resizedFrom && item.size
        ? ` (${item.resizedFrom.width}×${item.resizedFrom.height} → ${item.size.width}×${item.size.height})` : '';
      warn(`${item.url} · ${item.error || item.diagnostic}${dimensions}`);
    }
    const entries = scene.authored.materials.filter(item => usedMaterials.has(item.id));
    $('material').replaceChildren(...entries.map(({path, id}) => new Option(path || `Material ${id}`, id)));
    const surface = entries.find(item => scene.materials[item.id]?.nodes.some(node => node.category === 'open_pbr_surface')
      && /ShaderBallOpenPBR/i.test(item.path));
    if (surface) $('material').value = surface.id;
    $('material').disabled = !entries.length;
    updateInspector();
    loading = false;
    await startRenderer(token);
  } catch (error) {
    if (token === generation && !controller.signal.aborted) {
      setStatus('Scene unavailable');
      report(error);
    }
  } finally {
    if (token === generation) loading = false;
  }
}

function updateInspector() {
  const fields = $('parameters');
  fields.replaceChildren();
  $('reset-material').disabled = !scene || !$('material').value;
  if ($('reset-material').disabled) return;
  const index = Number($('material').value);
  const material = edits.get(index) ?? scene.materials[index];
  const group = document.createDocumentFragment();
  material.nodes.forEach((node, nodeIndex) => {
    const defaults = material.definitions?.[node.nodedef]?.inputs;
    const inputs = {...defaults, ...node.inputs};
    for (const [name, input] of Object.entries(inputs)) {
      if (!['float', 'integer', 'boolean', 'color3', 'color4', 'vector2', 'vector3', 'vector4'].includes(input.type)
        || input.value === undefined || input.value === '' || input.nodename || input.nodegraph || input.interfacename) continue;
      const label = document.createElement('label'), control = document.createElement('input');
      label.textContent = `${node.name} · ${name}`;
      control.type = input.type === 'boolean' ? 'checkbox' : /^(float|integer)$/.test(input.type) ? 'number' : 'text';
      control.step = input.type === 'integer' ? '1' : 'any';
      control.checked = input.value === true || input.value === 'true';
      control.value = input.value;
      control.dataset.input = name;
      control.onchange = () => {
        const value = control.type === 'checkbox' ? control.checked
          : control.type === 'number' ? control.valueAsNumber : control.value;
        if (!control.reportValidity() || (control.type === 'number' && !Number.isFinite(value))) return;
        const previous = edits.get(index) ?? scene.materials[index];
        const nodes = previous.nodes.slice();
        nodes[nodeIndex] = {...nodes[nodeIndex], inputs: {...nodes[nodeIndex].inputs, [name]: {...input, value}}};
        void setMaterial(index, {...previous, nodes});
      };
      label.append(control);
      group.append(label);
    }
  });
  fields.append(group);
}

async function setMaterial(index, next) {
  if (!state.ready || !renderer) return;
  const token = ++generation;
  const current = renderer;
  state.ready = false;
  state.paused = false;
  updatePauseButton();
  state.frames = 0;
  state.samples = 0;
  clearError();
  setStatus('Updating material…', true);
  try {
    if (frame) await frame.catch(() => {});
    if (token !== generation) return;
    await current.setMaterialDocument(next ?? scene.materials[index], index);
    if (token !== generation) return;
    state.revision++;
    if (next) edits.set(index, next);
    else edits.delete(index);
  } catch (error) {
    if (token === generation) report(error);
  } finally {
    if (token === generation) {
      state.ready = true;
      updateInspector();
      invalidate();
    }
  }
}

Object.defineProperty(state, 'capture', {value: async () => {
  if (!state.ready || capturing) throw new Error('Wait for a rendered frame');
  const current = renderer, token = generation;
  capturing = true;
  try {
    await frame;
    if (token !== generation) throw new Error('Capture superseded');
    const blob = new Blob([await current.capture()], {type: 'image/png'});
    return new Promise((resolve, reject) => {
      const reader = new FileReader();
      reader.onload = () => resolve(reader.result);
      reader.onerror = () => reject(reader.error);
      reader.readAsDataURL(blob);
    });
  } finally {
    capturing = false;
    if (dirty) invalidate();
  }
}});

$('pause-samples').onclick = () => {
  if ($('pause-samples').disabled) return;
  state.paused = !state.paused;
  showFrameStatus();
  if (!state.paused) invalidate();
};

$('backend').onchange = () => {
  if (!scene || !source || loading) return;
  clearError();
  const token = ++generation;
  void startRenderer(token).catch(error => { if (token === generation) report(error); });
};
$('look').onchange = event => void open({look: event.target.value});
$('url-form').onsubmit = event => {
  event.preventDefault();
  if ($('url').value) void open({url: $('url').value});
};
for (const id of ['files', 'folder']) {
  $(id).onchange = event => {
    const files = [...event.target.files];
    if (files.length) void open({files});
  };
}
$('material').onchange = updateInspector;
$('parameters').onsubmit = event => event.preventDefault();
$('reset-material').onclick = () => void setMaterial(Number($('material').value), null);
$('exposure').oninput = event => {
  renderer?.setExposure(Number(event.target.value));
  invalidate();
};
$('reset-camera').onclick = () => {
  if (!scene || !state.ready) return;
  camera = structuredClone(scene.camera);
  renderer.setCamera(camera);
  invalidate();
};

viewport.onpointerdown = event => {
  dragging = [event.clientX, event.clientY];
  viewport.setPointerCapture(event.pointerId);
};
viewport.onpointerup = viewport.onpointercancel = () => { dragging = null; };
function orbit(dx, dy, zoom = 1) {
  if (!camera || !state.ready) return;
  const [x, y, z] = camera.origin.map((value, i) => value - camera.target[i]);
  const radius = Math.hypot(x, y, z);
  const yaw = Math.atan2(x, z) - dx * .008;
  const pitch = Math.max(-1.5, Math.min(1.5, Math.asin(y / radius) + dy * .008));
  const offset = [Math.cos(pitch) * Math.sin(yaw), Math.sin(pitch), Math.cos(pitch) * Math.cos(yaw)];
  camera = {...camera, origin: camera.target.map((value, i) => value + radius * zoom * offset[i])};
  renderer.setCamera(camera);
  invalidate();
}
viewport.onpointermove = event => {
  if (!dragging) return;
  orbit(event.clientX - dragging[0], event.clientY - dragging[1]);
  dragging = [event.clientX, event.clientY];
};
viewport.addEventListener('wheel', event => {
  event.preventDefault();
  orbit(0, 0, Math.exp(Math.max(-500, Math.min(500, event.deltaY)) * .001));
}, {passive: false});
viewport.onkeydown = event => {
  const offset = {ArrowLeft: [-8, 0], ArrowRight: [8, 0], ArrowUp: [0, -8], ArrowDown: [0, 8]}[event.key];
  if (offset) { event.preventDefault(); orbit(...offset); }
};
window.addEventListener('pagehide', () => {
  generation++;
  activeLoad?.abort();
  resizeObserver.disconnect();
  cancelAnimationFrame(animationFrame);
  renderer?.dispose();
}, {once: true});
if (navigator.gpu) {
  const backend = params.get('backend');
  if (['raster', 'mutracer', 'lightrt'].includes(backend)) $('backend').value = backend;
  if (['plastic', 'gold', 'glass', 'bubblegum'].includes(params.get('look'))) $('look').value = params.get('look');
  void open(params.has('usd') ? {url: params.get('usd')} : {look: $('look').value});
}
else report(new Error('WebGPU is unavailable. Open this demo in Chrome on HTTPS or localhost.'));
