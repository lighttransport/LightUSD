import assert from 'node:assert/strict';
import { AssetBudget, chooseRootFile, formatBytes, normalizeAssetKey, viewerAssetLimit } from '../src/online-usd-viewer-core.js';
import { verifiedStages } from '../src/renderable-filter.js';
import { githubContentsRequest } from '../src/online-usd-viewer-core.js';

assert.equal(normalizeAssetKey('./folder\\scene.usda'), 'folder/scene.usda');
assert.equal(formatBytes(200 * 1024 * 1024), '200.0 MiB');
const budget = new AssetBudget(10);
assert.equal(budget.claim('a', 6), true);
assert.equal(budget.claim('a', 6), false);
assert.throws(() => budget.claim('b', 5), /budget exceeded/);
assert.equal(viewerAssetLimit('localhost'), 400 * 1024 * 1024);
assert.equal(viewerAssetLimit('192.168.1.2'), 400 * 1024 * 1024);
assert.equal(viewerAssetLimit('100.64.0.1'), 400 * 1024 * 1024);
assert.equal(viewerAssetLimit('example.com'), 200 * 1024 * 1024);
assert.throws(() => budget.claim('b', 5), {code:'ASSET_BUDGET_EXCEEDED'});
assert.equal(chooseRootFile([{ name: 'folder/other.usda' }, { name: 'root.usda' }]).name, 'root.usda');
assert.equal(githubContentsRequest('https://raw.githubusercontent.com/usd-wg/assets/main/test_assets/a.usda').url,
  'https://api.github.com/repos/usd-wg/assets/contents/test_assets/a.usda?ref=main');
assert.equal(githubContentsRequest('https://github.com/usd-wg/assets/blob/main/test_assets/a.usda').headers.Accept,
  'application/vnd.github.raw+json');
assert.equal(githubContentsRequest('https://example.com/a.usda'), null);
const sampleCatalog = {sources:[{id:'x',revision:'one'}], stages:[{source:'x',path:'scene.usda'}, {source:'x',path:'material.usda'}]};
assert.deepEqual(verifiedStages(sampleCatalog, {sources:[{id:'x',revision:'one'}],stages:[{source:'x',path:'scene.usda'}]}), [sampleCatalog.stages[0]]);
assert.deepEqual(verifiedStages(sampleCatalog, {sources:[{id:'x',revision:'old'}],stages:[{source:'x',path:'scene.usda'}]}), []);
console.log('online USD viewer helpers: ok');

// A connected OpenPBR emission color must not override an authored zero
// emission luminance when a texture finishes loading.
const THREE = await import('three');
const { applyUSDMaterialFeatures } = await import('../src/usd-material-features.js');
const darkOpenPBR = new THREE.MeshPhysicalMaterial({emissive: 0xffffff});
darkOpenPBR.userData.rawData = {hasOpenPBR:true};
darkOpenPBR.emissiveIntensity = 0;
applyUSDMaterialFeatures(darkOpenPBR, 'emissiveMap');
assert.equal(darkOpenPBR.emissiveIntensity, 0);
