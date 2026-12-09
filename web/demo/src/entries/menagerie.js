import { menagerieViewer as viewer } from 'lightusd-js/urdf.js';
import catalog from '../menagerie-catalog.json';
import { downloadModel, modelLabel, modelURL } from '../menagerie-models.js';

const $ = id => document.getElementById(id);
const panda = catalog.models.find(model => model.directory === 'franka_emika_panda');
let mode = 'physics', selected, selection, source, simulation, modulePromise;
let running = false, busy = false, lastFrame = 0, accumulator = 0;
let viewerQueue = Promise.resolve();
let localAssets = [];

function getMuJoCo() {
  if (!modulePromise) {
    const url = new URL('./mujoco/mujoco.js', document.baseURI);
    modulePromise = import(/* @vite-ignore */ url.href)
      .then(({ default: load }) => load({ locateFile: file => new URL(file, url).href }))
      .catch(error => {
        modulePromise = undefined;
        throw new Error('Full MuJoCo WASM could not initialize. Run npm run prepare:mujoco.', { cause: error });
      });
  }
  return modulePromise;
}

function queueViewer(operation) {
  const result = viewerQueue.then(operation);
  viewerQueue = result.catch(() => {});
  return result;
}

function setRunning(value) {
  running = value;
  lastFrame = 0;
  $('menagerie-play').textContent = value ? 'Pause simulation' : 'Play simulation';
}

function updateControls() {
  const live = mode === 'physics' && !!simulation && !busy;
  for (const id of ['menagerie-play', 'menagerie-reset', 'menagerie-mode']) $(id).disabled = !live;
  $('menagerie-mode').options[1].disabled = !live || !simulation.joints.length;
  $('menagerie-mode').options[2].disabled = !live || !simulation.base;
  $('physics-mode').disabled = busy;
  $('conversion-mode').disabled = busy;
  for (const id of ['urdfInput', 'assetInput', 'usdInput']) $(id).disabled = busy;
  $('convertToUSD').disabled = busy || !viewer.hasSource();
  $('convertToSource').disabled = busy || !viewer.hasUSD();
  $('exportSource').disabled = busy || !viewer.hasSource();
  for (const id of ['exportUSDA', 'exportUSDC', 'exportUSDZ']) $(id).disabled = busy || !viewer.hasUSD();
}

function resetTool() {
  $('menagerie-mode').value = 'off';
  gizmo.setMode('off');
}

function disposeSimulation() {
  if (!simulation) return;
  simulation.data.delete();
  simulation.model.delete();
  simulation = null;
}

function bindBodies(sim, model) {
  const { mj } = sim;
  const bodyType = mj.mjtObj.mjOBJ_BODY.value;
  sim.bodies = viewer.bodyNames().map(name => [name, mj.mj_name2id(sim.model, bodyType, name)])
    .filter(([, id]) => id > 0).sort((a, b) => a[1] - b[1]);
  sim.joints = model === panda ? viewer.jointNames().filter(name => /^joint[1-7]$/.test(name)).map(name => {
    const id = mj.mj_name2id(sim.model, mj.mjtObj.mjOBJ_JOINT.value, name);
    return [name, id < 0 ? -1 : sim.model.jnt_qposadr[id]];
  }).filter(([, address]) => address >= 0) : [];
  if (sim.joints.length !== 7) sim.joints = [];
}

async function makeSimulation(mj, { files, root, model }, signal) {
  const bytes = await Promise.all(files.map(file => file.arrayBuffer()));
  signal.throwIfAborted();
  const fs = mj.FS;
  const directory = '/menagerie';
  fs.mkdir(directory);
  let mjModel;
  try {
    fs.mount(mj.MEMFS, {}, directory);
    files.forEach((file, index) => {
      const path = `${directory}/${file.webkitRelativePath}`;
      fs.mkdirTree(path.slice(0, path.lastIndexOf('/')));
      fs.writeFile(path, new Uint8Array(bytes[index]));
    });
    mjModel = mj.MjModel.mj_loadXML(`${directory}/${root.webkitRelativePath}`);
  } finally {
    try { fs.unmount(directory); } finally { fs.rmdir(directory); }
  }
  if (!mjModel) throw new Error('MuJoCo could not compile this MJCF model.');
  let data;
  try {
    data = new mj.MjData(mjModel);
    const options = mjModel.opt;
    const timestep = options.timestep;
    options.delete();
    if (!(timestep > 0)) throw new Error('Invalid MuJoCo timestep.');
    const roots = Array.from(mjModel.body_parentid).flatMap((parent, id) => id && !parent ? [id] : []);
    const id = roots.length === 1 ? roots[0] : -1;
    let base;
    if (id > 0 && mjModel.body_mocapid[id] < 0) {
      const joint = mjModel.body_jntadr[id];
      const count = mjModel.body_jntnum[id];
      if (count === 0) base = { id, address: -1, start: mjModel.body_pos.slice(id * 3, id * 3 + 3) };
      else if (count === 1 && mjModel.jnt_type[joint] === 0) base = { id, address: mjModel.jnt_qposadr[joint] };
    }
    const sim = { mj, model: mjModel, data, timestep, base };
    bindBodies(sim, model);
    mj.mj_forward(mjModel, data);
    return sim;
  } catch (error) {
    data?.delete();
    mjModel.delete();
    throw error;
  }
}

function applyPose() {
  if (!simulation) return;
  const { bodies, data } = simulation;
  viewer.applyBodyPoses(bodies, data.xpos, data.xquat);
  $('simulation-time').textContent = `${data.time.toFixed(2)} s`;
}

function basePosition() {
  const { base, data } = simulation;
  const [x, y, z] = data.xpos.slice(base.id * 3, base.id * 3 + 3);
  return [x, z, -y];
}

const gizmo = viewer.setupGizmo(values => {
  if (!simulation) return;
  setRunning(false);
  const { joints, data, mj, model } = simulation;
  for (const [name, address] of joints) if (Number.isFinite(values[name])) data.qpos[address] = values[name];
  data.qvel.fill(0);
  mj.mj_forward(model, data);
  applyPose();
}, ([x, y, z]) => {
  if (!simulation?.base) return;
  setRunning(false);
  const { base, data, mj, model } = simulation;
  if (base.address >= 0) data.qpos.set([x, -z, y], base.address);
  else model.body_pos.set([x, -z, y], base.id * 3);
  data.qvel.fill(0);
  mj.mj_forward(model, data);
  applyPose();
}, basePosition, () => {
  for (const [name, address] of simulation.joints) viewer.setJointValue(name, simulation.data.qpos[address]);
});

function renderCatalog() {
  const query = $('model-search').value.trim().toLowerCase().replace(/[_-]/g, ' ');
  const rows = catalog.models.filter(model =>
    modelLabel(model).toLowerCase().includes(query) || model.directory.replace(/_/g, ' ').includes(query));
  $('model-list').replaceChildren(...rows.map(model => {
    const row = document.createElement('li');
    const button = document.createElement('button');
    if (model === selected) button.setAttribute('aria-current', 'true');
    const icon = document.createElement('span');
    icon.className = 'model-icon';
    if (model.thumbnail) {
      const image = document.createElement('img');
      image.src = modelURL(model, model.thumbnail);
      image.loading = 'lazy';
      image.alt = '';
      image.onerror = () => image.remove();
      icon.append(image);
    }
    button.append(icon, modelLabel(model));
    button.onclick = () => selectModel(model);
    row.append(button);
    return row;
  }));
  if (!rows.length) {
    const empty = document.createElement('li');
    empty.textContent = 'No matching models';
    $('model-list').append(empty);
  }
}

async function selectModel(model) {
  selection?.abort();
  const controller = new AbortController();
  selection = controller;
  const { signal } = controller;
  setRunning(false);
  resetTool();
  disposeSimulation();
  source = null;
  accumulator = 0;
  $('simulation-time').textContent = '0.00 s';
  selected = model;
  busy = true;
  updateControls();
  renderCatalog();
  $('model-name').textContent = modelLabel(model);
  $('model-source').href = `${catalog.repository}/tree/${catalog.revision}/${model.directory}`;
  $('model-license').hidden = !model.license;
  if (model.license) $('model-license').href = `${catalog.repository}/blob/${catalog.revision}/${model.directory}/${model.license}`;
  $('menagerie-load').hidden = true;
  const update = message => { if (!signal.aborted) viewer.status(message); };
  const engine = mode === 'physics' ? getMuJoCo().then(mj => ({ mj }), error => ({ error })) : null;
  try {
    await queueViewer(() => { if (!signal.aborted) viewer.clear(); });
    signal.throwIfAborted();
    update('Downloading Menagerie model…');
    const asset = await downloadModel(model, signal, update);
    await queueViewer(async () => {
      signal.throwIfAborted();
      await viewer.load(asset.files, asset.root);
      signal.throwIfAborted();
      source = asset;
    });
    if (mode === 'physics') await startSimulation(engine, signal, true);
  } catch (error) {
    if (!signal.aborted) {
      update(`Menagerie load failed: ${error.message}`);
      $('menagerie-load').hidden = false;
    }
  } finally {
    if (!signal.aborted) {
      busy = false;
      updateControls();
    }
  }
}

async function startSimulation(engine, signal, autoplay) {
  const { mj, error } = await engine;
  signal.throwIfAborted();
  if (error) throw error;
  viewer.status('Compiling the MuJoCo simulation…');
  simulation = await makeSimulation(mj, source, signal);
  applyPose();
  setRunning(autoplay);
  viewer.status(`${autoplay ? 'Simulating' : 'Paused'} ${source.root.name}`);
}

async function changeMode(next) {
  if (next === mode || busy) return;
  const signal = selection.signal;
  mode = next;
  setRunning(false);
  resetTool();
  busy = true;
  document.body.dataset.mode = mode;
  $('physics-mode').setAttribute('aria-pressed', String(mode === 'physics'));
  $('conversion-mode').setAttribute('aria-pressed', String(mode === 'conversion'));
  updateControls();
  try {
    await queueViewer(async () => {
      signal.throwIfAborted();
      viewer.setSplit(mode === 'conversion');
      if (!source) return;
      await viewer.load(source.files, source.root);
      signal.throwIfAborted();
      if (mode === 'physics' && simulation) {
        bindBodies(simulation, source.model);
        applyPose();
        viewer.status(`Paused ${source.root.name}`);
      } else if (mode === 'physics') {
        await startSimulation(getMuJoCo().then(mj => ({ mj })), signal, false);
      }
    });
  } catch (error) {
    if (!signal.aborted) viewer.status(`Menagerie load failed: ${error.message}`);
  } finally {
    if (!signal.aborted) {
      busy = false;
      updateControls();
    }
  }
}

async function conversion(action) {
  if (busy || mode !== 'conversion') return;
  const signal = selection.signal;
  busy = true;
  updateControls();
  try {
    await queueViewer(() => { signal.throwIfAborted(); return action(); });
  } catch (error) {
    if (!signal.aborted) viewer.status(`Conversion failed: ${error.message}`);
  } finally {
    if (!signal.aborted) {
      busy = false;
      updateControls();
    }
  }
}

$('assetInput').onchange = event => {
  localAssets = Array.from(event.target.files);
  viewer.status(`${localAssets.length} asset files selected. Open an MJCF or USD file.`);
};
$('urdfInput').onchange = event => {
  const root = event.target.files[0];
  event.target.value = '';
  if (root) conversion(() => viewer.load(localAssets, root));
};
$('usdInput').onchange = event => {
  const file = event.target.files[0];
  event.target.value = '';
  if (file) conversion(() => viewer.loadUSD(file, localAssets));
};
$('convertToUSD').onclick = () => conversion(() => viewer.toUSD());
$('convertToSource').onclick = () => conversion(() => viewer.toMJCF());
$('physics-mode').onclick = () => changeMode('physics');
$('conversion-mode').onclick = () => changeMode('conversion');
$('model-search').oninput = renderCatalog;
$('menagerie-load').onclick = () => selectModel(selected);
$('menagerie-mode').onchange = event => {
  const tool = event.target.value;
  if (tool !== 'off') setRunning(false);
  gizmo.setMode(tool);
};
$('menagerie-play').onclick = () => {
  resetTool();
  setRunning(!running);
};
$('menagerie-reset').onclick = () => {
  if (!simulation) return;
  resetTool();
  const { mj, model, data, base } = simulation;
  if (base?.start) model.body_pos.set(base.start, base.id * 3);
  mj.mj_resetData(model, data);
  mj.mj_forward(model, data);
  accumulator = 0;
  applyPose();
};

window.__menagerieControls = {
  moveBy: delta => gizmo.moveBy(delta),
  hand: () => gizmo.hand(),
  target: () => gizmo.target(),
  qpos: () => simulation ? Array.from(simulation.data.qpos) : [],
  base: () => simulation?.base ? Array.from(simulation.data.xpos.slice(simulation.base.id * 3, simulation.base.id * 3 + 3)) : [],
};

function tick(now) {
  requestAnimationFrame(tick);
  if (!running || !simulation || mode !== 'physics') return;
  if (lastFrame) accumulator += Math.min((now - lastFrame) / 1000, 0.05);
  lastFrame = now;
  const { mj, model, data, timestep } = simulation;
  let steps = 0;
  while (accumulator >= timestep && steps < 50) {
    mj.mj_step(model, data);
    accumulator -= timestep;
    steps++;
  }
  if (steps) applyPose();
}
requestAnimationFrame(tick);
selectModel(panda);
