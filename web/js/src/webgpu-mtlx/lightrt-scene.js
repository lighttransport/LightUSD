// SPDX-License-Identifier: Apache-2.0
import createLightUSDModule from '../lightusd/lightusd.js';

export async function buildLightRTTopology(scene) {
  const native = await (await createLightUSDModule()).loadFeature('raytrace');
  const tracer = new native.LightRTPathTracer();
  try {
    const positions = new Float32Array(scene.indices.length * 3);
    for (let i = 0; i < scene.indices.length; i++) {
      const vertex = scene.indices[i] * 3;
      positions.set(scene.positions.slice(vertex, vertex + 3), i * 3);
    }
    if (!tracer.build(positions, new Float32Array(positions.length), new Float32Array(positions.length),
      new Float32Array(scene.indices.length * 4), new Int32Array(scene.indices.length / 3), new Float32Array(0))) {
      throw new Error(tracer.error());
    }
    const data = tracer.webGPUScene();
    if (!data) throw new Error('LightRT did not export a WebGPU scene');
    return flattenLightRTTopology(data, scene.indices.length / 3);
  } finally {
    tracer.delete();
  }
}

// Flatten the exported wide tree into the renderer's depth-first escape-link
// layout. Primitive IDs point back to the original scene's shading attributes.
export function flattenLightRTTopology(data, triangleCount) {
  const {width} = data;
  const nodeStride = width * 8, blockStride = width * 10;
  if (![4, 8].includes(width) || data.nodes.length !== data.nodeCount * nodeStride
    || data.blocks.length !== data.blockCount * blockStride) throw new Error('Unsupported LightRT export layout');
  const bounds = new Float32Array(data.nodes.buffer, data.nodes.byteOffset, data.nodes.length);
  const positions = new Float32Array(data.blocks.buffer, data.blocks.byteOffset, data.blocks.length);
  const nodes = [], order = [], seen = new Set(), primitives = new Set();
  const rootMin = [Infinity, Infinity, Infinity], rootMax = [-Infinity, -Infinity, -Infinity];
  function visit(ref, lo, hi) {
    if (nodes.length >= data.nodeCount + triangleCount + 1) throw new Error('Invalid LightRT tree size');
    const node = {lo, hi, first: 0, count: 0, escape: 0};
    nodes.push(node);
    if (ref >>> 31) {
      const firstBlock = (ref & 0x7fffffff) >>> 4, blockCount = ref & 15;
      if (firstBlock + blockCount > data.blockCount) throw new Error('Invalid LightRT leaf');
      node.first = order.length;
      for (let i = firstBlock; i < firstBlock + blockCount; i++) {
        const offset = i * blockStride;
        for (let lane = 0; lane < width; lane++) {
          const id = data.blocks[offset + 9 * width + lane];
          if (id === 0xffffffff) continue;
          if (id >= triangleCount || primitives.has(id)) throw new Error('Invalid LightRT primitive ID');
          primitives.add(id);
          order.push(id);
          for (let axis = 0; axis < 3; axis++) {
            const coordinate = offset + axis * width + lane;
            const start = positions[coordinate];
            const ends = [start, start + positions[coordinate + 3 * width], start + positions[coordinate + 6 * width]];
            rootMin[axis] = Math.min(rootMin[axis], ...ends);
            rootMax[axis] = Math.max(rootMax[axis], ...ends);
          }
        }
      }
      node.count = order.length - node.first;
    } else {
      if (ref >= data.nodeCount || seen.has(ref)) throw new Error('Invalid LightRT node reference');
      seen.add(ref);
      const offset = ref * nodeStride, count = data.nodes[offset + 7 * width];
      if (count < 1 || count > data.width) throw new Error('Invalid LightRT child count');
      for (let lane = 0; lane < count; lane++) {
        const low = [0, 1, 2].map(axis => bounds[offset + axis * width + lane]);
        const high = [3, 4, 5].map(axis => bounds[offset + axis * width + lane]);
        visit(data.nodes[offset + 6 * width + lane], low, high);
      }
    }
    node.escape = nodes.length;
  }
  visit(data.root, rootMin, rootMax);
  if (order.length !== triangleCount) throw new Error('LightRT triangle count mismatch');
  return {nodes, order};
}
