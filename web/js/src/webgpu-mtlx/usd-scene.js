import {LightUSDLoader} from '../lightusd/LightUSDLoader.js';
// SPDX-License-Identifier: Apache-2.0
// Geometry diagnostic adapter. Material overrides are explicit in provenance.
import { Box3, BufferGeometry, BufferAttribute, Matrix4, Vector3 } from 'three';
import {createCoreRenderInspector,getCoreInspectorMesh} from '../lightusd/CoreRenderInspector.js';
import { HttpAssetResolver,flattenOverHttp } from '../../http-asset-resolver.js';
import { surfaceDocument } from './scene.js';
import { appendRectLights } from './usd-lights.js';
import { USDTextureSources } from './usd-texture-sources.js';
import { loadUSDMaterialXLibrary, materialXFromUSD } from './usd-graph.js';
import { compileGraph } from './graph.js';
import { fetchResource, decodeImage, atlasUDIMImages } from './resources.js';
import { parseIES, iesTiltReference } from './ies.js';
export const SHADERBALL_COMMIT = '3b75c2dad6a494897557dcca0098257bcf42a8c6';
function materialNodes(document) {
  const nodes = [...(document?.nodes || [])];
  const visit = graph => {
    nodes.push(...(graph?.nodes || []));
    for (const child of Object.values(graph?.graphs || {})) visit(child);
  };
  for (const graph of Object.values(document?.graphs || {})) visit(graph);
  return nodes;
}
/** Return static image resource keys used by translated MaterialX nodes. */
export function materialImageKeys(document) {
  const keys = new Set();
  for (const node of materialNodes(document)) {
    for (const input of ['file', 'filex', 'filey', 'filez']) {
      const port = node.inputs?.[input];
      if (node.category === 'measured_edf' && input === 'file') continue;
      if (port?.type === 'filename' && typeof port.value === 'string' && port.value) keys.add(port.value);
    }
  }
  return [...keys];
}
/** Return resolved IES resources used by measured EDF nodes. */
export function materialMeasuredProfileKeys(document) {
  return [...new Set(materialNodes(document).filter(node => node.category === 'measured_edf').map(node => node.inputs?.file).filter(port => port?.type === 'filename' && typeof port.value === 'string' && port.value).map(port => port.value))];
}
/** Return the single authored UV slot used by a material graph. */
export function materialUVIndex(document) {
  const slots = new Set();
  for (const node of materialNodes(document)) {
    if (node.category === 'texcoord' && node.inputs?.index?.value !== undefined) slots.add(Number(node.inputs.index.value));
    if (node.category === 'UsdPrimvarReader' || node.category === 'geompropvalue' || node.category === 'geompropvalueuniform') {
      const name = String(node.inputs?.varname?.value ?? node.inputs?.geomprop?.value ?? '').toLowerCase().replace(/[_-]/g, '');
      const match = name.match(/^(?:uv|uvset)([0-9]+)$/);
      if (match) slots.add(Number(match[1]));
    }
  }
  if (slots.size > 1) throw new Error(`Material graph uses multiple UV slots: ${[...slots].join(', ')}`);
  const value = slots.values().next().value;
  if (value !== undefined && (!Number.isInteger(value) || value < 0 || value > 31)) throw new Error('Material UV slot must be an integer in [0,31]');
  return value ?? 0;
}
/** Return static non-standard geometry properties used by a graph. */
export function materialGeompropNames(document) {
  const standard = new Set(['st','uv','uv0','texcoord','texcoord0','p','position','n','normal','t','tangent','b','bitangent','color','displaycolor','opacity','displayopacity']);
  const names = [...new Set(materialNodes(document).flatMap(node => {
    if (!['UsdPrimvarReader','geompropvalue','geompropvalueuniform'].includes(node.category)) return [];
    const raw = node.category === 'UsdPrimvarReader' ? node.inputs?.varname?.value : node.inputs?.geomprop?.value;
    if (typeof raw !== 'string') return [];
    const name = raw.toLowerCase().replace(/[_-]/g, '');
    return standard.has(name) || /^(?:uv|uvset)[0-9]+$/.test(name) ? [] : [raw];
  }))];
  if (names.length > 8) throw new Error(`Material graph uses more than eight custom geometry properties: ${names.join(', ')}`);
  return names;
}
/** Return the first custom geometry property for compatibility with older callers. */
export function materialGeompropName(document) {
  return materialGeompropNames(document)[0] || '';
}
export function decodeCustomPrimvar(item, vertexCount) {
  if (!item?.value || item.error) return null;
  const type = String(item.value.type || item.type || '').replace(/\[\]$/, '').toLowerCase();
  const scalarType = /^(?:float|half|double|int|uint)$/.test(type);
  const vectorMatch = type.match(/^(?:float|half|double|int|uint)([234])$/);
  const roleMatch = type.match(/^(?:color|normal|point|vector)([234])(?:f|h|d)?$/);
  const components = scalarType ? 1 : vectorMatch ? Number(vectorMatch[1]) : roleMatch ? Number(roleMatch[1]) : 0;
  if (!components || !['constant','uniform','vertex','varying','faceVarying'].includes(item.interpolation)) return null;
  const raw = item.value.value;
  const values = Array.isArray(raw) ? raw : [raw];
  const one = value => {
    const a = Array.isArray(value) ? value.map(Number) : [Number(value)];
    if (a.length !== components || a.some(v => !Number.isFinite(v))) return null;
    return components === 4 ? a : [...a, 0, 0, 1].slice(0, 3).concat([1]);
  };
  const out = new Array(vertexCount * 4).fill(0);
  if (item.interpolation === 'constant') {
    const value = one(values[0]); if (!value) return null;
    for (let i = 0; i < vertexCount; i++) out.splice(i * 4, 4, ...value);
    return out;
  }
  // The native render mesh may already have expanded uniform/face-varying
  // data into one value per emitted vertex. Preserve that stream when its
  // flattened length matches the render geometry; otherwise fail closed.
  if (values.length !== vertexCount) return null;
  for (let i = 0; i < vertexCount; i++) {
    const value = one(values[i]); if (!value) return null;
    out.splice(i * 4, 4, ...value);
  }
  return out;
}
/** Expand native index-range submeshes into one material ID per triangle. */
export function triangleMaterialIds(indexCount, fallback, submeshes = []) {
  if (!Number.isInteger(indexCount) || indexCount < 0 || indexCount % 3) throw new Error('index count must be a nonnegative multiple of three');
  if (!Number.isInteger(fallback) || fallback < 0) throw new Error('fallback material ID must be nonnegative');
  const ids = new Array(indexCount / 3).fill(fallback), occupied = new Uint8Array(indexCount / 3);
  for (const part of submeshes || []) {
    const start = Number(part?.start), count = Number(part?.count), material = Number(part?.materialId);
    if (!Number.isInteger(start) || !Number.isInteger(count) || !Number.isInteger(material) || start < 0 || count <= 0 || material < 0 || start % 3 || count % 3 || start + count > indexCount) throw new Error('invalid mesh material submesh');
    for (let i = start / 3, end = (start + count) / 3; i < end; i++) {
      if (occupied[i]) throw new Error('overlapping mesh material submeshes');
      occupied[i] = 1; ids[i] = material;
    }
  }
  return ids;
}
let nativePromise;
async function nativeModule() {
  if (!nativePromise) {
    nativePromise=(async()=>{
      const loader=new LightUSDLoader();
      await loader.init({backend:'core'});
      return loader.native_;
    })().catch(error=>{nativePromise=null;throw error;});
  }
  return nativePromise;
}
export async function loadShaderBallGeometry(onStatus = () => {}, { authoredLights = false, authoredMaterials = false } = {}) {
  const url = new URL('/__assets/full_assets/StandardShaderBall/standard_shader_ball_scene.usda', location.href);
  onStatus('Loading USD module…'); const native = await nativeModule();
  const response = await fetch(url); if (!response.ok) throw new Error('ShaderBall checkout is missing');
  const resolver=new HttpAssetResolver({baseUrl:new URL('.',url).href});
  return loadUSDRenderScene({
    native, bytes: new Uint8Array(await response.arrayBuffer()), filename: url.href, resolver,
    onStatus, authoredLights, authoredMaterials, diagnostic: true,
    variantOverrides: {'/standard_shader_ball_scene{surface_geometry}': 'triangulated'},
  });
}

export async function loadUSDRenderScene({
  native, bytes, filename, resolver, onStatus = () => {}, variantOverrides = {},
  authoredLights = true, authoredMaterials = true, diagnostic = false, library, geometryFallbacks = [],
  imageCache, texturePixelLimit = () => 256 * 1024,
}) {
  const sourceURL = new URL(filename, globalThis.location.href);
  const packaged = /\.usdz$/i.test(sourceURL.pathname);
  const textures = new USDTextureSources();
  onStatus('Composing USD layers and references…');
  const flattened = await flattenOverHttp({
    renderer: {native}, rootBytes: bytes, filename, resolver, onStatus,
    packageAssets: false, variantOverrides,
  });
  const loadAsset = async (url, options) => {
    if (diagnostic) return fetchResource(url, options);
    const key = resolver.baseUrl && !packaged ? url : decodeURIComponent(new URL(url).pathname.slice(1));
    const data = flattened.seedAssets?.get(key) || (await resolver.resolveAsync(key))[1];
    if (options?.maxBytes && data.byteLength > options.maxBytes) throw new Error('USD texture exceeds the byte budget');
    return data;
  };
  const loadImage = async (url, colorspace, maxPixels) => {
    resolver.signal?.throwIfAborted();
    const cacheKey = JSON.stringify([url, colorspace, maxPixels]);
    const cached = imageCache?.get(cacheKey);
    if (cached) return cached;
    const bytes = await loadAsset(url);
    const image = await decodeImage(bytes, { filename: url, colorspace, maxPixels, allowDownsample: true });
    resolver.signal?.throwIfAborted();
    imageCache?.set(cacheKey, image);
    return image;
  };
  const document=new native.LayerDocument();
  let layer;
  const fallbackLayers = new Map(), fallbackMeshes = new Map();
  try {
    const loaded=document.load(flattened.rootBytes);
    if(!loaded.success)throw Error(loaded.error||document.error());
    const shadingGraph=JSON.parse(document.getShadingGraphJSON());
    const textureBase = packaged ? 'https://local.invalid/root.usd'
      : !resolver.baseUrl ? new URL(filename, 'https://local.invalid/').href : sourceURL.href;
    textures.register(shadingGraph, textureBase);
    layer=await createCoreRenderInspector(native,flattened.rootBytes,filename,{loadTextures:false});
    for (const fallback of geometryFallbacks) {
      const url = new URL(fallback.url, sourceURL).href;
      let fallbackLayer = fallbackLayers.get(url);
      if (!fallbackLayer) {
        let rootBytes = await loadAsset(url);
        if (fallback.variantOverrides) {
          ({rootBytes} = await flattenOverHttp({
            renderer: {native}, rootBytes, filename: url, resolver, onStatus,
            packageAssets: false, variantOverrides: fallback.variantOverrides,
          }));
        }
        fallbackLayer = await createCoreRenderInspector(native, rootBytes, url, {loadTextures: false});
        fallbackLayers.set(url, fallbackLayer);
      }
      function find(node) {
        if (node.absPath === (fallback.sourcePath || fallback.path) && node.nodeType?.toLowerCase() === 'mesh') {
          return node;
        }
        for (const child of node.children || []) {
          const match = find(child);
          if (match) return match;
        }
      }
      for (let i = 0; i < fallbackLayer.numRootNodes(); i++) {
        const node = find(fallbackLayer.getRootNode(i));
        if (!node) continue;
        fallbackMeshes.set(fallback.path, {node, layer: fallbackLayer, materialPath: fallback.materialPath});
        break;
      }
    }
    const primvarSnapshots = {};
    const collectPrimvars = node => {
      if (node.nodeType?.toLowerCase() === 'mesh' && layer.getMeshPrimvarsJSON) {
        try { const snapshot = JSON.parse(layer.getMeshPrimvarsJSON(node.contentId)); if (snapshot?.primPath) primvarSnapshots[snapshot.primPath] = snapshot; } catch { /* keep mesh loading available */ }
      }
      for (const child of node.children || []) collectPrimvars(child);
    };
    if (layer.getMeshPrimvarsJSON) for (let i = 0; i < layer.numRootNodes(); i++) collectPrimvars(layer.getRootNode(i));
    const availablePrimvars = new Set(Object.values(primvarSnapshots).flatMap(snapshot => Object.keys(snapshot.primvars || {})));
    let mtlxLibrary, translatedMaterials = {}, compiledMaterials = {}, authoredImages = {}, imageDescriptors = {}, textureDiagnostics = [], translationDiagnostics = [];
    if (authoredMaterials) {
      mtlxLibrary = library ? await library() : await loadUSDMaterialXLibrary();
      for (const material of shadingGraph.prims.filter(prim => prim.type === 'Material')) {
        try {
          const document = materialXFromUSD(shadingGraph, material.path, { library: mtlxLibrary, resolveAsset: textures.resolveAsset });
          document.foldStaticBranches = !diagnostic;
          const geompropNames = materialGeompropNames(document).filter(name => availablePrimvars.has(name));
          document.geompropNames = geompropNames;
          document.geompropName = geompropNames[0] || '';
          translatedMaterials[material.path] = document;
        } catch (error) { translationDiagnostics.push({ path: material.path, error: String(error.message || error) }); }
      }
      const neededAssetKeys = new Set(Object.values(translatedMaterials).flatMap(materialImageKeys));
      const measuredProfileKeys = new Set(Object.values(translatedMaterials).flatMap(materialMeasuredProfileKeys));
      for (const [key, request] of textures.requests) {
        if (!neededAssetKeys.has(key) && !measuredProfileKeys.has(key)) continue;
        if (measuredProfileKeys.has(key)) {
          try {
            const iesBytes = await loadAsset(request.url, { maxBytes: 4 * 1024 * 1024 });
            const tiltReference = iesTiltReference(iesBytes);
            const externalTilt = tiltReference ? await loadAsset(new URL(tiltReference, request.url).toString(), { maxBytes: 64 * 1024 }) : null;
            const profile = parseIES(iesBytes, { externalTilt });
            for (const document of Object.values(translatedMaterials)) if (materialMeasuredProfileKeys(document).includes(key)) (document.measuredProfiles ||= {})[key] = profile;
          } catch (error) { textureDiagnostics.push({ key, url: request.url, error: String(error.message || error) }); }
          if (!neededAssetKeys.has(key)) continue;
        }
        try {
          const decode = async filename => {
            const image = await loadImage(filename, request.colorspace, texturePixelLimit(filename));
            if (image.resizedFrom) textureDiagnostics.push({
              key, url: filename, diagnostic: 'bounded downsample applied',
              resizedFrom: image.resizedFrom, size: { width: image.width, height: image.height },
            });
            return image;
          };
          let image;
          if (request.udim) {
            const source = request.sources[0].source, tiles = []; let decodedBytes = 0;
            for (let id = 1001; id <= 1100; id++) {
              const u = (id - 1001) % 10, v = Math.floor((id - 1001) / 10);
              const tileName = request.authored.replace(/<UDIM>/ig, String(id)).replace(/<UVTILE>/ig, `u${u + 1}_v${v + 1}`).replace(/%04d/ig, String(id).padStart(4, '0')).replace(/%\(UDIM\)d/ig, String(id));
              const tileURL = new URL(tileName, source).href;
              try {
                const tileImage = await decode(tileURL);
                decodedBytes += tileImage.data.byteLength;
                if (decodedBytes > 48 * 1024 * 1024) throw new Error('UDIM images exceed decoded byte budget');
                tiles.push({ id, image: tileImage });
              }
              catch (error) { if (!/HTTP 404\b/.test(String(error?.message || error))) throw error; }
            }
            if (!tiles.length) throw new Error(`No UDIM tiles found for ${request.authored}`);
            image = atlasUDIMImages(tiles);
          } else {
            image = await decode(request.url);
          }
          authoredImages[key] = image;
          imageDescriptors[key] = { offset: 0, width: image.width, height: image.height, levels: 1, colorspace: request.colorspace, ...(image.udim ? { udim: image.udim } : {}) };
        } catch (error) { textureDiagnostics.push({ key, url: request.url, error: String(error.message || error) }); }
      }
      for (const [path, document] of Object.entries(translatedMaterials)) {
        try { document.uvIndex = materialUVIndex(document); compiledMaterials[path] = compileGraph(document, { material: true, output: document.output, imageDescriptors, uvIndex: document.uvIndex, geompropNames: document.geompropNames || [] }); if (document.displacementOutput) compileGraph(document, { output: document.displacementOutput, imageDescriptors, uvIndex: document.uvIndex, geompropNames: document.geompropNames || [] }); if (document.mediumOutput) compileGraph(document, { output: document.mediumOutput, imageDescriptors, uvIndex: document.uvIndex, geompropNames: document.geompropNames || [] }); }
        catch (error) { translationDiagnostics.push({ path, phase: 'compile', error: String(error.message || error) }); }
      }
    }
    // Native material serialization is reduced, NOT an authored graph export.
    // Preserve this diagnostic snapshot without substituting it for source graphs.
    const authored = { materialSerializationIsLossy: true, shadingGraph, translatedMaterials, compiledMaterials, translationDiagnostics, textureDiagnostics, textureSources: textures.snapshot(), primvarSnapshots, materials: [], lights: [], bindings: [] };
    for (let i = 0; i < layer.numMaterials(); i++) {
      const serialized = layer.getMaterialWithFormat(i, 'json');
      let material = serialized;
      try { material = JSON.parse(serialized.data || serialized); } catch { /* retain serializer diagnostics */ }
      authored.materials.push({ id: i, path: material.abs_path || material.primPath || material.path || '', serialized });
    }
    authored.materialPaths = Object.fromEntries(authored.materials.filter(m => m.path).map(m => [m.path, m.id]));
    const authoredDocuments = {};
    if (authoredMaterials) for (const material of authored.materials) {
      const document = translatedMaterials[material.path];
      if (document && compiledMaterials[material.path]) {
        const used = new Set(materialImageKeys(document));
        document.images = Object.fromEntries([...used].filter(key => authoredImages[key]).map(key => [key, authoredImages[key]]));
        authoredDocuments[material.id] = document;
      }
    }
    for (let i = 0; i < layer.numLights(); i++) authored.lights.push(layer.getLight(i));
    for (const light of authored.lights.filter(light => light.type === 'dome' && light.textureFile)) {
      const key = textures.resolveAsset(light.textureFile, { propertyPath: `${light.absPath || '/dome'}.textureFile`, colorspace: 'lin_rec709' });
      const request = textures.requests.get(key);
      light.textureImage = await loadImage(request.url, request.colorspace, 256 * 1024);
    }
    const customGeompropNames = [...new Set(Object.values(authoredDocuments).flatMap(document => document.geompropNames || (document.geompropName ? [document.geompropName] : [])))];
    const geompropSets = Object.fromEntries(customGeompropNames.map(name => [name, []]));
    const positions = [], normals = [], uvs = [], uvSets = [], tangents = [], colors = [], indices = [], materialIds = [];
    const read = d => {
      if (!d?.length) return null;
      if (ArrayBuffer.isView(d)) return d.slice();
      const C = ({ f32: Float32Array, u32: Uint32Array, snorm8: Int8Array, snorm16: Int16Array })[d.dtype];
      if (!C) throw new Error(`Unsupported USD attribute encoding ${d.dtype}`);
      const copy = new C(native.HEAPU8.buffer, d.ptr, d.length).slice();
      if (d.dtype === 'snorm8' || d.dtype === 'snorm16') return Float32Array.from(copy, v => Math.max(-1, v / (d.dtype === 'snorm8' ? 127 : 32767)));
      return copy;
    };
    let camera;
    const geoBounds = new Box3(), vertex = new Vector3();
    const usedFallbacks = [];
    const loadedMeshPaths = new Set();
    function visit(node) {
      const matrix = new Matrix4().fromArray(node.globalMatrix || new Matrix4().elements);
      if (!camera && node.nodeType?.toLowerCase() === 'camera') {
        const c = layer.getCamera(node.contentId), m = matrix.elements;
        if (c.fovY > 0) camera = { origin: [m[12], m[13], m[14]], target: [m[12] - m[8], m[13] - m[9], m[14] - m[10]], fov: c.fovY * 180 / Math.PI };
      }
      if (node.nodeType?.toLowerCase() === 'mesh') {
        const index = node.contentId;
        let mesh = Number.isInteger(index) && index >= 0 && index < layer.numMeshes()
          ? getCoreInspectorMesh(layer, index) : null;
        const fallback = fallbackMeshes.get(node.absPath);
        if (!mesh?.points?.length && fallback) {
          const original = getCoreInspectorMesh(fallback.layer, fallback.node.contentId);
          const materialId = authored.materialPaths[fallback.materialPath];
          if (materialId === undefined) throw new Error(`Missing ShaderBall material: ${fallback.materialPath}`);
          if (original?.points?.length) {
            mesh = {...original, absPath: node.absPath, materialId, submeshes: []};
            usedFallbacks.push(node.absPath);
          }
        }
        if (!mesh?.points?.length) {
          for (const child of node.children || []) visit(child);
          return;
        }
        const binding = {path: mesh.absPath, materialId: mesh.materialId, submeshes: mesh.submeshes || [], hasSubmeshes: !!mesh.hasSubmeshes, vertexOffset: positions.length / 3, indexOffset: indices.length};
        const p = read(mesh.points);
        // Tydra omits an index buffer for vertices already expanded to triangle soup.
        const ix = read(mesh.faceVertexIndices) || Uint32Array.from({length: p.length / 3}, (_, i) => i);
        if (!ix.length) return;
        if (indices.length + ix.length > 6_000_000) throw new Error('USD scene exceeds the triangle budget');
        authored.bindings.push(binding);
        loadedMeshPaths.add(mesh.absPath);
        if(p.length%3 || ix.length%3 || ix.some(index=>!Number.isInteger(index)||index<0||index>=p.length/3))throw Error(`Invalid core triangle mesh: ${mesh.absPath}`);
        const geo = new BufferGeometry(); geo.setAttribute('position', new BufferAttribute(p, 3)); geo.setIndex(new BufferAttribute(ix, 1));
        const n = read(mesh.normals), uv = read(mesh.uv0), tangent = read(mesh.tangents), color = read(mesh.colors || mesh.color), opacity = read(mesh.colorOpacities);
        const meshUVSets = [];
        for (const value of Object.values(mesh.uvSets || {})) meshUVSets[value.slotId] = read(value.data);
        const uvSlotCount = Math.max(uvSets.length, meshUVSets.length, 1);
        const priorVertexCount = positions.length / 3;
        while (uvSets.length < uvSlotCount) uvSets.push(new Array(priorVertexCount * 2).fill(0));
        if (n?.length === p.length) geo.setAttribute('normal', new BufferAttribute(n, 3)); else geo.computeVertexNormals();
        geo.applyMatrix4(matrix);
        const ps = geo.attributes.position.array, ns = geo.attributes.normal.array, offset = positions.length / 3;
        for (let i = 0; i < ps.length; i++) { positions.push(ps[i]); normals.push(ns[i]); }
        const mirrored = matrix.determinant() < 0;
        for (let i = 0; i < ps.length / 3; i++) {
          if (tangent?.length === ps.length / 3 * 4) {
            vertex.fromArray(tangent, i * 4).transformDirection(matrix);
            tangents.push(vertex.x, vertex.y, vertex.z, tangent[i * 4 + 3] * (mirrored ? -1 : 1));
          } else tangents.push(0, 0, 0, 1);
        }
        const vertexCount = ps.length / 3, snapshot = primvarSnapshots[mesh.absPath];
        for (const name of customGeompropNames) {
          const values = decodeCustomPrimvar(snapshot?.primvars?.[name], vertexCount) || new Array(vertexCount * 4).fill(0);
          for (const value of values) geompropSets[name].push(value);
        }
        for (let i = 0; i < ps.length / 3 * 2; i++) uvs.push(uv?.[i] ?? 0);
        for (let slot = 0; slot < uvSets.length; slot++) {
          const values = meshUVSets[slot] || (slot === 0 ? uv : null);
          for (let i = 0; i < ps.length / 3 * 2; i++) uvSets[slot].push(values?.[i] ?? 0);
        }
        for (let i = 0; i < ps.length / 3; i++) {
          if (color?.length === ps.length / 3 * 4) colors.push(color[i * 4], color[i * 4 + 1], color[i * 4 + 2], color[i * 4 + 3]);
          else if (color?.length === ps.length / 3 * 3) colors.push(color[i * 3], color[i * 3 + 1], color[i * 3 + 2], opacity?.[i] ?? 1);
          else colors.push(0, 0, 0, 1);
        }
        for (let i = 0; i < ix.length; i += 3) {
          indices.push(ix[i] + offset, ix[i + (mirrored ? 2 : 1)] + offset, ix[i + (mirrored ? 1 : 2)] + offset);
        }
        binding.vertexCount = ps.length / 3;
        binding.indexCount = ix.length;
        const mat = Number.isInteger(mesh.materialId) && mesh.materialId >= 0 ? mesh.materialId : 0;
        for (const id of triangleMaterialIds(ix.length, mat, mesh.submeshes)) materialIds.push(id);
        geo.dispose();
      }
      for (const child of node.children || []) visit(child);
    }
    for (let i = 0; i < layer.numRootNodes(); i++) visit(layer.getRootNode(i));
    for (const [path, fallback] of fallbackMeshes) {
      if (!loadedMeshPaths.has(path)) visit({...fallback.node, absPath: path, contentId: -1});
    }
    if (!indices.length) throw new Error('USD conversion produced no triangles');
    if (diagnostic && !camera) throw new Error('ShaderBall authored camera was not found');
    if (!camera) {
      geoBounds.makeEmpty();
      for (let i = 0; i < positions.length; i += 3) geoBounds.expandByPoint(vertex.fromArray(positions, i));
      const target = geoBounds.getCenter(vertex).toArray();
      const radius = Math.max(geoBounds.getSize(vertex).length(), 0.01);
      camera = {target, origin: target.map((value, axis) => value + radius * [0.9, 0.65, 1.1][axis]), fov: 45};
    }
    onStatus(`Prepared ${indices.length / 3} triangles and ${Object.keys(authoredDocuments).length} authored materials`);
    if (usedFallbacks.length) authored.geometryDiagnostic = `Recovered authored ShaderBall meshes: ${usedFallbacks.map(path => path.split('/').at(-1)).join(', ')}`;
    const materialCount = materialIds.reduce((count, id) => Math.max(count, id + 1), Math.max(2, authored.materials.length));
    const materials = Array.from({ length: materialCount }, (_, id) => authoredDocuments[id] || (diagnostic && id === 1 ? surfaceDocument([0.8, 0.45, 0.15], 1, 0.25) : surfaceDocument([0.35, 0.35, 0.35], 0, 0.7)));
    const scene={ positions, normals, uvs, uvSets, tangents, colors, indices, materialIds, geompropSets, authored, materials, camera, provenance: { asset: diagnostic ? 'StandardShaderBall' : filename, ...(diagnostic ? {commit: SHADERBALL_COMMIT, variant: 'triangulated'} : {}), materialOverride: authoredMaterials ? 'partial-authored' : true, authoredMaterialCount: Object.keys(authoredDocuments).length, lightingOverride: true, referenceReady: false } };
    return authoredLights && authored.lights.length ? appendRectLights(scene,authored.lights) : scene;
  } finally { for (const fallbackLayer of fallbackLayers.values()) fallbackLayer.delete(); layer?.delete(); document.delete(); }
}
