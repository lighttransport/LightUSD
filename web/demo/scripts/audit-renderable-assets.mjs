#!/usr/bin/env node
// SPDX-License-Identifier: Apache-2.0
// Rebuild the browser's verified renderable-stage list from the pinned checkouts.
import fs from 'node:fs';
import path from 'node:path';
import {spawn, spawnSync} from 'node:child_process';
import {fileURLToPath, pathToFileURL} from 'node:url';

const demo = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const checkout = process.env.LIGHTUSD_ASSETS_ROOT;
if (!checkout) throw new Error('Set LIGHTUSD_ASSETS_ROOT to the lightusd-assets checkout');
const roots = {lightusd:fs.realpathSync(checkout), 'usd-wg':fs.realpathSync(path.join(checkout, 'usd-wg/assets'))};
const catalog = JSON.parse(fs.readFileSync(path.join(demo, 'src/lightusd-assets-catalog.json'), 'utf8'));
const item = process.argv.indexOf('--worker');
if (item >= 0) {
  const asset = JSON.parse(process.argv[item + 1]);
  const base = roots[asset.source];
  const filename = path.resolve(base, asset.path);
  if (!filename.startsWith(base + path.sep)) throw new Error('Invalid stage path');
  const rootUrl = pathToFileURL(filename);
  const cache = new Map();
  const resolver = {
    baseUrl: new URL('.', rootUrl).href,
    rewrite(key) { return new URL(key, this.baseUrl).href; },
    setAsset(key, bytes) { cache.set(key, bytes); },
    async resolveAsync(key) {
      if (cache.has(key)) return [key, cache.get(key), key];
      const url = new URL(key, this.baseUrl);
      if (url.protocol !== 'file:') throw new Error('External dependency');
      const file = fs.realpathSync(fileURLToPath(url));
      if (!file.startsWith(base + path.sep)) throw new Error('Dependency outside checkout');
      const bytes = new Uint8Array(fs.readFileSync(file)); cache.set(key, bytes); return [key, bytes, url.href];
    },
  };
  try {
    const {default:create} = await import('../../js/src/lightusd/lightusd.js');
    const {flattenOverHttp} = await import('../../js/http-asset-resolver.js');
    const {RenderSceneAdapter} = await import('../../js/src/lightusd/LightUSDLoader.js');
    const native = await create();
    const flattened = await flattenOverHttp({renderer:{native}, rootBytes:new Uint8Array(fs.readFileSync(filename)), filename:path.basename(filename), resolver, packageAssets:false});
    const scene = await RenderSceneAdapter.create(native, flattened.rootBytes, 'root.usdc', {maxMemoryLimitMB:512});
    try {
      const meshes = scene.meshes.filter(mesh => mesh?.points?.length >= 9 && (!mesh.indices || mesh.indices.length >= 3)).length;
      const points = scene.points.filter(p => p?.points?.length >= 3).length;
      const curves = scene.curves.filter(c => c?.tessellatedPoints?.length >= 6).length;
      process.stdout.write(`\nAUDIT_JSON:${JSON.stringify({meshes,points,curves,renderable:meshes+points+curves>0})}\n`);
    } finally { scene.delete(); }
  } catch (error) { process.stdout.write(`\nAUDIT_JSON:${JSON.stringify({renderable:false,error:error.message})}\n`); }
} else {
  for (const source of catalog.sources) {
    const runGit = (...args) => {
      const result = spawnSync('git', ['-C', roots[source.id], ...args], {encoding:'utf8'});
      if (result.status !== 0) throw result.error || new Error(result.stderr || 'git failed');
      return result.stdout.trim();
    };
    if (runGit('rev-parse', 'HEAD') !== source.revision) throw new Error(`${source.id} checkout does not match the pinned catalog revision`);
    if (runGit('status', '--porcelain', '--untracked-files=no')) throw new Error(`${source.id} has tracked local changes; audit a clean pinned checkout`);
  }
  const concurrency = Math.max(1, Math.min(4, Number(process.env.LIGHTUSD_ASSET_AUDIT_JOBS) || 3));
  const timeout = Math.max(1000, Number(process.env.LIGHTUSD_ASSET_AUDIT_TIMEOUT_MS) || 60000);
  const basePath = fs.realpathSync(checkout);
  let next = 0, done = 0;
  const results = new Array(catalog.stages.length);
  async function worker() {
    while (next < catalog.stages.length) {
      const index = next++, asset = catalog.stages[index];
      const result = await new Promise(resolve => {
        const child = spawn(process.execPath, [fileURLToPath(import.meta.url), '--worker', JSON.stringify(asset)], {env:process.env, stdio:['ignore','pipe','pipe']});
        let output = '', errors = '';
        child.stdout.on('data', data => { output = (output + data).slice(-20000); });
        child.stderr.on('data', data => { errors = (errors + data).slice(-2000); });
        const timer = setTimeout(() => child.kill('SIGKILL'), timeout);
        child.on('error', error => { clearTimeout(timer); resolve({renderable:false,error:error.message}); });
        child.on('close', () => { clearTimeout(timer); const line = output.split('\n').findLast(l => l.startsWith('AUDIT_JSON:')); try { resolve(line ? JSON.parse(line.slice(11)) : {renderable:false,error:errors || 'timeout or worker failure'}); } catch { resolve({renderable:false,error:'invalid worker output'}); } });
      });
      results[index] = result; ++done;
      console.log(`${done}/${catalog.stages.length} ${result.renderable ? 'renderable' : 'excluded'} ${asset.source}/${asset.path}${result.error ? ` (${result.error.replaceAll(basePath, '<checkout>')})` : ''}`);
    }
  }
  await Promise.all(Array.from({length:concurrency}, worker));
  const stages = catalog.stages.filter((_, i) => results[i]?.renderable).map(({source,path}) => ({source,path}));
  const output = {version:1, sources:catalog.sources, stages};
  fs.writeFileSync(path.join(demo, 'src/renderable-assets.json'), JSON.stringify(output,null,2)+'\n');
  console.log(`Verified ${stages.length}/${catalog.stages.length} stages with renderable geometry`);
}
