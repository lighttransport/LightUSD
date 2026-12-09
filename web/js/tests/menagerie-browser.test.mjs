import assert from 'node:assert/strict';
import { mkdtemp, readFile, readdir, rm } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { resolve, sep } from 'node:path';
import { fileURLToPath } from 'node:url';
import puppeteer from 'puppeteer';
import { createServer } from 'vite';

const demo = fileURLToPath(new URL('../../demo/', import.meta.url));
const fixtures = process.env.MENAGERIE_MOCK_ROOT;
const productionURL = process.env.MENAGERIE_TEST_URL;
const server = productionURL ? null : await createServer({
  root: demo, configFile: resolve(demo, 'vite.config.js'),
  server: { host: '127.0.0.1', port: 0, hmr: false },
});
await server?.listen();
const base = productionURL || `http://127.0.0.1:${server.httpServer.address().port}/`;
const downloads = await mkdtemp(resolve(tmpdir(), 'menagerie-downloads-'));
let browser;
try {
  browser = await puppeteer.launch({ executablePath: process.env.CHROME_PATH, headless: true,
    args: ['--no-sandbox', '--enable-unsafe-swiftshader'] });
  const page = await browser.newPage();
  const cdp = await page.createCDPSession();
  await cdp.send('Page.setDownloadBehavior', { behavior: 'allow', downloadPath: downloads });
  const errors = [];
  page.on('pageerror', error => errors.push(error.message));
  if (fixtures) {
    await page.setRequestInterception(true);
    page.on('request', async request => {
      const url = new URL(request.url());
      const prefix = '/google-deepmind/mujoco_menagerie/';
      if (url.hostname !== 'raw.githubusercontent.com' || !url.pathname.startsWith(prefix))
        return request.continue();
      const path = resolve(fixtures, decodeURIComponent(url.pathname.slice(prefix.length).split('/').slice(1).join('/')));
      const headers = { 'access-control-allow-origin': '*' };
      try {
        assert.ok(path.startsWith(resolve(fixtures) + sep));
        await request.respond({ status: 200, headers, body: await readFile(path) });
      } catch {
        await request.respond({ status: 404, headers });
      }
    });
  }
  await page.goto(new URL('physics-menagerie.html', base).href);
  const status = () => page.$eval('#status', element => element.textContent);
  const until = async (pattern) => {
    await page.waitForFunction(source => new RegExp(source).test(document.querySelector('#status')?.textContent),
      { timeout: 120000 }, pattern + '|^Menagerie load failed|^Conversion failed')
      .catch(async error => { throw new Error(await status(), { cause: error }); });
    assert.match(await status(), new RegExp(pattern));
    console.log(await status());
  };
  await until('^Simulating panda.xml');
  await page.waitForFunction(() => parseFloat(document.querySelector('#simulation-time').textContent) > 0);
  await page.click('#menagerie-play');
  await page.click('#menagerie-reset');
  await page.select('#menagerie-mode', 'ik');
  assert.ok(await page.evaluate(() => {
    const c = window.__menagerieControls;
    const before = c.qpos();
    c.moveBy([0.04, 0, 0]);
    return c.qpos().some((v, i) => Math.abs(v - before[i]) > 1e-5);
  }));
  await page.select('#menagerie-mode', 'base');
  assert.ok(await page.evaluate(() => {
    const c = window.__menagerieControls;
    const before = c.base();
    c.moveBy([0.1, 0, 0]);
    return Math.abs(c.base()[0] - before[0] - 0.1) < 1e-5;
  }));
  await page.click('#conversion-mode');
  await page.waitForFunction(() => !document.querySelector('#convertToUSD').disabled);
  await page.click('#convertToUSD');
  await until('^Converted MJCF to');
  assert.ok(await page.evaluate(() => window.__viewerStats().usdVisibleMeshes > 0));
  const downloaded = async extension => {
    for (let attempt = 0; attempt < 120; attempt++) {
      const file = (await readdir(downloads)).find(name => name.endsWith(extension));
      if (file) return resolve(downloads, file);
      await new Promise(resolve => setTimeout(resolve, 250));
    }
    throw new Error(`No ${extension} download`);
  };
  await page.click('#exportUSDC');
  const usdc = await downloaded('.usdc');
  assert.equal((await readFile(usdc)).subarray(0, 8).toString(), 'PXR-USDC');
  await (await page.$('#usdInput')).uploadFile(usdc);
  await page.waitForFunction(() => !document.querySelector('#convertToSource').disabled);
  await page.click('#convertToSource');
  await until('^Converted USD to');
  await page.click('#exportSource');
  assert.match(await readFile(await downloaded('.xml'), 'utf8'), /<mujoco[\s>]/);
  await page.click('#physics-mode');
  await until('^Paused panda.xml');
  await page.evaluate(() => {
    const search = document.querySelector('#model-search');
    for (const name of ['unitree go1', 'franka emika panda', 'unitree go1']) {
      search.value = name;
      search.dispatchEvent(new Event('input'));
      document.querySelector('#model-list button').click();
    }
  });
  await until('^Simulating go1.xml');
  assert.equal(await page.$eval('#menagerie-mode option[value="ik"]', option => option.disabled), true);
  assert.ok(await page.evaluate(() => window.__viewerStats().sourceVisibleMeshes > 0));
  const initialRoot = await page.evaluate(() => window.__menagerieControls.base());
  assert.equal(initialRoot.length, 3);
  await page.waitForFunction(before => Math.abs(window.__menagerieControls.base()[2] - before) > 0.005,
    { timeout: 15000 }, initialRoot[2]);
  assert.deepEqual(errors, []);
  console.log('PASS Menagerie physics and conversion');
} finally {
  await browser?.close();
  await server?.close();
  await rm(downloads, { recursive: true, force: true });
}
