import * as THREE from 'three';

// Split sharp edges once in the starting pose. Each shading vertex keeps
// the index of its simulated vertex so the crease follows deformation.
function splitCreases(indices, positions) {
  const groups = Array.from({ length: positions.count }, () => []);
  const vertexMap = [];
  const faces = new Uint32Array(indices.length);
  const origin = new THREE.Vector3();
  const side = new THREE.Vector3();
  const normal = new THREE.Vector3();
  const creaseCosine = Math.cos(Math.PI / 4);
  for (let i = 0; i < indices.length; i += 3) {
    origin.fromBufferAttribute(positions, indices[i]);
    side.fromBufferAttribute(positions, indices[i + 1]).sub(origin);
    normal.fromBufferAttribute(positions, indices[i + 2]).sub(origin);
    normal.crossVectors(side, normal).normalize();
    for (let j = i; j < i + 3; j++) {
      const vertex = indices[j];
      const group = groups[vertex];
      let match = group.find(item => item.normal.dot(normal) >= creaseCosine);
      if (!match) {
        match = { normal: normal.clone(), index: vertexMap.length };
        group.push(match);
        vertexMap.push(vertex);
      }
      faces[j] = match.index;
    }
  }
  return { faces, vertexMap };
}

export function createMujocoFlexView(model, data) {
  const group = new THREE.Group();
  group.name = 'Live MuJoCo flex surfaces';
  const surfaces = [];
  const dims = model.flex_dim;
  const elements = model.flex_elem;
  const elementOffsets = model.flex_elemdataadr;
  const elementCounts = model.flex_elemnum;
  const shell = model.flex_shell;
  const shellOffsets = model.flex_shelldataadr;
  const shellCounts = model.flex_shellnum;
  const vertexOffsets = model.flex_vertadr;
  const vertexCounts = model.flex_vertnum;
  const colors = model.flex_rgba;
  const vertexBodies = model.flex_vertbodyid;
  const bodyDofs = model.body_dofnum;
  const edges = model.flex_edge;
  const edgeOffsets = model.flex_edgeadr;
  const edgeCounts = model.flex_edgenum;
  const initialVertices = data.flexvert_xpos;
  for (let id = 0; id < model.nflex; id++) {
    const volume = dims[id] === 3;
    if (!volume && dims[id] !== 2) continue;
    const start = volume ? shellOffsets[id] : elementOffsets[id];
    const count = volume ? shellCounts[id] : elementCounts[id];
    if (!count) continue;
    const indices = (volume ? shell : elements).subarray(start, start + 3 * count);
    const positions = new THREE.BufferAttribute(new Float32Array(3 * vertexCounts[id]), 3);
    positions.setUsage(THREE.DynamicDrawUsage);
    const offset = 3 * vertexOffsets[id];
    positions.array.set(initialVertices.subarray(offset, offset + positions.array.length));
    const creased = volume ? splitCreases(indices, positions) : null;
    const renderPositions = creased
      ? new THREE.BufferAttribute(new Float32Array(3 * creased.vertexMap.length), 3).setUsage(THREE.DynamicDrawUsage)
      : positions;
    const geometry = new THREE.BufferGeometry();
    // The triangle and shell indices are relative to this flex's vertices.
    geometry.setIndex(new THREE.Uint32BufferAttribute(creased?.faces ?? indices, 1));
    geometry.setAttribute('position', renderPositions);
    const [r, g, b, opacity] = colors.subarray(4 * id, 4 * id + 4);
    const mesh = new THREE.Mesh(geometry, new THREE.MeshStandardMaterial({
      color: new THREE.Color(r, g, b), side: THREE.DoubleSide, roughness: 0.85,
      opacity, transparent: opacity < 1, depthWrite: opacity >= 1,
    }));
    mesh.frustumCulled = false;
    mesh.userData.vertexOffset = vertexOffsets[id];
    mesh.userData.vertexMap = creased?.vertexMap;
    mesh.userData.physicsPositions = positions;
    mesh.userData.movableBodies = vertexBodies.slice(vertexOffsets[id], vertexOffsets[id] + vertexCounts[id])
      .map(body => bodyDofs[body] ? body : 0);
    const wireGeometry = new THREE.BufferGeometry();
    const edgeStart = 2 * edgeOffsets[id];
    wireGeometry.setIndex(new THREE.Uint32BufferAttribute(edges.subarray(edgeStart, edgeStart + 2 * edgeCounts[id]), 1));
    wireGeometry.setAttribute('position', positions);
    const wire = new THREE.LineSegments(wireGeometry, new THREE.LineBasicMaterial({
      color: 0xffcb78, opacity: 0.66, transparent: true, depthTest: false, depthWrite: false,
    }));
    wire.frustumCulled = false;
    wire.visible = false;
    wire.renderOrder = 2;
    mesh.add(wire);
    group.add(mesh);
    surfaces.push({ geometry, positions, renderPositions, vertexMap: creased?.vertexMap, wire, offset });
  }

  return {
    group,
    setCollisionVisibility(visible) {
      for (const { wire } of surfaces) wire.visible = visible;
    },
    update(data) {
      const vertices = data.flexvert_xpos;
      for (const { geometry, positions, renderPositions, vertexMap, offset } of surfaces) {
        positions.array.set(vertices.subarray(offset, offset + positions.array.length));
        positions.needsUpdate = true;
        if (vertexMap) {
          for (let i = 0; i < vertexMap.length; i++) {
            const source = vertexMap[i];
            renderPositions.setXYZ(i, positions.getX(source), positions.getY(source), positions.getZ(source));
          }
          renderPositions.needsUpdate = true;
        }
        geometry.computeVertexNormals();
        geometry.computeBoundingBox();
        geometry.computeBoundingSphere();
      }
    },
  };
}

export function setupMujocoFlexDrag(canvas, camera, orbit, getSurface, setDrag) {
  const ray = new THREE.Raycaster();
  const plane = new THREE.Plane();
  const direction = new THREE.Vector3();
  const point = new THREE.Vector3();
  const vertex = new THREE.Vector3();
  const grabOffset = new THREE.Vector3();
  let active;

  function setRay(event) {
    const rect = canvas.getBoundingClientRect();
    ray.setFromCamera({
      x: 2 * (event.clientX - rect.left) / rect.width - 1,
      y: 1 - 2 * (event.clientY - rect.top) / rect.height,
    }, camera);
  }

  function cancel() {
    if (!active) return;
    const { pointer } = active;
    active = null;
    setDrag(null);
    orbit.enabled = true;
    canvas.style.cursor = '';
    if (canvas.hasPointerCapture(pointer)) canvas.releasePointerCapture(pointer);
  }

  canvas.addEventListener('pointerdown', event => {
    if (active || event.button !== 0 || !event.isPrimary) return;
    const group = getSurface();
    if (!group) return;
    setRay(event);
    group.updateWorldMatrix(true, true);
    const [hit] = ray.intersectObjects(group.children, false);
    if (!hit) return;
    const { object, face } = hit;
    const { movableBodies, vertexOffset, vertexMap } = object.userData;
    let nearest = -1;
    let distance = Infinity;
    for (const index of [face.a, face.b, face.c]) {
      const source = vertexMap?.[index] ?? index;
      if (!movableBodies[source]) continue;
      vertex.fromBufferAttribute(object.geometry.getAttribute('position'), index);
      object.localToWorld(vertex);
      const candidate = vertex.distanceToSquared(hit.point);
      if (candidate >= distance) continue;
      distance = candidate;
      nearest = source;
      grabOffset.copy(vertex).sub(hit.point);
    }
    if (nearest === -1) return;
    event.preventDefault();
    event.stopImmediatePropagation();
    plane.setFromNormalAndCoplanarPoint(camera.getWorldDirection(direction), hit.point);
    active = { pointer: event.pointerId, object, body: movableBodies[nearest], vertex: vertexOffset + nearest };
    canvas.setPointerCapture(event.pointerId);
    orbit.enabled = false;
    canvas.style.cursor = 'grabbing';
    const target = object.worldToLocal(point.copy(hit.point).add(grabOffset)).toArray();
    setDrag({ body: active.body, vertex: active.vertex, target });
  }, true);

  canvas.addEventListener('pointermove', event => {
    if (event.pointerId !== active?.pointer) return;
    setRay(event);
    if (ray.ray.intersectPlane(plane, point)) {
      const target = active.object.worldToLocal(point.add(grabOffset)).toArray();
      setDrag({ body: active.body, vertex: active.vertex, target });
    }
  });
  for (const type of ['pointerup', 'pointercancel', 'lostpointercapture']) {
    canvas.addEventListener(type, event => {
      if (event.pointerId === active?.pointer) cancel();
    });
  }
  window.addEventListener('blur', cancel);
  return { cancel };
}
