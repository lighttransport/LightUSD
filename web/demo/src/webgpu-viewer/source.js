// SPDX-License-Identifier: Apache-2.0
import {LightUSDLoader} from 'lightusd/LightUSDLoader.js';
import {parseMaterialX} from 'lightusd-js/src/webgpu-mtlx/graph.js';
import {loadUSDRenderScene, SHADERBALL_COMMIT} from 'lightusd-js/src/webgpu-mtlx/usd-scene.js';
import {AssetBudget, chooseRootFile, FileAssetResolver, HttpAssetResolver, viewerAssetLimit} from '../online-usd-viewer.js';

const materialXRevision = '7b64921ef1d42f2d57871e9d2c43dc11f041f26b';
const libraryFiles = [
  'stdlib/stdlib_defs', 'stdlib/stdlib_ng', 'cmlib/cmlib_defs', 'cmlib/cmlib_ng',
  'pbrlib/pbrlib_defs', 'pbrlib/pbrlib_ng', 'nprlib/nprlib_defs', 'nprlib/nprlib_ng',
  'lights/lights_defs', 'bxdf/open_pbr_surface', 'bxdf/standard_surface',
  'bxdf/usd_preview_surface', 'bxdf/gltf_pbr', 'bxdf/disney_principled',
  ...['add', 'conductor', 'dielectric', 'diffuse', 'emission', 'generalized_schlick',
    'iridescence', 'layer', 'mix', 'sheen', 'sss', 'surface', 'translucent'].map(name => `bxdf/lama/lama_${name}`),
];
const rootPath = '/standard_shader_ball_scene';
const assetSuffix = 'full_assets/StandardShaderBall/standard_shader_ball_scene.usda';
const shaderBallURL = __LIGHTUSD_ASSETS_LOCAL__
  ? new URL(`./__lightusd_assets/usd-wg/${assetSuffix}`, document.baseURI).href
  : `https://raw.githubusercontent.com/usd-wg/assets/${SHADERBALL_COMMIT}/${assetSuffix}`;

// Retain only bounded, completed assets from the pinned example across looks.
function assetCache(maxBytes, sizeOf) {
  const entries = new Map();
  let bytes = 0;
  return {
    get(key) {
      const entry = entries.get(key);
      if (!entry) return undefined;
      entries.delete(key);
      entries.set(key, entry);
      return entry.value;
    },
    set(key, value) {
      const size = sizeOf(value);
      if (size > maxBytes) return;
      bytes -= entries.get(key)?.size ?? 0;
      entries.delete(key);
      while (bytes + size > maxBytes) {
        const [oldest, entry] = entries.entries().next().value;
        entries.delete(oldest);
        bytes -= entry.size;
      }
      entries.set(key, {value, size});
      bytes += size;
    },
  };
}
const shaderBallAssets = assetCache(96 * 1024 * 1024, bytes => bytes.byteLength);
const shaderBallImages = assetCache(112 * 1024 * 1024, image => image.data.byteLength);
const shaderBallFloorURL = new URL('maps/ground.ACEScg.exr', shaderBallURL).href;

let library, native;
function materialXLibrary() {
  library ??= Promise.all(libraryFiles.map(async name => {
    const url = `https://raw.githubusercontent.com/AcademySoftwareFoundation/MaterialX/${materialXRevision}/libraries/${name}.mtlx`;
    const response = await fetch(url);
    if (!response.ok) throw new Error(`Cannot load MaterialX library ${name} (HTTP ${response.status})`);
    return parseMaterialX(await response.text(), {source: url, allowIncludes: true});
  })).then(documents => ({
    definitions: Object.assign(Object.create(null), ...documents.map(doc => doc.definitions)),
    graphs: Object.assign(Object.create(null), ...documents.map(doc => doc.graphs)),
  })).catch(error => { library = null; throw error; });
  return library;
}

export async function loadScene(source, signal, onStatus) {
  native ??= (async () => {
    const loader = new LightUSDLoader(null, {maxMemoryLimitMB: 512});
    await loader.init({backend: 'core'});
    return loader.native_;
  })().catch(error => { native = null; throw error; });
  const variantOverrides = {};
  const budget = new AssetBudget(viewerAssetLimit(location.hostname));
  const progress = ({assetPath}) => onStatus(`Reading ${assetPath}`);
  let filename, resolver, bytes;
  if (source.files) {
    const file = chooseRootFile(source.files);
    for (const sidecar of source.files) budget.claim(sidecar.webkitRelativePath || sidecar.name, sidecar.size);
    resolver = new FileAssetResolver(source.files, budget, progress);
    resolver.signal = signal;
    filename = file.name;
    bytes = new Uint8Array(await file.arrayBuffer());
  } else {
    const url = new URL(source.look ? shaderBallURL : source.url, document.baseURI);
    if (!['http:', 'https:'].includes(url.protocol) || url.username || url.password) {
      throw new Error('Enter an HTTP or HTTPS USD URL without credentials.');
    }
    resolver = new HttpAssetResolver(new URL('.', url).href, budget, onStatus, progress, {signal, githubRawDependencies: true, preferRawGithub: Boolean(source.look), sharedAssets: source.look ? shaderBallAssets : null});
    filename = url.href;
    [, bytes] = await resolver.resolveAsync(filename);
    if (source.look) {
      const lookURL = new URL(`example_materials/${source.look}_openpbr.mtlx`, url);
      const [, lookBytes] = await resolver.resolveAsync(lookURL.href);
      const look = parseMaterialX(new TextDecoder().decode(lookBytes), {source: lookURL.href});
      const shader = look.nodes.find(node => node.category === 'open_pbr_surface');
      if (!shader) throw new Error('ShaderBall look has no OpenPBR Surface');
      const inputTypes = {float: 'float', color3: 'color3f', vector3: 'float3', boolean: 'bool'};
      const inputs = Object.entries(shader.inputs).map(([name, input]) => {
        if (!Object.hasOwn(inputTypes, input.type) || !/^\w+$/.test(name)
          || !/^(?:true|false|[0-9eE.,+\-\s]+)$/.test(input.value)) {
          throw new Error(`Unexpected ShaderBall OpenPBR input ${name}`);
        }
        const value = input.type.endsWith('3') ? `(${input.value})` : input.value;
        return `        ${inputTypes[input.type]} inputs:${name} = ${value}`;
      });
      // The pinned fixture inherits box_base. Bind the already-composed
      // child shaders so each surface uses its own authored image input.
      const room = ['back', 'front', 'ground', 'left', 'right', 'top'].map(name => `
        over "${name}" {
            token outputs:mtlx:surface.connect = <${rootPath}/materials/${name}/open_pbr_surface1.outputs:out>
        }`).join('');
      filename = new URL('LightUSDWebGPU.usda', url).href;
      bytes = new TextEncoder().encode(`#usda 1.0
(
  defaultPrim = "standard_shader_ball_scene"
  metersPerUnit = 0.01
  upAxis = "Y"
  startTimeCode = 3
  endTimeCode = 3
  subLayers = [@./standard_shader_ball_scene.usda@]
)
def Material "ShaderBallOpenPBR" {
    token outputs:mtlx:surface.connect = </ShaderBallOpenPBR/Surface.outputs:out>
    def Shader "Surface" {
        uniform token info:id = "ND_open_pbr_surface_surfaceshader"
${inputs.join('\n')}
        token outputs:out
    }
}
over "standard_shader_ball_scene" {
    over "materials" {${room}
    }
    over "shader_ball" {
        over "material_surface" (prepend apiSchemas = ["MaterialBindingAPI"]) {
            rel material:binding = </ShaderBallOpenPBR>
        }
    }
}
`);
      variantOverrides[`${rootPath}{surface_geometry}`] = 'triangulated';
    }
  }
  signal.throwIfAborted();
  return loadUSDRenderScene({
    native: await native, bytes, filename, resolver, variantOverrides, onStatus, library: materialXLibrary,
    imageCache: source.look ? shaderBallImages : null,
    texturePixelLimit: source.look ? url => url === shaderBallFloorURL ? 2048 ** 2 : 256 * 1024 : undefined,
    geometryFallbacks: source.look ? [
      {
        url: 'material_surface_geo/triangulated.usda',
        sourcePath: '/shader_ball/material_surface',
        path: `${rootPath}/shader_ball/material_surface`,
        materialPath: '/ShaderBallOpenPBR',
      },
      {
        url: 'layers/shaderball.usda',
        variantOverrides,
        path: `${rootPath}/shader_ball/neutral_objects/base`,
        materialPath: `${rootPath}/materials/neutral`,
      },
    ] : [],
  });
}
