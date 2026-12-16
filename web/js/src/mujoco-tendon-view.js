import * as THREE from 'three';

const cylinderAxis = new THREE.Vector3(0, 1, 0);

// MuJoCo supplies packed world-space tendon routes after mj_forward/mj_step.
// Leave the points in MuJoCo's Z-up model coordinates. The viewer's robot
// root applies the same display rotation to the skeleton and these routes.
export function createMujocoTendonView(model, demoMuscles = []) {
  const group = new THREE.Group();
  group.name = 'Live MuJoCo tendons';
  const batches = new Map();
  const widths = model.tendon_width.slice();
  const colors = model.tendon_rgba;
  const counts = model.tendon_num;
  for (let id = 0; id < model.ntendon; id++) {
    const radius = widths[id];
    const alpha = colors[4 * id + 3];
    if (!(radius > 0 && alpha > 0 && counts[id] > 0)) continue;
    if (!batches.has(alpha)) batches.set(alpha, { tendons: [], capacity: 0 });
    const batch = batches.get(alpha);
    batch.tendons.push({
      id, radius, color: new THREE.Color(colors[4 * id], colors[4 * id + 1], colors[4 * id + 2]),
    });
    // Each authored wrap contributes at most two points to MuJoCo's path.
    batch.capacity += 2 * counts[id];
  }

  for (const [alpha, batch] of batches) {
    const mesh = new THREE.InstancedMesh(
      new THREE.CylinderGeometry(1, 1, 1, 6),
      new THREE.MeshStandardMaterial({ opacity: alpha, transparent: alpha < 1, depthWrite: alpha >= 1 }),
      batch.capacity,
    );
    mesh.instanceMatrix.setUsage(THREE.DynamicDrawUsage);
    mesh.frustumCulled = false;
    mesh.count = 0;
    batch.mesh = mesh;
    group.add(mesh);
  }
  const highlightColor = new THREE.Color(0xffcf66);
  const highlightCapacity = Array.from(counts).reduce((max, count) => Math.max(max, count), 0) * 2;
  const highlight = new THREE.InstancedMesh(
    new THREE.CylinderGeometry(1, 1, 1, 6),
    new THREE.MeshBasicMaterial(),
    highlightCapacity,
  );
  highlight.instanceMatrix.setUsage(THREE.DynamicDrawUsage);
  highlight.frustumCulled = false;
  highlight.count = 0;
  group.add(highlight);

  let bellies;
  const bellyRadii = [];
  if (demoMuscles.length) {
    const profile = [[0, -0.5], [0.3, -0.43], [0.72, -0.27], [0.96, -0.1],
      [1, 0.08], [0.78, 0.26], [0.32, 0.43], [0, 0.5]].map(([radius, y]) => new THREE.Vector2(radius, y));
    bellies = new THREE.InstancedMesh(
      new THREE.LatheGeometry(profile, 20),
      new THREE.MeshStandardMaterial({ roughness: 0.62, emissive: 0x140b0b }),
      demoMuscles.length,
    );
    bellies.instanceMatrix.setUsage(THREE.DynamicDrawUsage);
    bellies.frustumCulled = false;
    bellies.count = 0;
    demoMuscles.forEach(({ tendon }, index) => {
      bellies.setColorAt(index, new THREE.Color(colors[4 * tendon], colors[4 * tendon + 1], colors[4 * tendon + 2]));
    });
    group.add(bellies);
    group.userData.muscleBellyRadii = bellyRadii;
  }

  const start = new THREE.Vector3();
  const direction = new THREE.Vector3();
  const center = new THREE.Vector3();
  const rotation = new THREE.Quaternion();
  const scale = new THREE.Vector3();
  const transform = new THREE.Matrix4();

  return {
    group,
    update(data, selected) {
      const offsets = data.ten_wrapadr;
      const counts = data.ten_wrapnum;
      const points = data.wrap_xpos;
      const objects = data.wrap_obj;
      function drawRoute(mesh, count, id, radius, color) {
        const first = offsets[id];
        const end = first + counts[id] - 1;
        for (let index = first; index < end; index++) {
          // MuJoCo marks pulley separators with -2. There is no connecting
          // segment across a separator.
          if (objects[index] === -2 || objects[index + 1] === -2) continue;
          start.fromArray(points, 3 * index);
          direction.fromArray(points, 3 * (index + 1)).sub(start);
          const length = direction.length();
          if (!(length > 1e-9)) continue;
          center.copy(start).addScaledVector(direction, 0.5);
          rotation.setFromUnitVectors(cylinderAxis, direction.divideScalar(length));
          transform.compose(center, rotation, scale.set(radius, length, radius));
          mesh.setMatrixAt(count, transform);
          mesh.setColorAt(count, color);
          count++;
        }
        return count;
      }
      function finish(mesh, count) {
        mesh.count = count;
        mesh.instanceMatrix.needsUpdate = true;
        if (mesh.instanceColor) mesh.instanceColor.needsUpdate = true;
      }
      let segments = 0;
      for (const { mesh, tendons } of batches.values()) {
        let count = 0;
        for (const { id, radius, color } of tendons) {
          count = drawRoute(mesh, count, id, radius, color);
        }
        finish(mesh, count);
        segments += count;
      }
      const highlighted = selected === undefined ? 0 : drawRoute(
        highlight, 0, selected, widths[selected] > 0 ? widths[selected] * 1.65 : 0.002, highlightColor,
      );
      finish(highlight, highlighted);
      group.userData.segmentCount = segments;
      group.userData.highlightedSegments = highlighted;
      if (bellies) {
        const activations = data.act;
        let visible = 0;
        for (const { tendon, activation } of demoMuscles) {
          if (counts[tendon] !== 2) continue;
          const first = offsets[tendon];
          start.fromArray(points, 3 * first);
          direction.fromArray(points, 3 * (first + 1)).sub(start);
          const length = direction.length();
          if (!(length > 1e-9)) continue;
          const radius = 0.016 + 0.024 * THREE.MathUtils.clamp(activations[activation], 0, 1);
          center.copy(start).addScaledVector(direction, 0.5);
          rotation.setFromUnitVectors(cylinderAxis, direction.divideScalar(length));
          transform.compose(center, rotation, scale.set(radius, length * 0.76, radius));
          bellies.setMatrixAt(visible, transform);
          bellyRadii[visible++] = radius;
        }
        bellyRadii.length = visible;
        finish(bellies, visible);
      }
    },
  };
}
