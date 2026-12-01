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
      await page.goto(new URL(worker ? 'usd-viewer.html' : 'usd-viewer.html?main-thread', base).href, {waitUntil:'networkidle2'});
      await page.evaluate(url => window.__usdViewer.loadURL(url), new URL(`__lightusd_assets/usd-wg/${asset}`, base).href);
      await page.waitForFunction(() => !!window.__usdViewer.lastFrame && getComputedStyle(document.querySelector('#fetch-progress')).display === 'none', {timeout:180000});
      await page.click('#fit-motion-btn');
      await page.waitForFunction(() => document.querySelector('#fit-motion-btn').disabled);
      await page.click('#clear-btn');
      await page.waitForFunction(() => document.querySelector('#status').textContent.startsWith('Scene cleared'));
      const state = await page.evaluate(() => ({
        meshes:document.querySelector('#stat-meshes').textContent,
        timelineHidden:document.querySelector('#timeline').hidden,
        progressHidden:getComputedStyle(document.querySelector('#fetch-progress')).display === 'none',
      }));
      assert.deepEqual(state, {meshes:'—', timelineHidden:true, progressHidden:true});
      console.log(`PASS cancellation during animation preparation (${worker ? 'worker' : 'main'})`);
    } finally { await page.close(); }
  }
} finally { await browser.close(); }
