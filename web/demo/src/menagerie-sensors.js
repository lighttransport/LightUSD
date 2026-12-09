import { Matrix4, Quaternion, Vector3 } from 'three';

export function bindSensorFrames({ mj, model }, objects) {
  const frames = new Map();
  for (const object of objects) {
    const { type, name } = object.userData.sensor;
    if (type !== 'site' && type !== 'camera') continue;
    const kind = type === 'site' ? mj.mjtObj.mjOBJ_SITE : mj.mjtObj.mjOBJ_CAMERA;
    const id = mj.mj_name2id(model, kind.value, name);
    if (id < 0) continue;
    const key = `${type}:${id}`;
    if (!frames.has(key)) frames.set(key, { key, type, name, id, objects: [] });
    frames.get(key).objects.push(object);
  }
  return frames;
}

const rotation = new Matrix4();

export function applySensorFrames({ data, sensorFrames }) {
  if (!sensorFrames.size) return;
  const sitePositions = data.site_xpos;
  const siteRotations = data.site_xmat;
  const cameraPositions = data.cam_xpos;
  const cameraRotations = data.cam_xmat;
  for (const { type, id, objects } of sensorFrames.values()) {
    const positions = type === 'site' ? sitePositions : cameraPositions;
    const r = type === 'site' ? siteRotations : cameraRotations;
    const i = 9 * id;
    // MuJoCo stores a row-major 3×3 matrix in model coordinates.
    rotation.set(
      r[i], r[i + 1], r[i + 2], 0,
      r[i + 3], r[i + 4], r[i + 5], 0,
      r[i + 6], r[i + 7], r[i + 8], 0,
      0, 0, 0, 1,
    );
    for (const object of objects) {
      object.position.fromArray(positions, 3 * id);
      object.quaternion.setFromRotationMatrix(rotation);
    }
  }
}

export function moveSensor(sim, frame, object) {
  const { mj, model, data, sensorEdits } = sim;
  const { key, type, id } = frame;
  const site = type === 'site';
  const positions = site ? model.site_pos : model.cam_pos;
  const rotations = site ? model.site_quat : model.cam_quat;
  if (!sensorEdits.has(key)) {
    sensorEdits.set(key, {
      type, id, position: positions.slice(3 * id, 3 * id + 3),
      quaternion: rotations.slice(4 * id, 4 * id + 4), mode: site ? null : model.cam_mode[id],
    });
  }
  const body = site ? model.site_bodyid[id] : model.cam_bodyid[id];
  const [w, x, y, z] = data.xquat.subarray(4 * body, 4 * body + 4);
  const inverse = new Quaternion(x, y, z, w).invert();
  const position = object.position.clone()
    .sub(new Vector3().fromArray(data.xpos, 3 * body)).applyQuaternion(inverse);
  const quaternion = inverse.multiply(object.quaternion).normalize();
  positions.set(position.toArray(), 3 * id);
  rotations.set([quaternion.w, quaternion.x, quaternion.y, quaternion.z], 4 * id);

  if (site) {
    // Derive site frame flags and tendon constants without changing live data.
    sim.sensorScratch ??= new mj.MjData(model);
    mj.mj_setConst(model, sim.sensorScratch);
  } else {
    // A manually placed tracking camera becomes a body-mounted camera.
    model.cam_mode[id] = mj.mjtCamLight.mjCAMLIGHT_FIXED.value;
  }
  mj.mj_forward(model, data);
}

export function resetSensors({ model, mj, sensorEdits, sensorScratch }) {
  let restoreSites = false;
  for (const { type, id, position, quaternion, mode } of sensorEdits.values()) {
    if (type === 'site') {
      model.site_pos.set(position, 3 * id);
      model.site_quat.set(quaternion, 4 * id);
      restoreSites = true;
    } else {
      model.cam_pos.set(position, 3 * id);
      model.cam_quat.set(quaternion, 4 * id);
      model.cam_mode[id] = mode;
    }
  }
  if (restoreSites) mj.mj_setConst(model, sensorScratch);
  sensorEdits.clear();
}
