// Run against a local Vite server: node tests/assets-browser-smoke.mjs [URL]
import puppeteer from 'puppeteer';
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import {PNG} from 'pngjs';
const url = process.argv[2] || 'http://127.0.0.1:4175/usd-assets.html';
const browser = await puppeteer.launch({headless:true, args:['--no-sandbox','--enable-unsafe-swiftshader']});
try {
  const page = await browser.newPage();
  await page.setViewport({width:1280,height:800});
  page.on('pageerror', e => console.error('page error:', e));
  if (process.env.LIGHTUSD_ASSETS_MOCK_ROOT) {
    const repoRoot = process.env.LIGHTUSD_ASSETS_MOCK_ROOT;
    await page.setRequestInterception(true);
    page.on('request', req => {
      const u = new URL(req.url());
      if (u.hostname === 'raw.githubusercontent.com') {
        const parts = u.pathname.split('/').filter(Boolean);
        if (!['lighttransport/lightusd-assets', 'usd-wg/assets'].includes(parts.slice(0, 2).join('/'))) return req.continue();
        const base = parts[0] === 'usd-wg' ? path.join(repoRoot, 'usd-wg/assets') : repoRoot;
        const file = path.resolve(base, decodeURIComponent(parts.slice(3).join('/')));
        if (!file.startsWith(base + path.sep) || !fs.existsSync(file)) return req.respond({status:404, headers:{'access-control-allow-origin':'*'}, body:'missing'});
        return req.respond({status:200, headers:{'access-control-allow-origin':'*', 'content-type':'application/octet-stream'}, body:fs.readFileSync(file)});
      }
      if (u.hostname !== 'api.github.com') return req.continue();
      if (req.method() === 'OPTIONS') return req.respond({status:204, headers:{'access-control-allow-origin':'*', 'access-control-allow-methods':'GET, OPTIONS', 'access-control-allow-headers':'*'}});
      const m = /^\/repos\/(lighttransport\/lightusd-assets|usd-wg\/assets)\/contents\/(.+)$/.exec(u.pathname);
      if (!m) return req.abort();
      const base = m[1].startsWith('usd-wg') ? path.join(repoRoot, 'usd-wg/assets') : repoRoot;
      const file = path.resolve(base, decodeURIComponent(m[2]));
      if (!file.startsWith(base + path.sep) || !fs.existsSync(file)) return req.respond({status:404, headers:{'access-control-allow-origin':'*'}, body:'missing'});
      req.respond({status:200, headers:{'access-control-allow-origin':'*', 'content-type':'application/octet-stream'}, body:fs.readFileSync(file)});
    });
  }
  await page.goto(url, {waitUntil:'networkidle2'});
  await page.waitForSelector('.asset-card');
  const budgetCheck = await page.evaluate(async () => {
    const {HttpAssetResolver, AssetBudget} = await import('/src/online-usd-viewer.js');
    const originalFetch = window.fetch;
    let reads = 0, cancelled = false;
    window.fetch = async () => ({ok:true, status:200, headers:new Headers({'content-length':'2'}),
      body:{getReader:() => ({
        read:async () => { reads++; return {done:false, value:new Uint8Array(4)}; },
        cancel:async () => { cancelled = true; }
      })}});
    const budget = new AssetBudget(5), progress = [];
    try {
      const resolver = new HttpAssetResolver('https://example.test/', budget, () => {}, p => progress.push(p.loaded));
      await resolver.resolveAsync('scene.usda');
      return {error:'unexpected success', reads, cancelled, used:budget.used, progress};
    } catch (error) {
      return {error:error.message, reads, cancelled, used:budget.used, progress};
    } finally { window.fetch = originalFetch; }
  });
  assert.match(budgetCheck.error, /Asset budget exceeded/);
  assert.equal(budgetCheck.reads, 2);
  assert.equal(budgetCheck.cancelled, true);
  assert.equal(budgetCheck.used, 4);
  assert.deepEqual(budgetCheck.progress, [0, 4]);
  assert.match(await page.$eval('#count', e => e.textContent), /\d+ stages/);
  await page.type('#search', 'full_assets/OpenChessSet/assets/Bishop/Bishop_look.usd');
  assert.equal(await page.$$eval('.asset-card', e => e.length), 0, 'material-only layer must be hidden');
  await page.$eval('#search', e => { e.value = ''; e.dispatchEvent(new Event('input', {bubbles:true})); });
  await page.type('#search', 'test_assets/_common/axis.usda');
  assert.equal(await page.$$eval('.asset-card', e => e.length), 1);
  await page.click('.asset-card');
  await page.waitForFunction(() => /^(Loaded|Failed)/.test(document.querySelector('#status').textContent), {timeout:90000});
  const status = await page.$eval('#status', e => e.textContent);
  assert.match(status, /^Loaded/, status);
  assert.doesNotMatch(await page.$eval('#details', e => e.textContent), /^0 meshes/);
  assert.ok(await page.$('canvas'));
  assert.equal(await page.$eval('#exposure-value', e => e.textContent), '+0.7 EV');
  const brightnessAt = async value => {
    await page.$eval('#exposure', (e, v) => { e.value = v; e.dispatchEvent(new Event('input', {bubbles:true})); }, value);
    await page.evaluate(() => new Promise(resolve => requestAnimationFrame(() => requestAnimationFrame(resolve))));
    const pixels = PNG.sync.read(await (await page.$('#viewport')).screenshot({type:'png'})).data;
    let sum = 0; for (let i = 0; i < pixels.length; i += 4) sum += pixels[i] + pixels[i + 1] + pixels[i + 2];
    return sum;
  };
  assert.ok(await brightnessAt('2') > await brightnessAt('-2'), 'exposure should brighten the rendered scene');
  await page.click('#exposure-reset');
  assert.equal(await page.$eval('#exposure-value', e => e.textContent), '+0.7 EV');
  await page.$eval('#search', e => { e.value = ''; e.dispatchEvent(new Event('input', {bubbles:true})); });
  await page.type('#search', 'test_assets/foundation/stage_composition/payload/payload_child_folder.usda');
  await page.click('.asset-card');
  await page.waitForFunction(() => /^(Loaded payload_child_folder|Failed)/.test(document.querySelector('#status').textContent), {timeout:90000});
  assert.match(await page.$eval('#status', e => e.textContent), /^Loaded payload_child_folder/);
  assert.doesNotMatch(await page.$eval('#details', e => e.textContent), /^0 meshes/);
  await page.$eval('#search', e => { e.value = ''; e.dispatchEvent(new Event('input', {bubbles:true})); });
  await page.type('#search', 'mtlx/mtlx-geomsubset.usda');
  await page.click('.asset-card');
  await page.waitForFunction(() => /^(Loaded mtlx-geomsubset|Failed)/.test(document.querySelector('#status').textContent), {timeout:90000});
  assert.match(await page.$eval('#status', e => e.textContent), /^Loaded mtlx-geomsubset/);
  if (process.env.LIGHTUSD_ASSETS_EXTRA_STAGE) {
    await page.$eval('#search', e => { e.value = ''; e.dispatchEvent(new Event('input', {bubbles:true})); });
    await page.type('#search', process.env.LIGHTUSD_ASSETS_EXTRA_STAGE);
    assert.equal(await page.$$eval('.asset-card', e => e.length), 1);
    await page.click('.asset-card');
    await page.waitForFunction(() => /^(Loaded|Failed)/.test(document.querySelector('#status').textContent), {timeout:120000});
    assert.match(await page.$eval('#status', e => e.textContent), /^Loaded/);
    assert.doesNotMatch(await page.$eval('#details', e => e.textContent), /^0 meshes/);
  }
  if (process.env.LIGHTUSD_ASSETS_EXTENDED === '1') {
    // A large textured scene followed by a skeletal scene exercises separate
    // WASM heaps and repeated disposal/replacement in the same viewer.
    for (const stage of ['full_assets/UsdCookie/UsdCookie.usdz',
      'test_assets/USDZ/CesiumMan/CesiumMan.usdz',
      'full_assets/Teapot/Teapot.usd', 'full_assets/UsdCookie/UsdCookie.usdz']) {
      await page.$eval('#search', e => { e.value = ''; e.dispatchEvent(new Event('input', {bubbles:true})); });
      await page.type('#search', stage);
      assert.equal(await page.$$eval('.asset-card', e => e.length), 1);
      await page.click('.asset-card');
      await page.waitForFunction(() => /^(Loaded|Failed)/.test(document.querySelector('#status').textContent), {timeout:180000});
      const message = await page.$eval('#status', e => e.textContent);
      assert.match(message, /^Loaded/, message);
      assert.doesNotMatch(await page.$eval('#details', e => e.textContent), /^0 meshes/);
    }
  }
  await page.$eval('#search', e => { e.value = ''; e.dispatchEvent(new Event('input', {bubbles:true})); });
  await page.type('#search', 'test_assets/_common/animated_cube_translation.usda');
  await page.click('.asset-card');
  await page.waitForFunction(() => /^(Loaded animated_cube_translation|Failed)/.test(document.querySelector('#status').textContent), {timeout:90000});
  assert.match(await page.$eval('#status', e => e.textContent), /^Loaded animated_cube_translation/);
  assert.equal(await page.$eval('#timeline', e => e.hidden), false);
  await page.click('#play');
  await page.$eval('#scrub', e => { e.value = '0.75'; e.dispatchEvent(new Event('input', {bubbles:true})); });
  assert.match(await page.$eval('#time-label', e => e.textContent), /75\.0 \/ 100\.0/);
  assert.match(await page.$eval('#details', e => e.textContent), /Download.*Compose.*Convert.*Build.*Interactive/);
  await page.screenshot({path:'/tmp/lightusd-assets-browser.png'});
  console.log('PASS asset browser scene loading and switching');
} finally { await browser.close(); }
