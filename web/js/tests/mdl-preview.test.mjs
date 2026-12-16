// SPDX-License-Identifier: Apache-2.0
import assert from 'node:assert/strict';
import { loadTydra } from './helpers/tydra-heap.mjs';
import createModule from '../src/lightusd/lightusd.js';

const encode = text => new TextEncoder().encode(text);
const native = await createModule();
const tydra = await loadTydra(native);
const mdl = encode(`mdl 1.7;
import ::OmniPBR::*;
export material Oak(color shade = color(0.2, 0.4, 0.6)) =
    OmniPBR::OmniPBR(diffuse_color_constant: shade, metallic_constant: 0.25);
`);

const usd = encode(`#usda 1.0
def Material "Look" (prepend references = @looks/oak.mdl@</MDL/Materials/Oak>) {
    over "Shader" { color3f inputs:shade = (0.8, 0.5, 0.25) }
}
def Mesh "Triangle" {
    rel material:binding = </Look>
    point3f[] points = [(0,0,0),(1,0,0),(0,1,0)]
    int[] faceVertexCounts = [3]
    int[] faceVertexIndices = [0,1,2]
    uniform token subdivisionScheme = "none"
}
`);

function flatten(input, filename, dependency) {
  const session = new native.FlattenSession();
  try {
    const begin = session.begin(input, filename, true);
    assert.ok(begin.success, begin.error);
    session.setRebaseAssetPaths(true);
    let step = session.step(null);
    if (dependency) {
      assert.equal(step.status, 'need-layer', step.error);
      const provided = session.provideLayer(step.key, dependency);
      assert.ok(provided.success, provided.error);
      step = session.step(null);
    }
    assert.equal(step.status, 'done', step.error);
    return step.data;
  } finally {
    session.delete();
  }
}

const root = flatten(usd, 'root.usda', mdl);
const converter = new native.USDZConverterNative();
try {
  assert.ok(converter.loadFromBinary(root, 'composed.usdc'));
  const ascii = converter.exportAsUSDA();
  assert.match(ascii, /outputs:mdl:surface.connect/);
  assert.match(ascii, /info:mdl:sourceAsset:subIdentifier/);
  assert.ok(converter.loadFromBinary(encode(ascii), 'composed.usda'));
  const crate = converter.exportAsUSDC();
  assert.ok(converter.loadFromBinary(crate, 'roundtrip.usdc'));
  assert.match(converter.exportAsUSDA(), /config:mdl:forward:diffuse_color_constant/);
} finally {
  converter.delete();
}
const stream = new tydra.RenderStream();
try {
  const load = stream.begin(root, 'scene.usdc');
  assert.ok(load.success, load.error);
  const material = stream.getAllMaterials().find(m => m.id >= 0);
  assert.ok(material);
  const info = stream.getMaterialMdlConfig(material.id);
  assert.equal(info.definition, 'Oak');
  assert.equal(info.version, '1.7');
  assert.equal(info.approximated, true);
  assert.ok(info.sourceAsset.endsWith('looks/oak.mdl'), info.sourceAsset);
  assert.ok(Math.abs(material.baseColor[0] - 0.8) < 1e-6, String(material.baseColor));
  assert.equal(material.metallic, 0.25);
  assert.ok(flatten(mdl, 'oak.mdl').length > 0);
} finally {
  stream.delete();
}
const portable = encode(`#usda 1.0
def Material "Look" {
    token outputs:mdl:surface.connect = </Look/Mdl.outputs:out>
    token outputs:surface.connect = </Look/Preview.outputs:surface>
    def Shader "Mdl" {
        uniform token info:implementationSource = "sourceAsset"
        uniform asset info:mdl:sourceAsset = @./missing.mdl@
        uniform token info:mdl:sourceAsset:subIdentifier = "Unknown"
        token outputs:out
    }
    def Shader "Preview" {
        uniform token info:id = "UsdPreviewSurface"
        color3f inputs:diffuseColor = (0.4, 0.5, 0.6)
        token outputs:surface
    }
}
def Mesh "Triangle" {
    rel material:binding = </Look>
    point3f[] points = [(0,0,0),(1,0,0),(0,1,0)]
    int[] faceVertexCounts = [3]
    int[] faceVertexIndices = [0,1,2]
    uniform token subdivisionScheme = "none"
}
`);
const fallback = new tydra.RenderStream();
try {
  fallback.setMeshOnly(true);
  const load = fallback.begin(portable, 'fallback.usda');
  assert.ok(load.success, load.error);
  // Mesh-only streams register materials while reading mesh output.
  assert.ok(fallback.getMesh(0));
  const look = fallback.getAllMaterials().find(m => m.primPath === '/Look');
  assert.equal(look.shaderType, 1);
  assert.ok(Math.abs(look.baseColor[0] - 0.4) < 1e-6, String(look.baseColor));
  const info = fallback.getMaterialMdlConfig(look.id);
  assert.equal(info.definition, 'Unknown');
  assert.equal(info.approximated, false);
} finally {
  fallback.delete();
}
console.log('PASS MDL composition and portable preview');
