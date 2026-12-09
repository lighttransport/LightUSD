import * as THREE from 'three';

const timestep = 0.005;
const toSolver = new THREE.Quaternion().setFromAxisAngle(new THREE.Vector3(1, 0, 0), Math.PI / 2);
const toViewer = toSolver.clone().invert();
const finite = (value) => typeof value === 'number' && Number.isFinite(value);
const vec3 = value => Array.isArray(value) && value.length === 3 && value.every(finite);

export function collectBodies(root) {
  const groups = new Map();
  root.updateMatrixWorld(true);
  root.traverse(object => {
    const match = /^\/Asset\/Bodies\/([^/]+)$/.exec(object.userData['primMeta.absPath'] || '');
    if (match) groups.set(match[1], object);
  });
  return groups;
}

export function createJointPose(root, groups, art) {
  if (!art || art.version !== 1 || art.frame !== 'gltf' || art.units?.length !== 'm' ||
      art.units?.angle !== 'deg' || !Array.isArray(art.tree) || !Array.isArray(art.joints) ||
      !art.tree.length || art.tree.length !== art.joints.length) return null;

  const pending = new Map();
  const controls = [];
  if (art.joints.some(joint => !joint || typeof joint.id !== 'string')) return null;
  const joints = new Map(art.joints.map(joint => [joint.id, joint]));
  if (joints.size !== art.joints.length || joints.size > groups.size) return null;
  for (const edge of art.tree) {
    if (!edge) return null;
    const joint = joints.get(edge.joint);
    const child = groups.get(edge.child);
    const parent = groups.get(edge.parent);
    if (!joint || !child || (edge.parent != null && !parent) || child === parent || pending.has(child) ||
        joint.mimic || joint.coupled || joint.loop || joint.closes ||
        (edge.inverse ? joint.body1 : joint.body0) !== edge.parent ||
        (edge.inverse ? joint.body0 : joint.body1) !== edge.child) return null;
    const step = { child, parent, inverse: !!edge.inverse, joint };
    pending.set(child, step);
    if (joint.type === 'fixed') continue;
    if (!['revolute', 'prismatic'].includes(joint.type) || !vec3(joint.axis) || !vec3(joint.pivot) ||
        !finite(joint.home) || !finite(joint.rest)) return null;
    const axis = new THREE.Vector3().fromArray(joint.axis);
    if (axis.lengthSq() < 1e-12) return null;
    step.axis = axis.normalize();
    step.pivot = new THREE.Vector3().fromArray(joint.pivot);
    const limited = finite(joint.lower) && finite(joint.upper);
    if (!limited && !finite(joint.far)) return null;
    step.min = limited ? joint.lower : Math.min(joint.home, joint.far);
    step.max = limited ? joint.upper : Math.max(joint.home, joint.far);
    if (step.min >= step.max || joint.home < step.min || joint.home > step.max) return null;
    step.value = joint.home;
    step.limited = limited;
    controls.push(step);
  }
  const ordered = [];
  const active = new Set();
  const done = new Set();
  function visit(step) {
    if (done.has(step)) return true;
    if (active.has(step)) return false;
    active.add(step);
    if (pending.has(step.parent) && !visit(pending.get(step.parent))) return false;
    active.delete(step);
    done.add(step);
    ordered.push(step);
    return true;
  }
  if (!controls.length || ![...pending.values()].every(visit)) return null;

  root.updateMatrixWorld(true);
  for (const step of ordered) {
    step.rest = step.child.matrixWorld.clone();
    step.originalParent = step.child.parent;
    step.child.matrixAutoUpdate = false;
  }
  const translation = new THREE.Matrix4();
  const motion = new THREE.Matrix4();
  const world = new THREE.Matrix4();
  const inverseParent = new THREE.Matrix4();
  const deltas = new Map(ordered.map(({ child }) => [child, new THREE.Matrix4()]));
  function apply() {
    for (const step of ordered) {
      const { child, parent, joint, axis, pivot } = step;
      const delta = deltas.get(child).identity();
      if (axis) {
        const amount = (step.value - joint.rest) * (step.inverse ? -1 : 1);
        if (joint.type === 'revolute') {
          delta.makeTranslation(pivot.x, pivot.y, pivot.z);
          motion.makeRotationAxis(axis, THREE.MathUtils.degToRad(amount));
          delta.multiply(motion).multiply(translation.makeTranslation(-pivot.x, -pivot.y, -pivot.z));
        } else {
          delta.makeTranslation(axis.x * amount, axis.y * amount, axis.z * amount);
        }
      }
      if (deltas.has(parent)) delta.premultiply(deltas.get(parent));
    }
    for (const step of ordered) {
      step.originalParent.updateWorldMatrix(true, false);
      inverseParent.copy(step.originalParent.matrixWorld).invert();
      world.multiplyMatrices(deltas.get(step.child), step.rest);
      step.child.matrix.multiplyMatrices(inverseParent, world);
      step.child.matrixWorldNeedsUpdate = true;
    }
  }
  apply();
  return { controls, apply, reset() {
    for (const step of controls) step.value = step.joint.home;
    apply();
  } };
}

export function findDropInput(root, groups, snapshot, guides, recordedMass) {
  if (groups.size !== 1 || !Array.isArray(snapshot?.prims)) return null;
  if (snapshot.prims.some(prim => /Joint$/.test(prim.type))) return null;
  const [id, body] = groups.entries().next().value;
  const prefix = `/Asset/Bodies/${id}`;
  const prims = new Map(snapshot.prims.map(prim => [prim.path, prim]));
  const bodyPrim = prims.get(prefix);
  if (!bodyPrim?.apiSchemas.includes('PhysicsRigidBodyAPI') ||
      bodyPrim.properties['physics:rigidBodyEnabled'] === false ||
      bodyPrim.properties['physics:kinematicEnabled'] === true) return null;
  const authoredMass = bodyPrim.properties['physics:mass'];
  const mass = finite(authoredMass) && authoredMass > 0 ? authoredMass : recordedMass;
  if (!finite(mass) || mass <= 0) return null;
  root.updateMatrixWorld(true);
  const origin = body.getWorldPosition(new THREE.Vector3());
  const point = new THREE.Vector3();
  const hulls = [];
  let bottom = Infinity;
  for (const guide of guides) {
    const path = guide.userData.usdMesh?.primPath;
    const prim = prims.get(path);
    if (!path?.startsWith(`${prefix}/`) || !prim?.apiSchemas.includes('PhysicsCollisionAPI') ||
        prim.properties['physics:collisionEnabled'] === false) continue;
    if (prim.properties['physics:approximation'] !== 'convexHull') return null;
    const positions = guide.geometry.getAttribute('position');
    if (!positions || positions.count < 4 || positions.count > 100000 || hulls.length >= 64) return null;
    const vertices = new Float32Array(positions.count * 3);
    for (let i = 0; i < positions.count; i++) {
      point.fromBufferAttribute(positions, i).applyMatrix4(guide.matrixWorld);
      if (![point.x, point.y, point.z].every(finite)) return null;
      bottom = Math.min(bottom, point.y);
      point.sub(origin).applyQuaternion(toSolver).toArray(vertices, i * 3);
    }
    hulls.push(vertices);
  }
  return hulls.length ? { origin, bottom, mass, hulls } : null;
}

export function createDropSimulation(mj, movingRoot, input) {
  const spec = new mj.MjSpec();
  const allocated = [];
  let model, data;
  try {
    spec.setTimestep(timestep);
    spec.setGravity(0, 0, -9.80665);
    const world = spec.worldBody();
    const floor = mj.MjsGeom.add(world, 'floor');
    mj.MjsGeom.setType(floor, mj.GEOM_PLANE);
    mj.MjsGeom.setSize(floor, 5, 5, 0.02);
    const body = mj.MjsBody.add(world, 'prop');
    const initial = input.origin.clone();
    initial.y += 0.25 - input.bottom;
    initial.applyQuaternion(toSolver);
    mj.MjsBody.setPos(body, initial.x, initial.y, initial.z);
    mj.MjsJoint.addFree(body);
    for (const [index, vertices] of input.hulls.entries()) {
      const name = `hull_${index}`;
      const mesh = spec.addMesh(name);
      const pointer = mj._malloc(vertices.byteLength);
      if (!pointer) throw new Error('MuJoCo could not allocate collider vertices');
      allocated.push(pointer);
      mj.HEAPF32.set(vertices, pointer / 4);
      mj.MjsMesh.setUserVertPtr(mesh, pointer, vertices.length);
      const geom = mj.MjsGeom.add(body, name);
      mj.MjsGeom.setType(geom, mj.GEOM_MESH);
      mj.MjsGeom.setMeshName(geom, name);
      mj.MjsGeom.setMass(geom, input.mass / input.hulls.length);
    }
    model = spec.compile();
    if (!model) throw new Error('MuJoCo could not compile the colliders');
    data = new mj.PhysicsData(model);
  } catch (error) {
    model?.delete();
    throw error;
  } finally {
    spec.delete();
    for (const pointer of allocated) mj._free(pointer);
  }

  const rotation = new THREE.Quaternion();
  const position = new THREE.Vector3();
  let accumulator = 0;
  let contact = false;
  function apply() {
    const positions = data.xpos();
    const quaternions = data.xquat();
    rotation.set(quaternions[5], quaternions[6], quaternions[7], quaternions[4])
      .premultiply(toViewer).multiply(toSolver);
    position.fromArray(positions, 3).applyQuaternion(toViewer);
    movingRoot.quaternion.copy(rotation);
    movingRoot.position.copy(input.origin).applyQuaternion(rotation).negate().add(position);
  }
  return {
    reset() {
      accumulator = 0;
      contact = false;
      mj.mj_resetData(model, data);
      mj.mj_forward(model, data);
      apply();
    },
    step(seconds) {
      accumulator += Math.min(seconds, 0.05);
      while (accumulator >= timestep) {
        mj.mj_step(model, data);
        contact ||= data.ncon() > 0;
        accumulator -= timestep;
      }
      apply();
      return { time: data.time(), contact };
    },
    dispose() { data.delete(); model.delete(); },
  };
}
