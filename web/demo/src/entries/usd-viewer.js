import { createViewerProgress } from '../viewer-progress.js';
import { mountViewer } from '../viewer-markup.js';
import { controlEvents, createDOMViewerUI } from '../viewer-ui.js';
import {
  DEFAULT_PEAK_RSS_TARGET_MIB, LOW_MEMORY_MODE_STORAGE_KEY, PLAY_ALL_CLIPS_STORAGE_KEY,
  PEAK_RSS_TARGET_STORAGE_KEY, normalizePeakRssTargetMiB,
} from '../viewer-performance-settings.js';

const root = document.getElementById('demo-root');
mountViewer(root);
const $ = id => document.getElementById(id);
const viewport = $('viewport');
const displayProgress = createViewerProgress($);
const sidebar = root.querySelector('.info-panel');
const shading = [...sidebar.querySelectorAll('h2')].find(node => node.textContent === 'Shading');
for (const id of ['scene-panel', 'variant-panel', 'diagnostics-panel', 'performance-panel']) {
  sidebar.insertBefore($(id), shading);
}

function stored(key) {
  try { return localStorage.getItem(key); } catch { return null; }
}
function save(key, value) {
  try { localStorage.setItem(key, value); } catch { /* Storage may be disabled. */ }
}
$('rss-target-mib').value = stored(PEAK_RSS_TARGET_STORAGE_KEY) ?? DEFAULT_PEAK_RSS_TARGET_MIB;
$('low-memory-mode').checked = stored(LOW_MEMORY_MODE_STORAGE_KEY) !== 'false';
$('play-all-clips').checked = stored(PLAY_ALL_CLIPS_STORAGE_KEY) !== 'false';
$('low-memory-mode').addEventListener('change', event => save(LOW_MEMORY_MODE_STORAGE_KEY, event.target.checked));
$('play-all-clips').addEventListener('change', event => save(PLAY_ALL_CLIPS_STORAGE_KEY, event.target.checked));
$('rss-target-mib').addEventListener('change', event => {
  event.target.value = normalizePeakRssTargetMiB(event.target.value);
  save(PEAK_RSS_TARGET_STORAGE_KEY, event.target.value);
});

let worker, engine, canvas, ready, pendingMove, moveInFlight;
let request = 0, loading = 0, lastSource, profiling = false;
let workerReady = false, workerLoading = false, needsSourceReplay = false;
const pending = new Map();
const ui = createDOMViewerUI((method, ...args) => invoke(method, ...args));
const workerOperations = new Set(['tree', 'selected', 'variants', 'download']);
const settings = [
  'pixel-ratio', 'shadow-quality', 'environment-select', 'use-dome-environment', 'balance-usd-dome',
  'environment-rotation', 'environment-intensity', 'background-intensity', 'background-blur',
  'background-visible', 'ground-visible', 'environment-shadow', 'aov-select', 'tone-map-select', 'exposure',
];
const extraFields = ['material-dedup', 'multi-draw', 'orbit-preview', 'batch-culling', 'texture-concurrency',
  'low-memory-mode', 'usdz-memory', 'performance-panel', 'url-input', 'load-error-dialog'];
const viewportSize = () => ({
  rect:canvas.getBoundingClientRect().toJSON(),
  width:canvas.clientWidth,
  height:canvas.clientHeight,
  ratio:devicePixelRatio,
});
function fields(ids) {
  return Object.fromEntries(ids.map(id => {
    const {value, checked, open} = $(id);
    return [id, {value, checked, open}];
  }));
}
function applyField({id, operation, args}) {
  const node = $(id);
  switch (operation) {
    case 'set': node[args[0]] = args[1]; break;
    case 'options': node.replaceChildren(...args[0].map(([label, value]) => new Option(label, value))); break;
    case 'addOption': node.add(new Option(...args)); break;
    case 'dialog':
      if (node.open !== args[0]) {
        if (args[0]) node.showModal();
        else node.close();
      }
      break;
  }
}

function discardWorker() {
  worker?.terminate();
  worker = null;
  workerReady = workerLoading = false;
  displayProgress(null);
  pendingMove = null;
  moveInFlight = false;
  for (const resolve of pending.values()) resolve();
  pending.clear();
}

function makeCanvas() {
  canvas = document.createElement('canvas');
  canvas.style.touchAction = 'none';
  viewport.replaceChildren(canvas);
}

async function startFallback(reason = '') {
  makeCanvas();
  const {startViewer} = await import('../viewer-engine.js');
  engine = startViewer({
    ui, canvas, input:canvas, baseURI:document.baseURI, pixelRatio:() => devicePixelRatio,
    nextPaint:() => new Promise(resolve => requestAnimationFrame(resolve)),
    capture:() => new Promise(resolve => canvas.toBlob(resolve, 'image/png')),
    visibilityDocument:document,
    progress: displayProgress,
    frame:recordFrame,
  });
  $('rendering-mode').textContent = reason ? `Main thread rendering (${reason})` : 'Main thread rendering';
  Object.assign(window.__usdViewer, {
    fitScene:engine.fitScene, state:engine.state, world:engine.world, renderer:engine.renderer, key:engine.key, camera:engine.camera,
  });
  restoreSettings();
}

function restoreSettings() {
  for (const id of settings) dispatchControl(id, controlEvents[id]);
  if (profiling) invoke('setProfiling', true);
}

function recordFrame(info) {
  window.__usdViewer.lastFrame = {...info};
}

function forwardInput(event) {
  if (event.type === 'contextmenu') { event.preventDefault(); return; }
  if (!worker) return;
  if (event.type === 'wheel') event.preventDefault();
  if (event.type === 'pointerdown') canvas.setPointerCapture(event.pointerId);
  const properties = {};
  for (const key of ['pointerId', 'pointerType', 'buttons', 'button', 'clientX', 'clientY',
    'pageX', 'pageY', 'deltaX', 'deltaY', 'deltaMode', 'ctrlKey', 'metaKey', 'shiftKey', 'altKey', 'key']) {
    if (event[key] !== undefined) properties[key] = event[key];
  }
  const message = {type:'pointer', event:event.type, properties};
  if (event.type === 'pointermove') {
    pendingMove = message;
    flushMove();
  } else {
    // Send the final drag position before pointerup, even when a move is in flight.
    if (pendingMove) worker.postMessage(pendingMove);
    pendingMove = null;
    worker.postMessage(message);
  }
}

function flushMove() {
  if (!pendingMove || moveInFlight || !worker) return;
  moveInFlight = true;
  worker.postMessage({...pendingMove, acknowledge:true});
  pendingMove = null;
}

function startWorker() {
  makeCanvas();
  $('rendering-mode').textContent = 'Starting rendering worker…';
  return new Promise((resolve, reject) => {
    let initialized = false;
    const current = new Worker(new URL('../viewer-render-worker.js', import.meta.url), {type:'module'});
    worker = current;
    const timeout = setTimeout(() => fail('Worker startup timed out.'), 15000);
    function fail(message) {
      if (worker !== current) return;
      clearTimeout(timeout);
      discardWorker();
      if (!initialized) reject(new Error(message));
      else {
        needsSourceReplay = true;
        window.__usdViewer.lastFrame = null;
        $('status').textContent = `${message} Reload to restore the scene.`;
        ready = startRendering();
      }
    }
    current.onerror = event => fail(event.message || 'The rendering worker stopped.');
    current.onmessageerror = () => fail('The rendering worker sent an unreadable message.');
    current.onmessage = ({data}) => {
      if (worker !== current) return;
      switch (data.type) {
        case 'ready':
          initialized = workerReady = true;
          clearTimeout(timeout);
          $('rendering-mode').textContent = 'Offscreen rendering (worker)';
          restoreSettings();
          resolve();
          break;
        case 'field': applyField(data); break;
        case 'ui': if (workerOperations.has(data.operation)) ui[data.operation](...data.args); break;
        case 'frame': recordFrame(data.info); break;
        case 'progress':
          workerLoading = Boolean(data.value);
          displayProgress(data.value);
          break;
        case 'pointerAck': moveInFlight = false; flushMove(); break;
        case 'fatal': fail(data.message); break;
        case 'error': $('status').textContent = `Failed: ${data.message}`; break;
      }
      if (data.request) {
        pending.get(data.request)?.();
        pending.delete(data.request);
      }
    };
    try {
      const offscreen = canvas.transferControlToOffscreen();
      current.postMessage({
        type:'init', canvas:offscreen, ...viewportSize(), baseURI:document.baseURI,
        fields:fields([...Object.keys(controlEvents), ...extraFields]), purposes:[...ui.purposes()],
      }, [offscreen]);
      for (const type of ['pointerdown', 'pointermove', 'pointerup', 'pointercancel', 'wheel', 'contextmenu']) {
        canvas.addEventListener(type, forwardInput, {passive:false});
      }
    } catch (error) { fail(error.message); }
  });
}

async function startRendering() {
  if (!new URLSearchParams(location.search).has('main-thread') &&
      typeof HTMLCanvasElement.prototype.transferControlToOffscreen === 'function' && typeof Worker === 'function') {
    try { await startWorker(); return; }
    catch (error) { await startFallback(error.message); return; }
  }
  await startFallback();
}

function dispatchControl(id, event) {
  if (engine) {
    // Native listeners already handle real DOM events in the fallback.
    if (event && settings.includes(id)) $(id)[`on${event}`]?.({target:$(id), currentTarget:$(id)});
    return;
  }
  worker?.postMessage({type:'controls', id, event,
    fields:fields(id ? [id, ...extraFields] : extraFields),
    purposes:id ? undefined : [...ui.purposes()]});
}

function invoke(method, ...args) {
  if (engine) return engine[method](...args);
  if (!worker) return;
  const id = ++request;
  return new Promise(resolve => {
    pending.set(id, resolve);
    worker.postMessage({type:'call', method, args, request:id});
  });
}

let generation = 0;
async function changeScene(method, ...args) {
  const token = ++generation;
  if (workerReady && (loading || workerLoading)) {
    discardWorker();
    ready = startRendering();
  }
  loading = token;
  window.__usdViewer.lastFrame = null;
  $('timeline').hidden = true;
  try {
    await ready;
    if (token === generation) {
      if (!engine) dispatchControl();
      await invoke(method, ...args);
    }
  } finally {
    if (token === generation) loading = 0;
  }
}

function openSource(method, ...args) {
  needsSourceReplay = false;
  lastSource = [method, ...args];
  return changeScene(method, ...args);
}

window.__usdViewer = {
  loadFile: (...args) => openSource('loadFile', ...args),
  loadFolder: files => openSource('loadFolder', [...files]),
  loadURL: url => openSource('loadURL', url),
  buildInfo: Object.freeze({html:__LIGHTUSD_HTML_BUILD_ID__, wasm:__LIGHTUSD_WASM_BUILD_ID__}),
  getPerformanceSettings: () => ({
    peakRssTargetMiB:normalizePeakRssTargetMiB($('rss-target-mib').value),
    lowMemoryMode:$('low-memory-mode').checked, playAllClips:$('play-all-clips').checked,
  }),
  setProfiling(enabled) { profiling = Boolean(enabled); return invoke('setProfiling', profiling); },
  lastFrame:null,
};
ready = startRendering();

for (const [id, type] of Object.entries(controlEvents)) {
  $(id).addEventListener(type, () => { if (!engine) dispatchControl(id, type); });
}
for (const id of extraFields) {
  for (const event of ['input','change','toggle','close']) {
    $(id).addEventListener(event, () => { if (!engine) dispatchControl(id); });
  }
}
for (const input of root.querySelectorAll('[data-purpose]')) {
  input.addEventListener('change', () => engine ? engine.applyPurposeFilter() : dispatchControl());
}

$('open-btn').onclick = () => $('file-input').click();
$('folder-btn').onclick = () => $('folder-input').click();
$('file-input').onchange = () => {
  const file = $('file-input').files[0];
  if (file) openSource('loadFile', file);
  $('file-input').value = '';
};
$('folder-input').onchange = () => {
  const files = [...$('folder-input').files];
  if (files.length) openSource('loadFolder', files);
  $('folder-input').value = '';
};
$('url-btn').onclick = () => {
  const url = $('url-input').value.trim();
  if (url) openSource('loadURL', url);
};
$('reload-btn').onclick = () => {
  if (lastSource && (needsSourceReplay || loading || workerLoading || $('stat-source').textContent === '—')) openSource(...lastSource);
  else changeScene('reloadSource');
};
$('clear-btn').onclick = () => { lastSource = null; changeScene('resetViewer'); };

const drop = $('drop-zone');
viewport.ondragover = event => { event.preventDefault(); drop.classList.add('active'); };
viewport.ondragleave = () => drop.classList.remove('active');
viewport.ondrop = event => {
  event.preventDefault();
  drop.classList.remove('active');
  const files = [...(event.dataTransfer?.files || [])];
  if (files.length) openSource('loadFolder', files);
};

const resize = () => {
  if (engine) engine.resize();
  else worker?.postMessage({type:'resize', ...viewportSize()});
};
new ResizeObserver(resize).observe(viewport);
window.addEventListener('resize', resize);
document.addEventListener('visibilitychange', () => invoke('setVisible', !document.hidden));
for (const type of ['keydown', 'keyup']) {
  window.addEventListener(type, event => {
    if (worker && event.key === 'Control') forwardInput(event);
    if (type !== 'keydown' || event.ctrlKey || event.metaKey || event.altKey || event.repeat ||
        event.target.matches?.('input,select,textarea,[contenteditable]')) return;
    const key = event.key.toLowerCase();
    if (key === 'f' || key === 'a') {
      event.preventDefault();
      invoke('fitScene', key === 'a' ? 'all' : 'current');
    }
  });
}
