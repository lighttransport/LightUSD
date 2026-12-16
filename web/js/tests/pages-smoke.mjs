// Smoke-test the staged Pages artifact at a non-root URL. GitHub responses are
// served from pinned local checkouts so the test is deterministic and offline.
import puppeteer from 'puppeteer';
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';

const base = process.env.PAGES_TEST_URL || 'http://127.0.0.1:4387/project/';
const assets = process.env.LIGHTUSD_ASSETS_MOCK_ROOT;
const menagerie = process.env.MENAGERIE_MOCK_ROOT;
if (!assets || !menagerie) throw new Error('Set LIGHTUSD_ASSETS_MOCK_ROOT and MENAGERIE_MOCK_ROOT to the pinned checkouts');
const browser = await puppeteer.launch({headless:true, args:['--no-sandbox','--enable-unsafe-swiftshader']});
try {
  const page = await browser.newPage();
  const errors = [];
  let rejectMenagerie = false, rejectAssetApi = false;
  page.on('pageerror', error => errors.push(error.message));
  await page.setRequestInterception(true);
  page.on('request', req => {
    const url = new URL(req.url());
    const cors = {'access-control-allow-origin':'*', 'access-control-allow-methods':'GET, OPTIONS', 'access-control-allow-headers':'*'};
    if (req.method() === 'OPTIONS') return req.respond({status:204, headers:cors});
    if (url.hostname === 'api.github.com') {
      const match = /^\/repos\/(lighttransport\/lightusd-assets|usd-wg\/assets|google-deepmind\/mujoco_menagerie)\/contents\/(.+)$/.exec(url.pathname);
      if (!match) return req.abort();
      if (rejectAssetApi && match[1] !== 'google-deepmind/mujoco_menagerie') return req.respond({status:403, headers:cors, body:'rate limit'});
      const rel = decodeURIComponent(match[2]);
      const root = match[1] === 'google-deepmind/mujoco_menagerie' ? menagerie : match[1] === 'usd-wg/assets' ? path.join(assets, 'usd-wg/assets') : assets;
      const file = path.resolve(root, rel);
      if (!file.startsWith(path.resolve(root) + path.sep) || !fs.existsSync(file)) return req.respond({status:404, headers:cors, body:'missing'});
      if (fs.statSync(file).isDirectory()) {
        const entries = fs.readdirSync(file).map(name => ({name, path:`${rel}/${name}`, type:fs.statSync(path.join(file,name)).isFile() ? 'file' : 'dir', download_url:`https://raw.githubusercontent.com/google-deepmind/mujoco_menagerie/71f066ad0be9cd271f7ed58c030243ef157af9f4/${rel}/${name}`}));
        return req.respond({status:200, headers:{...cors,'content-type':'application/json'}, body:JSON.stringify(entries)});
      }
      return req.respond({status:200, headers:cors, body:fs.readFileSync(file)});
    }
    if (url.hostname === 'raw.githubusercontent.com' && /^\/(lighttransport\/lightusd-assets|usd-wg\/assets)\//.test(url.pathname)) {
      const parts = url.pathname.split('/').filter(Boolean);
      const root = parts[0] === 'usd-wg' ? path.join(assets, 'usd-wg/assets') : assets;
      const file = path.resolve(root, decodeURIComponent(parts.slice(3).join('/')));
      if (!file.startsWith(path.resolve(root) + path.sep) || !fs.existsSync(file)) return req.respond({status:404, headers:cors, body:'missing'});
      return req.respond({status:200, headers:cors, body:fs.readFileSync(file)});
    }
    if (url.hostname === 'raw.githubusercontent.com' && url.pathname.startsWith('/google-deepmind/mujoco_menagerie/')) {
      if (rejectMenagerie) return req.respond({status:403, headers:cors, body:'blocked model download'});
      const rel = url.pathname.split('/').slice(4).join('/');
      const file = path.resolve(menagerie, decodeURIComponent(rel));
      if (!file.startsWith(path.resolve(menagerie) + path.sep) || !fs.existsSync(file)) return req.respond({status:404, headers:cors, body:'missing'});
      return req.respond({status:200, headers:cors, body:fs.readFileSync(file)});
    }
    return req.continue();
  });
  await page.goto(base, {waitUntil:'networkidle2'});
  assert.equal(await page.$eval('a.button', e => e.getAttribute('href')), './demos/');
  await page.goto(`${base}demos/`, {waitUntil:'networkidle2'});
  assert.equal(await page.$$eval('.demo-card', cards => cards.length), 7);
  assert.deepEqual(await page.$$eval('.demo-card a.demo-link', links => links.map(link => link.getAttribute('href'))), ['./usd-viewer.html', './webgpu-viewer.html', './usd-assets.html', './physics-menagerie.html', './simready-physics.html', './openchess.html', './validation.html']);
  assert.match(await page.$$eval('.demo-card', cards => cards.find(card => card.querySelector('a[href="./openchess.html"]')).textContent), /26 MB/);
  for (const href of ['usd-viewer.html', 'usd-assets.html', 'openchess.html', 'validation.html', 'physics-menagerie.html']) {
    assert.ok(await page.$(`a[href$="${href}"]`), href);
  }
  await page.goto(`${base}demos/usd-viewer.html`, {waitUntil:'domcontentloaded'});
  await page.waitForSelector('#file-input');
  await (await page.$('#file-input')).uploadFile(path.resolve('tests/usda/alpha-billboard-sidedness.usda'));
  await page.waitForFunction(() => /^(Loaded|Failed)/.test(document.querySelector('#status')?.textContent || ''), {timeout:30000}).catch(async error => { throw new Error(`${error.message}; status: ${await page.$eval('#status', e => e.textContent)}; errors: ${errors.join('; ')}`); });
  assert.match(await page.$eval('#status', e => e.textContent), /^Loaded/);
  await page.goto(`${base}demos/validation.html`, {waitUntil:'domcontentloaded'});
  await page.waitForFunction(() => document.querySelector('#status')?.textContent === 'Ready', {timeout:90000});
  await page.click('#loadSample');
  await page.click('#validate');
  await page.waitForFunction(() => !['Idle', 'Not checked'].includes(document.querySelector('#summaryStatus')?.textContent), {timeout:90000});
  assert.match(await page.$eval('#summaryStatus', e => e.textContent), /^Passed/);
  await page.goto(`${base}demos/usd-assets.html`, {waitUntil:'domcontentloaded'});
  await page.waitForSelector('.asset-card');
  await page.type('#search', 'test_assets/_common/axis.usda');
  await page.click('.asset-card');
  await page.waitForFunction(() => /^(Loaded|Failed)/.test(document.querySelector('#status')?.textContent || ''), {timeout:90000});
  assert.match(await page.$eval('#status', e => e.textContent), /^Loaded/);
  rejectAssetApi = true; // Exercise raw fallback when the Contents API is rate limited.
  await page.goto(`${base}demos/openchess.html`, {waitUntil:'domcontentloaded'});
  await page.waitForFunction(() => /^(Loaded|Failed)/.test(document.querySelector('#status')?.textContent || ''), {timeout:180000});
  assert.match(await page.$eval('#status', e => e.textContent), /^Loaded/);
  assert.doesNotMatch(await page.$eval('#details', e => e.textContent), /^0 meshes/);
  await page.waitForFunction(() => document.querySelector('#progress')?.hidden, {timeout:90000});
  assert.doesNotMatch(await page.$eval('#status', e => e.textContent), /Missing assets|texture\(s\) failed/i);
  assert.ok(Number(await page.$eval('#demo-root', e => e.dataset.pieceMaterials)) > 0, 'OpenChess pieces must receive materials');
  assert.ok(Number(await page.$eval('#demo-root', e => e.dataset.texturedPieceMaterials)) > 0, 'OpenChess pieces must receive textures');
  await page.goto(`${base}demos/physics-menagerie.html`, {waitUntil:'domcontentloaded'});
  await page.waitForFunction(() => /^(Simulating|Menagerie load failed)/.test(document.querySelector('#status')?.textContent || ''), {timeout:240000});
  const status = await page.$eval('#status', e => e.textContent);
  assert.match(status, /^Simulating/, status);
  assert.equal(await page.$eval('#menagerie-play', e => e.disabled), false);
  await page.waitForFunction(() => parseFloat(document.querySelector('#simulation-time').textContent) > 0, {timeout:30000});
  await page.click('#menagerie-play');
  assert.equal(await page.$eval('#menagerie-play', e => e.textContent), 'Play simulation');
  await page.click('#menagerie-reset');
  await page.select('#menagerie-mode', 'ik');
  assert.equal(await page.$eval('#menagerie-mode', e => e.value), 'ik');
  assert.ok(await page.evaluate(() => { const c = window.__menagerieControls, before = c.qpos(); c.moveBy([0.04, 0, 0]); const distance = Math.hypot(...c.target().map((v, i) => v - c.hand()[i])); return distance < 0.04 && c.qpos().some((v, i) => Math.abs(v - before[i]) > 1e-5); }), 'IK should move the hand towards its target and update MuJoCo coordinates');
  await page.select('#menagerie-mode', 'base');
  assert.equal(await page.$eval('#menagerie-mode', e => e.value), 'base');
  assert.ok(await page.evaluate(() => { const before = window.__menagerieControls.base(); window.__menagerieControls.moveBy([0.1, 0, 0]); return Math.abs(window.__menagerieControls.base()[0] - before[0] - 0.1) < 1e-5; }), 'base gizmo should update the MuJoCo body position');
  await page.select('#menagerie-mode', 'off');
  await page.click('#conversion-mode');
  await page.waitForFunction(() => !document.querySelector('#convertToUSD').disabled);
  await page.click('#convertToUSD');
  await page.waitForFunction(() => document.querySelector('#status').textContent.startsWith('Converted MJCF'));
  rejectMenagerie = true;
  await page.$eval('#model-list button[aria-current="true"]', e => e.click());
  await page.waitForFunction(() => document.querySelector('#status')?.textContent.startsWith('Menagerie load failed:'), {timeout:30000});
  assert.match(await page.$eval('#status', e => e.textContent), /HTTP 403 downloading/);
  // A failed network request is intentionally reported to the console, not as
  // an uncaught page exception.
  assert.deepEqual(errors, []);
  console.log('Pages project-subpath smoke passed:', status);
} finally { await browser.close(); }
