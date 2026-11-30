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
    await page.goto(new URL('usd-viewer.html', base).href, {waitUntil:'networkidle2'});
    await page.$eval('#worker-load', (element, enabled) => { element.checked = enabled; }, worker);
    await page.evaluate(url => window.__usdViewer.loadURL(url), new URL(`__lightusd_assets/usd-wg/${asset}`, assetBase).href);
    assert.match(await page.$eval('#status', e => e.textContent), /^Loaded/);
    const stats = await page.evaluate(() => {
      const v = window.__usdViewer; let meshes=0, skins=0;
      v.world.traverse(object => { if (object.isMesh) meshes++; if (object.isSkinnedMesh) skins++; });
      return {meshes, skins, clips:v.state.clips.length, nodes:v.state.record.layer.nodes.length};
    });
    if (stats.clips) { await page.click('#play-btn'); await page.$eval('#scrub', e => { e.value='0.5'; e.dispatchEvent(new Event('input', {bubbles:true})); }); }
    await new Promise(resolve => setTimeout(resolve, 500));
    const image = PNG.sync.read(await (await page.$('#viewport')).screenshot({type:'png'}));
    assert.deepEqual(errors, []);
    return {stats,image};
  } finally { await page.close(); }
}
try {
  const main = await capture(false), worker = await capture(true);
  assert.deepEqual(worker.stats, main.stats);
  const diff = pixelmatch(main.image.data, worker.image.data, null, main.image.width, main.image.height, {threshold:0.1});
  assert.ok(diff / (main.image.width * main.image.height) < 0.001, `${diff} pixels differ`);
  console.log(`PASS worker scene, animation and image parity: ${diff} pixels differ`);
  const page = await browser.newPage();
  try {
    await page.goto(new URL('usd-viewer.html', base).href, {waitUntil:'networkidle2'});
    await page.$eval('#worker-load', element => { element.checked = true; });
    await page.evaluate(url => {
      const OriginalWorker = window.Worker; window.workerTerminations = 0;
      window.Worker = class extends OriginalWorker {
        constructor(...args) { super(...args); window.workerStarted = true; }
        terminate() { window.workerTerminations++; return super.terminate(); }
      };
      window.pendingLoad = window.__usdViewer.loadURL(url);
    }, new URL(`__lightusd_assets/usd-wg/${asset}`, assetBase).href);
    await page.waitForFunction(() => window.workerStarted, {timeout:90000});
    await page.click('#clear-btn');
    await page.evaluate(() => window.pendingLoad);
    assert.ok(await page.evaluate(() => window.workerTerminations > 0), 'cancellation must terminate the worker');
    assert.match(await page.$eval('#status', e => e.textContent), /^Scene cleared/);
    await page.evaluate(url => window.__usdViewer.loadURL(url), new URL(`__lightusd_assets/usd-wg/${asset}`, assetBase).href);
    assert.match(await page.$eval('#status', e => e.textContent), /^Loaded/);
    console.log('PASS worker cancellation, cleanup and subsequent load');
  } finally { await page.close(); }
} finally { await browser.close(); }
