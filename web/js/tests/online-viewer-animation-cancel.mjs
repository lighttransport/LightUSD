// Requires the local Vite server and lightusd-assets checkout.
import assert from 'node:assert/strict';
import puppeteer from 'puppeteer';
const base = process.env.VIEWER_TEST_URL || 'http://127.0.0.1:4175/';
const asset = 'full_assets/CarbonFrameBike/CarbonFrameBike.usdz';
const browser = await puppeteer.launch({headless:true, protocolTimeout:300000, args:['--no-sandbox','--enable-unsafe-swiftshader']});
try {
  for (const worker of [false, true]) {
    const page = await browser.newPage();
    try {
      await page.goto(new URL('usd-viewer.html', base).href, {waitUntil:'networkidle2'});
      await page.$eval('#worker-load', (element, enabled) => { element.checked = enabled; }, worker);
      await page.evaluate(url => { window.pendingLoad = window.__usdViewer.loadURL(url); }, new URL(`__lightusd_assets/usd-wg/${asset}`, base).href);
      await page.waitForFunction(() => /Preparing animation/.test(document.querySelector('#fetch-progress-label').textContent), {timeout:180000});
      await page.click('#clear-btn'); await page.evaluate(() => window.pendingLoad);
      const state = await page.evaluate(() => ({status:document.querySelector('#status').textContent,
        meshes:window.__usdViewer.world.children.length, visible:window.__usdViewer.world.visible,
        mixer:!!window.__usdViewer.state.mixer, preparing:!!window.__usdViewer.state.preparingAnimation}));
      assert.match(state.status, /^Scene cleared/);
      assert.deepEqual({meshes:state.meshes, visible:state.visible, mixer:state.mixer, preparing:state.preparing},
        {meshes:0, visible:true, mixer:false, preparing:false});
      console.log(`PASS cancellation during animation preparation (${worker ? 'worker' : 'main'})`);
    } finally { await page.close(); }
  }
} finally { await browser.close(); }
