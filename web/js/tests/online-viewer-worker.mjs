// Requires Vite and a local lightusd-assets checkout.
import assert from 'node:assert/strict';
import puppeteer from 'puppeteer';
import {PNG} from 'pngjs';
import pixelmatch from 'pixelmatch';
const base = process.env.VIEWER_TEST_URL || 'http://127.0.0.1:4175/';
const assetBase = process.env.VIEWER_ASSET_BASE || base;
const asset = process.env.VIEWER_WORKER_ASSET || 'test_assets/USDZ/CesiumMan/CesiumMan.usdz';
const browser = await puppeteer.launch({headless:true, protocolTimeout:300000, args:['--no-sandbox','--enable-unsafe-swiftshader']});
async function capture(worker) {
  const page = await browser.newPage();
  const errors = []; page.on('pageerror', error => errors.push(error.message));
  try {
    await page.setViewport({width:1280,height:800});
    await page.goto(new URL(worker ? 'usd-viewer.html' : 'usd-viewer.html?main-thread', base).href, {waitUntil:'networkidle2'});
    await page.evaluate(url => window.__usdViewer.loadURL(url), new URL(`__lightusd_assets/usd-wg/${asset}`, assetBase).href);
    assert.match(await page.$eval('#status', e => e.textContent), /^Loaded/);
    await page.waitForFunction(() => window.__usdViewer.lastFrame?.calls > 1);
    const stats = await page.evaluate(() => Object.fromEntries(
      ['meshes', 'materials', 'textures', 'anims'].map(key => [key, Number(document.querySelector('#stat-' + key).textContent)])
    ));
    if (stats.anims) {
      await page.click('#play-btn');
      await page.waitForFunction(() => document.querySelector('#play-btn').textContent.startsWith('Play'));
      await page.$eval('#scrub', e => { e.value='0.5'; e.dispatchEvent(new Event('input', {bubbles:true})); });
    }
    const pixels = await page.evaluate(() => new Promise((resolve, reject) => {
      const createObjectURL = URL.createObjectURL;
      const timeout = setTimeout(() => {
        URL.createObjectURL = createObjectURL;
        reject(new Error('PNG export timed out'));
      }, 15000);
      URL.createObjectURL = blob => {
        const url = createObjectURL(blob);
        if (blob.type === 'image/png') {
          URL.createObjectURL = createObjectURL;
          clearTimeout(timeout);
          blob.arrayBuffer().then(bytes => resolve(Array.from(new Uint8Array(bytes))), reject);
        }
        return url;
      };
      document.querySelector('#save-image').click();
    }));
    const image = PNG.sync.read(Buffer.from(pixels));
    assert.deepEqual(errors, []);
    return {stats,image};
  } finally { await page.close(); }
}
try {
  const main = await capture(false), worker = await capture(true);
  assert.deepEqual(worker.stats, main.stats);
  assert.deepEqual([worker.image.width, worker.image.height], [main.image.width, main.image.height]);
  const diff = pixelmatch(main.image.data, worker.image.data, null, main.image.width, main.image.height, {threshold:0.1});
  assert.ok(diff / (main.image.width * main.image.height) < 0.001, `${diff} pixels differ`);
  console.log(`PASS worker scene, animation and image parity: ${diff} pixels differ`);
  const page = await browser.newPage();
  try {
    await page.evaluateOnNewDocument(() => {
      const OriginalWorker = window.Worker;
      window.workerTerminations = 0;
      window.Worker = class extends OriginalWorker {
        terminate() { window.workerTerminations++; return super.terminate(); }
      };
    });
    await page.goto(new URL('usd-viewer.html', base).href, {waitUntil:'networkidle2'});
    await page.waitForFunction(() => document.querySelector('#rendering-mode').textContent.startsWith('Offscreen'));
    await page.evaluate(url => { window.pendingLoad = window.__usdViewer.loadURL(url); },
      new URL(`__lightusd_assets/usd-wg/${asset}`, assetBase).href);
    await page.waitForFunction(() => document.querySelector('#fetch-progress').style.display === 'block');
    await page.click('#clear-btn');
    await page.evaluate(() => window.pendingLoad);
    assert.ok(await page.evaluate(() => window.workerTerminations > 0), 'cancellation must terminate the worker');
    await page.waitForFunction(() => document.querySelector('#status').textContent.startsWith('Scene cleared'));
    await page.evaluate(url => window.__usdViewer.loadURL(url), new URL(`__lightusd_assets/usd-wg/${asset}`, assetBase).href);
    assert.match(await page.$eval('#status', e => e.textContent), /^Loaded/);
    console.log('PASS worker cancellation, cleanup and subsequent load');
  } finally { await page.close(); }
} finally { await browser.close(); }
