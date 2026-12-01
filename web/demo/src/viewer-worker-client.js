// SPDX-License-Identifier: Apache-2.0
import {RenderSceneAdapter} from 'lightusd/LightUSDLoader.js';
import {FileAssetResolver, HttpAssetResolver} from './online-usd-viewer.js';
import {markTransferredArrays} from './viewer-transfer-ownership.js';

export function composeInWorker({bytes, filename, resolver, budget, renderOptions, variantOverrides, collectPrimInfo, onProgress, onStatus, signal}) {
  if (signal?.aborted) return Promise.reject(new DOMException('Load cancelled', 'AbortError'));
  let descriptor;
  if (resolver instanceof FileAssetResolver) {
    const unique = new Map();
    for (const [path, file] of resolver.files) if (!unique.has(file)) unique.set(file, {file, path:file.webkitRelativePath || path});
    descriptor = {kind:'file', files:[...unique.values()]};
  } else if (resolver instanceof HttpAssetResolver) {
    descriptor = {kind:'http', baseUrl:resolver.baseUrl, githubRawDependencies:resolver.githubRawDependencies,
      githubRootRequested:resolver.githubRootRequested};
  } else return Promise.reject(new Error('Unsupported worker resolver'));
  const worker = new Worker(new URL('./viewer-load-worker.js', import.meta.url), {type:'module'});
  return new Promise((resolve, reject) => {
    let done = false;
    const finish = (error, result) => {
      if (done) return;
      done = true; signal?.removeEventListener('abort', cancel); worker.terminate();
      if (error) reject(error); else resolve(result);
    };
    const cancel = () => finish(new DOMException('Load cancelled', 'AbortError'));
    signal?.addEventListener('abort', cancel, {once:true});
    if (signal?.aborted) { cancel(); return; }
    worker.onerror = event => finish(new Error(event.message || 'Worker load failed'));
    worker.onmessageerror = () => finish(new Error('Worker returned an invalid scene'));
    worker.onmessage = ({data}) => {
      if (data.type === 'progress') onProgress?.(data.info);
      else if (data.type === 'status') onStatus?.(data.message);
      else if (data.type === 'error') { const error = new Error(data.message); error.code = data.code; finish(error); }
      else if (data.type === 'result') {
        try {
          for (const [key, size] of data.budgetRecords) budget.claim(key, size);
          markTransferredArrays(data.payload);
          const layer = new RenderSceneAdapter(null, null, data.payload);
          finish(null, {layer, sourceLayers:data.sourceLayers, variants:data.variants, composition:'references and payloads', compositionMs:data.compositionMs, conversionMs:data.conversionMs});
        } catch (error) { finish(error); }
      }
    };
    const file = bytes instanceof Blob;
  const copy = file ? bytes : bytes.slice();
    try {
      worker.postMessage({type:'load', bytes:file ? copy : copy.buffer, filename, resolver:descriptor, maxBytes:budget.maxBytes,
        budgetRecords:[...budget.records], renderOptions, variantOverrides, collectPrimInfo}, file ? [] : [copy.buffer]);
    } catch (error) { finish(error); }
  });
}
