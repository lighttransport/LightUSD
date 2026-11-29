import { menagerieViewer as viewer } from 'lightusd-js/urdf.js';

// Pin the XML, meshes and simulation model to the same revision. Directory
// listings use the GitHub API; file bodies use its download URLs so a model
// with many meshes does not exhaust the unauthenticated API request quota.
const revision = '71f066ad0be9cd271f7ed58c030243ef157af9f4';
const models = { panda: { directory: 'franka_emika_panda', xml: 'panda.xml' } };
const api = 'https://api.github.com/repos/google-deepmind/mujoco_menagerie/contents';
const $ = id => document.getElementById(id);
new ResizeObserver(([entry]) => document.documentElement.style.setProperty('--toolbar-height', `${entry.borderBoxSize[0].blockSize}px`)).observe($('topbar'));
let modulePromise, simulation, running = false, busy = false, lastFrame = 0, accumulator = 0;

async function get(url, options) {
  const response = await fetch(url, options);
  if (!response.ok) throw new Error(`${response.status} ${response.statusText} fetching ${url}. GitHub may be rate limiting requests.`);
  return response;
}
async function listing(path) {
  return (await get(`${api}/${path}?ref=${revision}`, { headers: { Accept: 'application/vnd.github+json' } })).json();
}
async function downloadModel(model) {
  const entries = await Promise.all([listing(model.directory), listing(`${model.directory}/assets`)]);
  const files = entries.flat().filter(entry => entry.type === 'file' && (entry.name === model.xml || entry.path.startsWith(`${model.directory}/assets/`)));
  if (!files.some(entry => entry.name === model.xml)) throw new Error('The selected MJCF file was not found.');
  let next = 0, done = 0;
  const result = new Array(files.length);
  await Promise.all(Array.from({ length: Math.min(8, files.length) }, async () => {
    while (next < files.length) {
      const index = next++, entry = files[index];
      if (!entry.download_url || !entry.download_url.startsWith('https://raw.githubusercontent.com/google-deepmind/mujoco_menagerie/')) throw new Error(`Invalid download URL for ${entry.path}`);
      const bytes = await (await get(entry.download_url)).arrayBuffer();
      const file = new File([bytes], entry.name);
      Object.defineProperty(file, 'webkitRelativePath', { value: entry.path });
      result[index] = file;
      viewer.status(`Downloading Menagerie assets ${++done}/${files.length}…`);
    }
  }));
  return result;
}
async function getMuJoCo() {
  if (!modulePromise) {
    const url = new URL('./mujoco/mujoco.js', document.baseURI);
    modulePromise = import(/* @vite-ignore */ url.href).then(({ default: load }) => load({ locateFile: file => new URL(file, url).href }));
    modulePromise.catch(() => { modulePromise = null; });
  }
  return modulePromise;
}
function disposeSimulation() {
  if (!simulation) return;
  simulation.data.delete(); simulation.model.delete();
  simulation = null;
}
function makeSimulation(mj, files, model) {
  const fs = mj.FS;
  const root = '/menagerie';
  // A new mount avoids stale files from an earlier selection.
  try { fs.unmount(root); fs.rmdir(root); } catch { /* first load */ }
  fs.mkdir(root); fs.mount(mj.MEMFS, {}, root);
  for (const file of files) {
    const path = `${root}/${file.webkitRelativePath}`;
    fs.mkdirTree(path.slice(0, path.lastIndexOf('/')));
  }
  return Promise.all(files.map(async file => fs.writeFile(`${root}/${file.webkitRelativePath}`, new Uint8Array(await file.arrayBuffer())))).then(() => {
    const mjModel = mj.MjModel.mj_loadXML(`${root}/${model.directory}/${model.xml}`);
    if (!mjModel) throw new Error('MuJoCo could not compile this MJCF model.');
    let data;
    try { data = new mj.MjData(mjModel); } catch (error) { mjModel.delete(); throw error; }
    const joints = viewer.jointNames().map(name => {
      const id = mj.mj_name2id(mjModel, mj.mjtObj.mjOBJ_JOINT.value, name);
      if (id < 0 || ![2, 3].includes(mjModel.jnt_type[id])) return null;
      return [name, mjModel.jnt_qposadr[id]];
    }).filter(Boolean);
    if (!joints.length) { data.delete(); mjModel.delete(); throw new Error('No supported scalar joints were found in the converted model.'); }
    const options = mjModel.opt;
    const timestep = options.timestep;
    options.delete();
    if (!(timestep > 0)) { data.delete(); mjModel.delete(); throw new Error('Invalid MuJoCo timestep.'); }
    mj.mj_forward(mjModel, data);
    const baseId = mj.mj_name2id(mjModel, mj.mjtObj.mjOBJ_BODY.value, 'link0');
    const baseOffset = baseId >= 0 ? Array.from(mjModel.body_pos.slice(baseId * 3, baseId * 3 + 3)) : null;
    return { mj, model: mjModel, data, joints, timestep, baseId, baseOffset };
  });
}
function applyPose() {
  if (!simulation) return;
  for (const [name, address] of simulation.joints) viewer.setJointValue(name, simulation.data.qpos[address]);
}
async function load() {
  if (busy) return;
  busy = true; running = false; $('menagerie-mode').disabled = true; $('menagerie-load').disabled = true; $('menagerie-play').disabled = true; $('menagerie-reset').disabled = true;
  disposeSimulation();
  try {
    $('menagerie-mode').value = 'off'; gizmo.setMode('off'); gizmo.resetBase();
    const model = models[$('menagerie-model').value];
    viewer.status('Fetching Menagerie model and initializing MuJoCo…');
    const [files, mj] = await Promise.all([downloadModel(model), getMuJoCo()]);
    const root = files.find(file => file.webkitRelativePath === `${model.directory}/${model.xml}`);
    viewer.status('Converting MJCF to USD…');
    await viewer.load(files, root);
    viewer.status('Compiling the MuJoCo simulation…');
    simulation = await makeSimulation(mj, files, model);
    applyPose(); accumulator = 0; lastFrame = 0; running = true;
    $('menagerie-mode').disabled = false; $('menagerie-play').textContent = 'Pause simulation'; $('menagerie-play').disabled = false; $('menagerie-reset').disabled = false;
    viewer.status(`Simulating ${model.xml} · ${simulation.joints.length} joints · MJCF and converted USD`);
  } catch (error) {
    console.error(error); viewer.status(`Menagerie load failed: ${error.message}`);
  } finally { busy = false; $('menagerie-load').disabled = false; }
}
const gizmo = viewer.setupGizmo(values => {
  if (!simulation) return;
  running = false;
  $('menagerie-play').textContent = 'Play simulation';
  for (const [name, address] of simulation.joints) if (Number.isFinite(values[name])) simulation.data.qpos[address] = values[name];
  simulation.data.qvel.fill(0);
  simulation.mj.mj_forward(simulation.model, simulation.data);
}, position => {
  if (!simulation || simulation.baseId < 0) return;
  const offset = simulation.baseId * 3, base = simulation.baseOffset;
  // The preview is Y-up; MuJoCo's authored model is Z-up.
  simulation.model.body_pos.set([base[0] + position[0], base[1] - position[2], base[2] + position[1]], offset);
  simulation.mj.mj_forward(simulation.model, simulation.data);
});
$('menagerie-mode').onchange = event => {
  gizmo.setMode(event.target.value);
  if (event.target.value !== 'off') { running = false; $('menagerie-play').textContent = 'Play simulation'; viewer.status(event.target.value === 'ik' ? 'Drag the arrows in the left view to move the IK target.' : 'Drag the arrows in the left view to move the robot base.'); } else if (simulation) viewer.status('Orbit mode. Drag to rotate the view.');
};
window.__menagerieControls = { moveBy: delta => gizmo.moveBy(delta), hand: () => gizmo.hand(), target: () => gizmo.target(), qpos: () => simulation ? Array.from(simulation.data.qpos) : [], base: () => simulation?.baseId >= 0 ? Array.from(simulation.model.body_pos.slice(simulation.baseId * 3, simulation.baseId * 3 + 3)) : [] };
$('menagerie-load').onclick = load;
$('menagerie-play').onclick = () => { running = !running; lastFrame = 0; $('menagerie-play').textContent = running ? 'Pause simulation' : 'Play simulation'; };
$('menagerie-reset').onclick = () => { if (!simulation) return; simulation.mj.mj_resetData(simulation.model, simulation.data); simulation.mj.mj_forward(simulation.model, simulation.data); accumulator = 0; $('simulation-time').textContent = '0.00 s'; applyPose(); };
function tick(now) {
  requestAnimationFrame(tick);
  if (!running || !simulation) { lastFrame = 0; return; }
  if (lastFrame) accumulator += Math.min((now - lastFrame) / 1000, 0.05);
  lastFrame = now;
  const step = simulation.timestep;
  let count = 0;
  while (accumulator >= step && count++ < 50) { simulation.mj.mj_step(simulation.model, simulation.data); accumulator -= step; }
  if (count) { applyPose(); $('simulation-time').textContent = `${simulation.data.time.toFixed(2)} s`; }
}
requestAnimationFrame(tick);
load();
