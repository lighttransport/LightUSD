// SPDX-License-Identifier: Apache-2.0
import {
  Camera, DirectionalLight, Engine, EnvironmentLight, Geometry, GeometryAttribute,
  Mesh, OpenPBRMaterial, Render, Texture,
} from '@meimu/mutracer';
import {parseMaterialX} from '@meimu/mutracer/materialx';
import {colorToLinearRec709} from 'lightusd-js/src/webgpu-mtlx/color.js';
import {bakeDisplacement} from 'lightusd-js/src/webgpu-mtlx/displacement.js';

function materialXML(document) {
  const xml = globalThis.document.implementation.createDocument(null, 'materialx');
  const root = xml.documentElement;
  root.setAttribute('version', '1.39');
  root.setAttribute('colorspace', 'lin_rec709');
  function element(parent, tag, fields) {
    if (!/^[A-Za-z_][\w.-]*$/.test(tag)) throw new Error(`Invalid MaterialX element ${tag}`);
    const child = xml.createElement(tag);
    for (const [name, value] of Object.entries(fields)) {
      if (value !== undefined) child.setAttribute(name, Array.isArray(value) ? value.join(', ') : String(value));
    }
    parent.append(child);
    return child;
  }
  function port(parent, tag, name, value) {
    const {type, nodename, nodegraph, output, interfacename} = value;
    const literal = value.colorspace && /^color[34]$/.test(type) && value.value !== undefined
      ? colorToLinearRec709(Array.isArray(value.value) ? value.value : String(value.value).split(',').map(Number), value.colorspace)
      : value.value;
    element(parent, tag, {name, type, value: literal, nodename, nodegraph, output, interfacename});
  }
  function emitNode(parent, node) {
    const target = element(parent, node.category, {name: node.name, type: node.type, nodedef: node.nodedef});
    for (const [name, value] of Object.entries(node.inputs || {})) port(target, 'input', name, value);
  }
  for (const node of document.nodes) emitNode(root, node);
  const end = document.nodes.find(node => node.name === document.output?.nodename)
    || document.nodes.find(node => node.type === 'surfaceshader');
  if (!end) throw new Error('Missing surface output');
  if (end.category !== 'surfacematerial') {
    const material = element(root, 'surfacematerial', {name: '_lightusd_material', type: 'material'});
    port(material, 'input', 'surfaceshader', {type: 'surfaceshader', nodename: end.name});
  }
  return new XMLSerializer().serializeToString(xml);
}

function convertMaterial(document, index, warn) {
  const emitter = document.nodes.find(node => node.category === 'uniform_edf');
  if (emitter && document.nodes.length === 2 && document.nodes[1].category === 'surface') {
    const rgb = emitter.inputs.color.value;
    const peak = Math.max(1, ...rgb);
    return new OpenPBRMaterial({
      baseWeight: 0, specularWeight: 0, emissionColor: rgb.map(value => value / peak), emissionLuminance: peak,
    });
  }
  const parsed = parseMaterialX(materialXML(document));
  for (const warning of parsed.warnings) warn(`Material ${index} · ${warning}`);
  if (document.mediumOutput) {
    warn(`Material ${index} · MuTracer adapter does not yet import standalone volume graphs`);
  }
  for (const [id, image] of parsed.images) {
    if (!parsed.graph?.nodes.some(node => node.id === id)) continue;
    const decoded = document.images?.[image.file];
    if (!decoded || decoded.udim) {
      warn(`Material ${index} · MuTracer image unavailable: ${image.file}`);
      continue;
    }
    const texture = new Texture(decoded);
    texture.colorSpace = ['srgb_texture', 'srgb'].includes(decoded.colorspace) ? 'srgb' : 'linear';
    texture.flipY = true;
    if (image.wrapS) texture.wrapS = image.wrapS;
    if (image.wrapT) texture.wrapT = image.wrapT;
    parsed.graph.setInput(id, 'file', {type: 'filename', value: texture});
  }
  return new OpenPBRMaterial({...parsed.values, graph: parsed.graph});
}

function geometryFor(scene) {
  const byMaterial = Array.from({length: scene.materials.length}, () => []);
  for (let i = 0; i < scene.indices.length; i += 3) {
    byMaterial[scene.materialIds[i / 3]].push(scene.indices[i], scene.indices[i + 1], scene.indices[i + 2]);
  }
  const position = new GeometryAttribute(Float32Array.from(scene.positions), 3);
  const normal = new GeometryAttribute(Float32Array.from(scene.normals), 3);
  const tangent = scene.tangents?.length ? new GeometryAttribute(Float32Array.from(scene.tangents), 4) : undefined;
  const uvSets = (scene.uvSets?.length ? scene.uvSets : [scene.uvs])
    .map(values => new GeometryAttribute(Float32Array.from(values), 2));
  return byMaterial.flatMap((indices, index) => indices.length ? [[index, new Geometry({
    position, normal, tangent, uv: uvSets[scene.materials[index].uvIndex ?? 0],
    indices: new GeometryAttribute(Uint32Array.from(indices), 1),
  })]] : []);
}

function lightsFor(lighting) {
  const lights = [];
  const image = lighting?.environmentTexture;
  if (image) {
    const data = new Float32Array(image.data);
    for (let i = 0; i < data.length; i++) if (i % 4 !== 3) data[i] *= image.scale?.[i % 4] ?? 1;
    lights.push(new EnvironmentLight({map: new Texture({...image, data})}));
  } else {
    const rgb = lighting?.environment ?? [.12, .12, .12];
    lights.push(new EnvironmentLight({map: new Texture({data: Float32Array.of(...rgb, 1), width: 1, height: 1})}));
  }
  for (const {direction, radiance} of lighting?.directionalLights ?? [{direction: [-.5, .8, .4], radiance: [3.5, 3.2, 2.8]}]) {
    if (!radiance.some(value => value > 0)) continue;
    const light = new DirectionalLight({color: radiance});
    light.lookAt(direction.map(value => -value));
    lights.push(light);
  }
  return lights;
}

export async function createMuTracer(canvas, {maxSamples, warn}) {
  const engine = new Engine({canvas, backend: 'webgpu'});
  let render, meshes, source, disposed = false;
  try {
    await engine.init();
    engine.display.toneMapping = 'reinhard';
    render = new Render(engine, {
      maxSamples, resolutionScale: 0.5, maxBounces: 8,
      denoiser: {type: 'jnlm', schedule: 'progressive'},
    });
    engine.camera = new Camera({projection: 'perspective'});
    engine.on('error', error => warn(error.message));
    async function loadScene(scene) {
      const displaced = await bakeDisplacement(scene, engine.device);
      if (disposed) return;
      const materials = scene.materials.map((material, index) => convertMaterial(material, index, warn));
      meshes = geometryFor(displaced).map(([id, geometry]) => ({id, mesh: new Mesh(geometry, materials[id])}));
      engine.scene = {meshes: meshes.map(item => item.mesh), lights: lightsFor(scene.lighting)};
      engine.update();
      render.restart();
      source = scene;
    }
    return {
      get samples() { return render.samples; },
      get adapter() { return engine.device.adapterInfo; },
      loadScene,
      async setMaterialDocument(document, index) {
        const materials = source.materials.slice();
        const rebuild = document.displacementOutput || materials[index].displacementOutput;
        materials[index] = document;
        if (rebuild) {
          await loadScene({...source, materials});
          return;
        }
        const material = convertMaterial(document, index, warn);
        for (const item of meshes) if (item.id === index) item.mesh.materials[0] = material;
        engine.update();
        render.restart();
        source = {...source, materials};
      },
      setCamera({origin, target, fov}) {
        engine.camera.position = origin;
        engine.camera.fov = fov;
        engine.camera.lookAt(target);
        engine.update();
      },
      setExposure(value) { engine.display.toneMappingExposure = 2 ** value; },
      resize(width, height) { engine.display.setSize(width, height); },
      async frame() {
        const status = render.refine();
        if (status === 'error') throw engine.lastError || new Error('MuTracer rendering failed');
        if (render.samples > 0) engine.display.present(render);
      },
      async capture() {
        const blob = await engine.display.toBlob(render, {type: 'image/png'});
        return blob.arrayBuffer();
      },
      dispose() {
        if (disposed) return;
        disposed = true;
        render.dispose();
        engine.dispose();
      },
    };
  } catch (error) {
    render?.dispose();
    engine.dispose();
    throw error;
  }
}
