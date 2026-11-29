#!/usr/bin/env node
// SPDX-License-Identifier: Apache-2.0
// Catalog only committed files: every deployed URL must exist at its pinned revision.
import fs from 'node:fs';
import path from 'node:path';
import {spawnSync} from 'node:child_process';
import {fileURLToPath} from 'node:url';

const root = process.env.LIGHTUSD_ASSETS_ROOT;
if (!root) throw new Error('Set LIGHTUSD_ASSETS_ROOT to the lightusd-assets checkout');
const checkout = fs.realpathSync(root);
const wg = fs.realpathSync(path.join(checkout, 'usd-wg/assets'));
const git = (dir, ...args) => {
  const result = spawnSync('git', ['-C', dir, ...args], {encoding:'utf8'});
  if (result.status !== 0) throw result.error || new Error(result.stderr || 'git failed');
  return result.stdout.trim();
};
const submoduleRevision = git(checkout, 'rev-parse', 'HEAD:usd-wg/assets');
if (git(wg, 'rev-parse', 'HEAD') !== submoduleRevision) throw new Error('usd-wg/assets must be checked out at the revision recorded by lightusd-assets HEAD');
const sources = [
  {id:'lightusd', root:checkout, revision:git(checkout, 'rev-parse', 'HEAD')},
  {id:'usd-wg', root:wg, revision:submoduleRevision},
];
const stages = [];
for (const source of sources) {
  const files = git(source.root, 'ls-tree', '-r', '--name-only', '-z', 'HEAD').split('\0').filter(Boolean);
  const names = new Set(files);
  function nearest(filename, pattern) {
    let dir = path.posix.dirname(filename);
    while (true) {
      const prefix = dir === '.' ? '' : `${dir}/`;
      const match = files.find(f => f.startsWith(prefix) && !f.slice(prefix.length).includes('/') && pattern.test(f.slice(prefix.length)));
      if (match && names.has(match)) return match;
      if (dir === '.') return null;
      dir = path.posix.dirname(dir);
    }
  }
  for (const file of files.filter(f => /\.(usd|usda|usdc|usdz)$/i.test(f))) {
    stages.push({source:source.id, path:file, readme:nearest(file, /^readme(?:\.[^/]*)?$/i), license:nearest(file, /^licen[sc]e(?:\.[^/]*)?$/i)});
  }
}
stages.sort((a,b) => a.source.localeCompare(b.source) || a.path.localeCompare(b.path));
const output = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '../src/lightusd-assets-catalog.json');
const result = JSON.stringify({version:1, sources:sources.map(({id,revision}) => ({id,revision})), stages}, null, 2) + '\n';
if (process.argv.includes('--check')) {
  if (!fs.existsSync(output) || fs.readFileSync(output, 'utf8') !== result) throw new Error('Catalog is stale; run npm run generate:assets-catalog');
  const auditFile = path.resolve(path.dirname(output), 'renderable-assets.json');
  if (!fs.existsSync(auditFile)) throw new Error('Renderable asset audit is missing; run npm run audit:assets-catalog');
  const audit = JSON.parse(fs.readFileSync(auditFile, 'utf8'));
  if (JSON.stringify(audit.sources) !== JSON.stringify(sources.map(({id,revision}) => ({id,revision})))) throw new Error('Renderable asset audit is stale; run npm run audit:assets-catalog');
  const catalogKeys = new Set(stages.map(({source,path}) => `${source}\0${path}`));
  if (audit.stages.some(({source,path}) => !catalogKeys.has(`${source}\0${path}`))) throw new Error('Renderable audit contains stages absent from catalog');
  console.log(`Catalog is current (${stages.length} stages)`);
} else {
  fs.writeFileSync(output, result);
  console.log(`Wrote ${stages.length} USD stages to ${output}`);
}
