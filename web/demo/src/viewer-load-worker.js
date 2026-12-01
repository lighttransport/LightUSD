// SPDX-License-Identifier: Apache-2.0
import {LightUSDLoader} from 'lightusd/LightUSDLoader.js';
import {AssetBudget, FileAssetResolver, HttpAssetResolver, composeLayer} from './online-usd-viewer.js';

// A worker is dedicated to one load. Transfer only owned JS buffers, and
// deduplicate shared buffers before posting to avoid DataCloneError.
function collectBuffers(root) {
  const buffers = new Set(), seen = new Set(), pending = [root];
  while (pending.length) {
    const value = pending.pop();
    if (!value || typeof value !== 'object' || seen.has(value)) continue;
    seen.add(value);
    if (value instanceof ArrayBuffer) { buffers.add(value); continue; }
    if (ArrayBuffer.isView(value)) { if (value.buffer instanceof ArrayBuffer) buffers.add(value.buffer); continue; }
    if (value instanceof Map) { for (const [key, item] of value) pending.push(key, item); }
    else for (const item of Object.values(value)) pending.push(item);
  }
  return buffers;
}

self.onmessage = async ({data}) => {
  if (data?.type !== 'load') return;
  const budget = new AssetBudget(data.maxBytes);
  let layer;
  try {
    for (const [key, size] of data.budgetRecords) budget.claim(key, size);
    let lastProgress = 0;
    const progress = info => {
      const now = performance.now();
      if (now - lastProgress < 100 && info?.phase !== 'asset-batch' && info?.percentage !== 100 && !info?.done) return;
      lastProgress = now; self.postMessage({type:'progress', info});
    };
    const status = message => self.postMessage({type:'status', message});
    let resolver;
    if (data.resolver.kind === 'file') {
      const files = data.resolver.files.map(({file, path}) => ({name:file.name, webkitRelativePath:path, size:file.size, arrayBuffer:() => file.arrayBuffer()}));
      resolver = new FileAssetResolver(files, budget, progress);
    } else {
      resolver = new HttpAssetResolver(data.resolver.baseUrl, budget, status, progress,
        {githubRawDependencies:data.resolver.githubRawDependencies});
      resolver.githubRootRequested = data.resolver.githubRootRequested;
    }
    const loader = new LightUSDLoader(null, {maxMemoryLimitMB:512});
    await loader.init({backend:'core', useZstdCompressedWasm:false, useMemory64:false});
    const record = await composeLayer({loader, bytes:data.bytes instanceof Blob ? data.bytes : new Uint8Array(data.bytes), filename:data.filename, resolver,
      renderOptions:data.renderOptions, variantOverrides:data.variantOverrides, collectPrimInfo:data.collectPrimInfo, onProgress:progress, onStatus:status});
    layer = record.layer;
    const payload = {filename:layer.filename, archiveEntries:layer.archiveEntries,
      meshes:layer.meshes, points:layer.points, curves:layer.curves, nodes:layer.nodes,
      lights:layer.lights, cameras:layer.cameras, pointInstancers:layer.pointInstancers,
      pointInstanceDraws:layer.pointInstanceDraws, skeletons:layer.skeletons,
      unsupportedRenderables:layer.unsupportedRenderables, animations:layer.animations,
      animationInfos:layer.animationInfos, stats:layer.stats, ...layer.sceneMetadata};
    const message = {type:'result', payload, sourceLayers:record.sourceLayers, variants:record.variants, compositionMs:record.compositionMs, conversionMs:record.conversionMs,
      budgetRecords:[...budget.records]};
    self.postMessage(message, [...collectBuffers(message)]);
  } catch (error) {
    self.postMessage({type:'error', message:error?.message || String(error), code:error?.code || ''});
  } finally { layer?.delete?.(); }
};
