import { menagerieViewer as viewer } from 'lightusd-js/urdf.js';
import { preparePhysicsScene } from '../menagerie-ground.js';
import catalog from '../menagerie-catalog.json';
import { downloadModel, modelLabel, modelURL } from '../menagerie-models.js';
import { applySensorFrames, bindSensorFrames, moveSensor, resetSensors } from '../menagerie-sensors.js';
import pinnedClothXML from '../pinned-cloth.xml?raw';
import softBlockXML from '../soft-block.xml?raw';
import simpleArmXML from '../simple-arm.xml?raw';
import muscleArmXML from '../muscle-arm.xml?raw';

const $ = id => document.getElementById(id);
const panda = catalog.models.find(model => model.directory === 'franka_emika_panda');
const simpleArm = { directory: 'simple_arm', root: 'simple-arm.xml', xml: simpleArmXML };
const muscleArm = { directory: 'muscle_arm', root: 'muscle-arm.xml', xml: muscleArmXML };
const pinnedCloth = { directory: 'pinned_cloth', root: 'pinned-cloth.xml', xml: pinnedClothXML, physicsOnly: true };
const softBlock = { directory: 'soft_block', root: 'soft-block.xml', xml: softBlockXML, physicsOnly: true };
const models = [simpleArm, muscleArm, pinnedCloth, softBlock, ...catalog.models];
let mode = 'physics', selected, selection, source, simulation, modulePromise, flexGrab;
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
  $('menagerie-play').dataset.playing = String(value);
  $('menagerie-play-label').textContent = value ? 'Pause simulation' : 'Play simulation';
}

function updateBaseInfo() {
  const info = $('base-info');
  const base = mode === 'physics' && simulation?.base;
  if (base?.address === -1) {
    info.textContent = 'Fixed base. Moving it changes its anchor, so gravity affects movable joints but cannot drop the base.';
  } else if (base && $('menagerie-mode').value === 'base') {
    info.textContent = 'Moving the base pauses physics. Press Play simulation to let gravity act.';
  } else {
    info.textContent = '';
  }
  info.hidden = !info.textContent;
}

function showWork(message) {
  $('model-progress').removeAttribute('value');
  viewer.status(message);
}

function updateControls() {
  $('model-progress').hidden = !busy;
  updateBaseInfo();
  const live = mode === 'physics' && !!simulation && !busy;
  $('menagerie-actuation').hidden = !live || !simulation.actuators.length;
  $('muscle-demo').hidden = !live || !simulation.muscleDemo;
  $('flex-info').hidden = !live || !simulation.hasFlexSurface;
  $('menagerie-wind-control').hidden = !live || selected !== pinnedCloth;
  for (const id of ['menagerie-play', 'menagerie-reset', 'menagerie-mode', 'menagerie-gravity', 'menagerie-ground', 'menagerie-collisions']) $(id).disabled = !live;
  $('menagerie-mode').options[1].disabled = !live || !simulation.joints.length;
  $('menagerie-mode').options[2].disabled = !live || !simulation.base;
  const canEditSensors = live && simulation.sensorFrames.size > 0;
  $('menagerie-sensor-picker').hidden = !canEditSensors;
  $('menagerie-mode').options[3].disabled = $('menagerie-mode').options[4].disabled = !canEditSensors;
  $('physics-mode').disabled = busy;
  $('conversion-mode').disabled = busy || !!selected?.physicsOnly;
  for (const id of ['urdfInput', 'assetInput', 'usdInput']) $(id).disabled = busy;
  $('convertToUSD').disabled = busy || !viewer.hasSource();
  $('convertToSource').disabled = busy || !viewer.hasUSD();
  $('exportSource').disabled = busy || !viewer.hasSource();
  for (const id of ['exportUSDA', 'exportUSDC', 'exportUSDZ']) $(id).disabled = busy || !viewer.hasUSD();
}

function resetTool() {
  softBodyDrag.cancel();
  $('menagerie-mode').value = 'off';
  gizmo.setMode('off');
  updateBaseInfo();
}

function disposeSimulation() {
  if (!simulation) return;
  simulation.sensorScratch?.delete();
  simulation.data.delete();
  simulation.model.delete();
  simulation = null;
}

function tendonActuators(mj, model) {
  const types = model.actuator_trntype;
  const targets = model.actuator_trnid;
  const limited = model.actuator_ctrllimited;
  const ranges = model.actuator_ctrlrange;
  const gains = model.actuator_gaintype;
  const tendonTransmission = mj.mjtTrn.mjTRN_TENDON.value;
  const muscleGain = mj.mjtGain.mjGAIN_MUSCLE.value;
  const actuators = [];
  for (let id = 0; id < model.nu; id++) {
    if (types[id] !== tendonTransmission) continue;
    const tendon = targets[2 * id];
    const muscle = gains[id] === muscleGain;
    const range = limited[id] ? [ranges[2 * id], ranges[2 * id + 1]] : muscle ? [0, 1] : null;
    const name = mj.mj_id2name(model, mj.mjtObj.mjOBJ_ACTUATOR.value, id) || `Actuator ${id + 1}`;
    const tendonName = mj.mj_id2name(model, mj.mjtObj.mjOBJ_TENDON.value, tendon) || `Tendon ${tendon + 1}`;
    actuators.push({ id, tendon, muscle, range, label: `${name} · ${tendonName}` });
  }
  return actuators;
}

function renderActuatorOptions() {
  const picker = $('tendon-actuator');
  const query = $('actuator-search').value.trim().toLowerCase();
  const active = simulation.actuator;
  const matches = simulation.actuators.filter(item => item === active || item.label.toLowerCase().includes(query));
  picker.replaceChildren(new Option(matches.length ? 'Choose an actuator' : 'No matching actuators', ''));
  for (const item of matches) picker.add(new Option(item.label, String(item.id)));
  picker.value = active ? String(active.id) : '';
}

function syncActuatorControl() {
  const { actuator, data } = simulation;
  $('actuator-control').hidden = $('actuator-readouts').hidden = !actuator;
  if (!actuator) return;
  const { id, muscle, range } = actuator;
  $('actuator-control-label').textContent = muscle ? 'Excitation' : 'Control';
  const slider = $('actuator-slider');
  const value = $('actuator-value');
  slider.hidden = !range;
  value.hidden = !!range;
  if (range) {
    [slider.min, slider.max] = range;
    slider.value = data.ctrl[id];
  } else {
    value.value = data.ctrl[id];
  }
  $('actuator-command').textContent = range ? data.ctrl[id].toPrecision(3) : '';
}

function bindBodies(sim, model) {
  const { mj } = sim;
  const bodyType = mj.mjtObj.mjOBJ_BODY.value;
  sim.bodies = viewer.bodyNames().map(name => [name, mj.mj_name2id(sim.model, bodyType, name)])
    .filter(([, id]) => id > 0).sort((a, b) => a[1] - b[1]);
  const jointCount = model === simpleArm ? 3 : model === panda ? 7 : 0;
  sim.joints = jointCount ? viewer.jointNames().filter(name => /^joint[1-7]$/.test(name)).map(name => {
    const id = mj.mj_name2id(sim.model, mj.mjtObj.mjOBJ_JOINT.value, name);
    return [name, id < 0 ? -1 : sim.model.jnt_qposadr[id]];
  }).filter(([, address]) => address >= 0) : [];
  if (sim.joints.length !== jointCount) sim.joints = [];
}

function bindSensors(sim) {
  sim.sensorFrames = bindSensorFrames(sim, viewer.sensorFrames());
  const picker = $('menagerie-sensor');
  const previous = picker.value;
  picker.replaceChildren(...Array.from(sim.sensorFrames, ([key, frame]) => new Option(`${frame.name} (${frame.type})`, key)));
  if (sim.sensorFrames.has(previous)) picker.value = previous;
}

function isSensorTool(tool) {
  return tool === 'sensor-translate' || tool === 'sensor-rotate';
}

function selectedSensor() {
  return simulation?.sensorFrames.get($('menagerie-sensor').value);
}

function applyManipulationTool(tool) {
  const frame = isSensorTool(tool) ? selectedSensor()?.objects[0] : undefined;
  if (frame) viewer.previewSensor(frame);
  gizmo.setMode(tool, frame);
}

async function makeSimulation(mj, { files, root }, signal) {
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
    const gravity = Array.from(options.gravity);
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
    const actuators = tendonActuators(mj, mjModel);
    const hasFlexSurface = mjModel.nflex > 0 && mjModel.flex_dim.some(dim => dim === 2 || dim === 3);
    const sim = { mj, model: mjModel, data, timestep, base, gravity, actuators, hasFlexSurface, sensorEdits: new Map() };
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
  const { bodies, data, model, actuator, muscleDemo } = simulation;
  viewer.applyBodyPoses(bodies, data.xpos, data.xquat);
  applySensorFrames(simulation);
  viewer.applyTendonPaths(model, data, actuator?.tendon, muscleDemo?.muscles);
  viewer.applyFlexSurfaces(model, data);
  $('simulation-time').textContent = `${data.time.toFixed(2)} s`;
  if (muscleDemo) {
    const [flexor, extensor] = muscleDemo.muscles;
    $('muscle-flex-activation').value = data.act[flexor.activation];
    $('muscle-extend-activation').value = data.act[extensor.activation];
    const angle = Math.round(-180 * data.qpos[0] / Math.PI);
    $('muscle-elbow-angle').textContent = angle < 0 ? `${-angle}° extension` : `${angle}° flexion`;
    if (muscleDemo.auto && actuator && $('menagerie-actuation').open) syncActuatorControl();
  }
  if (actuator && $('menagerie-actuation').open) {
    $('tendon-length').textContent = data.ten_length[actuator.tendon].toPrecision(4);
    $('actuator-force').textContent = data.actuator_force[actuator.id].toPrecision(4);
  }
}

function setMuscleDrive(value) {
  const { data, muscleDemo } = simulation;
  const [flexor, extensor] = muscleDemo.muscles;
  data.ctrl[flexor.id] = Math.max(0, value);
  data.ctrl[extensor.id] = Math.max(0, -value);
}

function setMuscleAuto(value) {
  simulation.muscleDemo.auto = value;
  $('muscle-auto').setAttribute('aria-pressed', String(value));
}

function driveMuscleDemo(value) {
  if (!simulation?.muscleDemo || busy) return;
  setMuscleAuto(false);
  setMuscleDrive(value);
  syncActuatorControl();
  if (!running) {
    resetTool();
    setRunning(true);
  }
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
}, object => {
  const frame = selectedSensor();
  if (!frame) return;
  moveSensor(simulation, frame, object);
  applyPose();
});

const softBodyDrag = viewer.setupFlexDrag(
  () => mode === 'physics' && !busy && $('menagerie-mode').value === 'off',
  grab => {
    if (!grab && flexGrab) {
      const offset = 6 * flexGrab.body;
      simulation.data.xfrc_applied.fill(0, offset, offset + 6);
    }
    flexGrab = grab;
    if (grab && !running) setRunning(true);
  },
);

function applyGrabForce({ model, data }, { body, vertex, target }) {
  const vertexOffset = 3 * vertex;
  const bodyOffset = 3 * body;
  const forceOffset = 6 * body;
  const rootOffset = 3 * model.body_rootid[body];
  const vertices = data.flexvert_xpos;
  const velocity = data.cvel;
  const com = data.subtree_com;
  const x = vertices[vertexOffset] - com[rootOffset];
  const y = vertices[vertexOffset + 1] - com[rootOffset + 1];
  const z = vertices[vertexOffset + 2] - com[rootOffset + 2];
  const wx = velocity[forceOffset];
  const wy = velocity[forceOffset + 1];
  const wz = velocity[forceOffset + 2];
  // A mass-scaled spring and damper pull the vertex toward the pointer.
  const stiffness = 550;
  const damping = 38;
  const maxAcceleration = 250;
  const ax = stiffness * (target[0] - vertices[vertexOffset]) -
    damping * (velocity[forceOffset + 3] + wy * z - wz * y);
  const ay = stiffness * (target[1] - vertices[vertexOffset + 1]) -
    damping * (velocity[forceOffset + 4] + wz * x - wx * z);
  const az = stiffness * (target[2] - vertices[vertexOffset + 2]) -
    damping * (velocity[forceOffset + 5] + wx * y - wy * x);
  const scale = model.body_mass[body] * Math.min(1, maxAcceleration / Math.hypot(ax, ay, az));
  const fx = ax * scale;
  const fy = ay * scale;
  const fz = az * scale;
  const bodyCom = data.xipos;
  const rx = vertices[vertexOffset] - bodyCom[bodyOffset];
  const ry = vertices[vertexOffset + 1] - bodyCom[bodyOffset + 1];
  const rz = vertices[vertexOffset + 2] - bodyCom[bodyOffset + 2];
  data.xfrc_applied.set([fx, fy, fz, ry * fz - rz * fy, rz * fx - rx * fz, rx * fy - ry * fx], forceOffset);
}

function renderCatalog() {
  const query = $('model-search').value.trim().toLowerCase().replace(/[_-]/g, ' ');
  const rows = models.filter(model =>
    (mode === 'physics' || !model.physicsOnly) &&
    (modelLabel(model).toLowerCase().includes(query) || model.directory.replace(/_/g, ' ').includes(query)));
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

function presetAsset(model) {
  const root = new File([model.xml], model.root, { type: 'text/xml' });
  Object.defineProperty(root, 'webkitRelativePath', { value: `${model.directory}/${root.name}` });
  return { files: [root], root, model };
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
  showConversionDiagnostics();
  accumulator = 0;
  $('simulation-time').textContent = '0.00 s';
  selected = model;
  if (model === pinnedCloth) {
    $('menagerie-wind').value = '0';
    $('menagerie-wind-speed').textContent = '0 m/s';
  }
  busy = true;
  showWork('Preparing Menagerie model…');
  updateControls();
  renderCatalog();
  $('model-name').textContent = modelLabel(model);
  $('model-source').hidden = !!model.xml;
  if (!model.xml) $('model-source').href = `${catalog.repository}/tree/${catalog.revision}/${model.directory}`;
  $('model-license').hidden = !model.license;
  if (model.license) $('model-license').href = `${catalog.repository}/blob/${catalog.revision}/${model.directory}/${model.license}`;
  $('menagerie-load').hidden = true;
  const update = message => { if (!signal.aborted) viewer.status(message); };
  const engine = mode === 'physics' ? getMuJoCo().then(mj => ({ mj }), error => ({ error })) : null;
  try {
    await queueViewer(() => { if (!signal.aborted) viewer.clear(); });
    signal.throwIfAborted();
    const asset = model.xml ? presetAsset(model) : await downloadModel(model, signal, (message, loaded, total) => {
      if (signal.aborted) return;
      const progress = $('model-progress');
      progress.max = total || 1;
      progress.value = loaded;
      update(message);
    });
    if (!signal.aborted) showWork('Preparing Menagerie preview…');
    await queueViewer(async () => {
      signal.throwIfAborted();
      source = asset;
      if (mode === 'physics') {
        try {
          await startSimulation(engine, signal, !model.physicsOnly);
        } catch (error) {
          signal.throwIfAborted();
          await viewer.load(asset.files, asset.root);
          throw error;
        }
      } else {
        await viewer.load(asset.files, asset.root);
      }
    });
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
  showWork('Compiling the MuJoCo simulation…');
  const groundEnabled = $('menagerie-ground').checked;
  let scene = await preparePhysicsScene(source, groundEnabled);
  signal.throwIfAborted();
  const load = async candidate => {
    const next = await makeSimulation(mj, candidate, signal);
    try {
      signal.throwIfAborted();
      showWork('Building the model preview…');
      await viewer.load(candidate.files, candidate.root);
      signal.throwIfAborted();
      next.scene = candidate;
      bindBodies(next, source.model);
      return next;
    } catch (error) {
      next.data.delete();
      next.model.delete();
      throw error;
    }
  };
  let next;
  try {
    next = await load(scene);
  } catch (error) {
    if (signal.aborted || scene.root.webkitRelativePath === source.root.webkitRelativePath) throw error;
    scene = await preparePhysicsScene(source, groundEnabled, false);
    next = await load(scene);
  }
  disposeSimulation();
  simulation = next;
  bindSensors(next);
  if (source.model === muscleArm) {
    const muscles = next.actuators.map(({ id, tendon }) => ({
      id, tendon, activation: next.model.actuator_actadr[id],
    }));
    next.muscleDemo = { muscles, auto: true };
    setMuscleAuto(true);
  }
  $('menagerie-actuation').open = false;
  $('actuator-search').value = '';
  renderActuatorOptions();
  syncActuatorControl();
  $('menagerie-ground').dataset.source = scene.ground;
  accumulator = 0;
  updateGravity();
  updateWind();
  applyPose();
  if (next.muscleDemo) viewer.focusSourceLinks([0.25, 0.25, 1]);
  setRunning(autoplay);
  viewer.status(`${autoplay ? 'Simulating' : 'Paused'} ${source.root.name}`);
}

function updateGravity() {
  if (!simulation) return;
  const { mj, model, data, gravity } = simulation;
  const options = model.opt;
  try {
    options.gravity.set($('menagerie-gravity').checked ? gravity : [0, 0, 0]);
  } finally {
    options.delete();
  }
  mj.mj_forward(model, data);
}

function updateWind() {
  if (!simulation || selected !== pinnedCloth) return;
  const speed = $('menagerie-wind').valueAsNumber;
  const options = simulation.model.opt;
  try {
    options.wind.set([speed, 0, 0]);
  } finally {
    options.delete();
  }
  $('menagerie-wind-speed').textContent = `${speed} m/s`;
}

async function changeMode(next) {
  if (next === mode || busy) return;
  const signal = selection.signal;
  mode = next;
  setRunning(false);
  resetTool();
  busy = true;
  showWork('Preparing the model view…');
  document.body.dataset.mode = mode;
  renderCatalog();
  $('physics-mode').setAttribute('aria-pressed', String(mode === 'physics'));
  $('conversion-mode').setAttribute('aria-pressed', String(mode === 'conversion'));
  updateControls();
  try {
    await queueViewer(async () => {
      signal.throwIfAborted();
      viewer.setSplit(mode === 'conversion');
      if (!source) return;
      const preview = mode === 'physics' && simulation ? simulation.scene : source;
      await viewer.load(preview.files, preview.root);
      signal.throwIfAborted();
      if (mode === 'physics' && simulation) {
        bindBodies(simulation, source.model);
        bindSensors(simulation);
        applyPose();
        if (simulation.muscleDemo) viewer.focusSourceLinks([0.25, 0.25, 1]);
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

function showConversionDiagnostics(warnings = '') {
  const details = $('menagerie-diagnostics');
  const lines = [...new Set(warnings.split('\n').map(line => line.trim()).filter(Boolean))];
  $('diagnostics-summary').textContent = `${lines.length} conversion warning${lines.length === 1 ? '' : 's'}`;
  $('diagnostics-content').textContent = lines.join('\n');
  details.open = false;
  details.hidden = !lines.length;
}

async function conversion(action) {
  if (busy || mode !== 'conversion') return;
  const signal = selection.signal;
  busy = true;
  showWork('Processing model…');
  updateControls();
  try {
    showConversionDiagnostics();
    const diagnostics = await queueViewer(() => { signal.throwIfAborted(); return action(); });
    if (!signal.aborted && typeof diagnostics === 'string') showConversionDiagnostics(diagnostics);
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
$('actuator-search').oninput = renderActuatorOptions;
$('tendon-actuator').onchange = event => {
  simulation.actuator = simulation.actuators.find(item => String(item.id) === event.target.value);
  renderActuatorOptions();
  syncActuatorControl();
  applyPose();
};
$('menagerie-actuation').ontoggle = () => {
  if (simulation?.actuator && $('menagerie-actuation').open) applyPose();
};
$('actuator-slider').oninput = $('actuator-value').oninput = event => {
  const { actuator, mj, model, data } = simulation;
  const value = event.target.valueAsNumber;
  if (!actuator || !Number.isFinite(value)) return;
  if (simulation.muscleDemo?.auto) {
    setMuscleAuto(false);
    setMuscleDrive(0);
  }
  data.ctrl[actuator.id] = value;
  if (actuator.range) $('actuator-command').textContent = value.toPrecision(3);
  if (!running) {
    mj.mj_forward(model, data);
    applyPose();
  }
};
$('muscle-auto').onclick = () => {
  if (!simulation?.muscleDemo || busy) return;
  if (simulation.muscleDemo.auto) {
    setMuscleAuto(false);
    setMuscleDrive(0);
    syncActuatorControl();
  } else {
    setMuscleAuto(true);
    if (!running) {
      resetTool();
      setRunning(true);
    }
  }
};
$('muscle-flex').onclick = () => driveMuscleDemo(0.8);
$('muscle-extend').onclick = () => driveMuscleDemo(-0.8);
$('muscle-relax').onclick = () => driveMuscleDemo(0);
$('menagerie-load').onclick = () => selectModel(selected);
$('menagerie-mode').onchange = event => {
  softBodyDrag.cancel();
  const tool = event.target.value;
  if (tool !== 'off') setRunning(false);
  applyManipulationTool(tool);
  updateBaseInfo();
};
$('menagerie-sensor').onchange = () => {
  const tool = $('menagerie-mode').value;
  if (isSensorTool(tool)) applyManipulationTool(tool);
  else {
    const frame = selectedSensor()?.objects[0];
    if (frame) viewer.previewSensor(frame);
  }
};
$('menagerie-play').onclick = () => {
  resetTool();
  setRunning(!running);
};
$('menagerie-gravity').onchange = updateGravity;
$('menagerie-collisions').onchange = event => viewer.setCollisionVisibility(event.target.checked);
$('menagerie-wind').oninput = updateWind;
$('menagerie-ground').onchange = async () => {
  if (!simulation || busy) return;
  const signal = selection.signal;
  const autoplay = running;
  const previousGround = simulation.scene.ground !== 'off';
  setRunning(false);
  resetTool();
  busy = true;
  showWork('Updating the ground…');
  updateControls();
  try {
    await queueViewer(() => startSimulation(getMuJoCo().then(mj => ({ mj })), signal, autoplay));
  } catch (error) {
    if (!signal.aborted) {
      $('menagerie-ground').checked = previousGround;
      const { scene } = simulation;
      await queueViewer(async () => {
        signal.throwIfAborted();
        await viewer.load(scene.files, scene.root);
        if (!signal.aborted) {
          bindSensors(simulation);
          applyPose();
        }
      }).catch(() => {});
      if (!signal.aborted) viewer.status(`Ground change failed: ${error.message}`);
    }
  } finally {
    if (!signal.aborted) {
      busy = false;
      updateControls();
    }
  }
};
$('menagerie-reset').onclick = () => {
  if (!simulation) return;
  resetTool();
  const { mj, model, data, base } = simulation;
  if (base?.start) model.body_pos.set(base.start, base.id * 3);
  resetSensors(simulation);
  mj.mj_resetData(model, data);
  mj.mj_forward(model, data);
  accumulator = 0;
  syncActuatorControl();
  applyPose();
};

window.__menagerieControls = {
  moveBy: delta => gizmo.moveBy(delta),
  rotateSensorBy: angle => gizmo.rotateBy(angle),
  sensorGizmoScreen: () => gizmo.screenState(),
  sensorPose: () => {
    const frame = selectedSensor()?.objects[0];
    return frame ? { position: frame.position.toArray(), rotation: frame.quaternion.toArray() } : null;
  },
  hand: () => gizmo.hand(),
  target: () => gizmo.target(),
  qpos: () => simulation ? Array.from(simulation.data.qpos) : [],
  sourcePoint: viewer.sourcePoint,
  contacts: () => simulation?.data.ncon ?? 0,
  flexVertexScreen: viewer.flexVertexScreen,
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
    if (simulation.muscleDemo?.auto) setMuscleDrive(0.8 * Math.sin(2 * Math.PI * data.time / 4.8 + 0.25));
    if (flexGrab) applyGrabForce(simulation, flexGrab);
    mj.mj_step(model, data);
    accumulator -= timestep;
    steps++;
  }
  if (steps) applyPose();
}
requestAnimationFrame(tick);
selectModel(simpleArm);
