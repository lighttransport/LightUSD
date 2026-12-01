// SPDX-License-Identifier: Apache-2.0
// Run against a served production demo build; see docs/online-viewer.md.
import assert from 'node:assert/strict';
import { existsSync, mkdtempSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import puppeteer from 'puppeteer';

const url = process.env.LIGHTUSD_VIEWER_URL;
if (!url) throw new Error('Set LIGHTUSD_VIEWER_URL to the served usd-viewer.html URL.');
const browser = await puppeteer.launch({
  headless:true,
  executablePath:process.env.PUPPETEER_EXECUTABLE_PATH,
  args:['--no-sandbox', '--disable-dev-shm-usage', '--enable-unsafe-swiftshader',
    '--use-gl=angle', '--use-angle=swiftshader'],
});
const downloads = mkdtempSync(join(tmpdir(), 'lightusd-offscreen-test-'));
try {
  const page = await browser.newPage();
  const errors = [];
  page.on('pageerror', error => errors.push(error.message));
  await page.evaluateOnNewDocument(() => {
    const NativeWorker = window.Worker;
    window.Worker = class extends NativeWorker {
      constructor(...args) {
        super(...args);
        if (String(args[0]).includes('viewer-render-worker')) window.testRenderWorker = this;
      }
    };
  });
  const session = await page.createCDPSession();
  await session.send('Page.setDownloadBehavior', {behavior:'allow', downloadPath:downloads});
  const wait = (fn, ...args) => page.waitForFunction(fn, {timeout:45000}, ...args);
  const mode = text => wait(text => document.querySelector('#rendering-mode')?.textContent.startsWith(text), text);
  const scene = `#usda 1.0
(
    defaultPrim = "World"
    startTimeCode = 0
    endTimeCode = 48
    timeCodesPerSecond = 24
)
def Xform "World" {
    def Cube "Box" {
        double3 xformOp:translate.timeSamples = { 0: (0, 0, 0), 48: (1, 0, 0) }
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }
}`;
  async function load(name) {
    await page.evaluate((scene, name) => {
      void window.__usdViewer.loadFile(new File([scene], name));
    }, scene, name);
    await wait(name => document.querySelector('#stat-source').textContent === name &&
      window.__usdViewer.lastFrame?.triangles > 12 &&
      getComputedStyle(document.querySelector('#fetch-progress')).display === 'none', name);
  }
  async function awaitDownload(name) {
    for (let i = 0; i < 100; i++) {
      if (existsSync(join(downloads, name))) return;
      await new Promise(resolve => setTimeout(resolve, 100));
    }
    throw new Error(`Download did not finish: ${name}`);
  }

  await page.goto(url);
  await mode('Offscreen rendering');
  const transferred = await page.$eval('#viewport canvas', canvas => {
    try { canvas.getContext('webgl2'); return false; }
    catch (error) { return error.name === 'InvalidStateError'; }
  });
  assert.equal(transferred, true);
  await load('first.usda');
  await wait(() => !document.querySelector('#timeline').hidden);
  assert.equal(await page.$eval('#play-all-clips', node => node.checked), true);
  await page.click('#play-btn');
  await wait(() => document.querySelector('#play-btn').textContent.startsWith('Play'));
  await page.click('#fit-motion-btn');
  await wait(() => document.querySelector('#status').textContent === 'Framed the sampled animation range.');
  assert.equal(await page.$eval('#timeline', node => node.inert), false);

  await page.click('#scene-panel summary');
  await page.click('[data-prim-path="/World/Box"]');
  await wait(() => document.querySelector('#prim-details').textContent.startsWith('/World/Box'));
  await page.click('#toggle-prim');
  await wait(() => document.querySelector('#toggle-prim').textContent === 'Show selected');
  await page.click('#toggle-prim');
  const canvas = await page.$('#viewport canvas');
  const box = await canvas.boundingBox();
  await page.mouse.move(box.x + box.width / 2, box.y + box.height / 3);
  await page.mouse.down();
  await page.mouse.move(box.x + box.width / 2 + 40, box.y + box.height / 3, {steps:4});
  await page.mouse.up();
  await page.mouse.wheel({deltaY:100});
  await page.setViewport({width:1000,height:800});
  await page.click('#save-view');
  await page.click('#save-image');
  await awaitDownload('lightusd-view.json');
  await awaitDownload('lightusd-view.png');

  await page.evaluate(scene => {
    void window.__usdViewer.loadFile(new File([scene], 'superseded.usda'));
    document.querySelector('#clear-btn').click();
  }, scene);
  await wait(() => document.querySelector('#stat-source').textContent === '—');
  await load('replacement.usda');
  await page.evaluate(() => window.testRenderWorker.dispatchEvent(new ErrorEvent('error', {message:'Test worker failure'})));
  await mode('Offscreen rendering');
  await page.click('#reload-btn');
  await wait(() => window.__usdViewer.lastFrame?.triangles > 12);
  assert.deepEqual(errors, []);

  const fallback = new URL(url);
  fallback.searchParams.set('main-thread', '');
  await page.goto(fallback.href);
  await mode('Main thread rendering');
  await load('fallback.usda');
  assert.deepEqual(errors, []);
  console.log('Online viewer offscreen rendering, controls, export, replacement, recovery and fallback: ok');
} finally {
  await browser.close();
  rmSync(downloads, {recursive:true, force:true});
}
