// SPDX-License-Identifier: Apache-2.0
// Run against a local Vite server backed by the pinned asset checkout.
// Compare the same frozen bike pose with optimization on and off, after
// deferred textures finish. The screenshots contain the viewport only.
import assert from 'node:assert/strict';
import puppeteer from 'puppeteer';
import {PNG} from 'pngjs';
import pixelmatch from 'pixelmatch';
const url = process.argv[2] || 'http://127.0.0.1:5173/usd-assets.html';
const browser = await puppeteer.launch({headless:true,args:['--no-sandbox','--enable-unsafe-swiftshader']});
async function capture(disable) {
  const page = await browser.newPage(); await page.setViewport({width:1280,height:800,deviceScaleFactor:1});
  const noisyMessages = [];
  page.on('console', message => {
    const text = message.text();
    if (/no USD skinning data, keeping as regular mesh|Animation \d+ .*targets skeleton\(s\)/.test(text)) noisyMessages.push(text);
  });
  if (disable) {
    await page.setRequestInterception(true);
    page.on('request', async req => {
      if (!new URL(req.url()).pathname.endsWith('/src/entries/usd-assets.js')) return req.continue();
      try {
        const response = await fetch(req.url()); let body = await response.text();
        const original = 'materialDedup: false, cacheMaterials: true, dedupGeometry: false, batchNodes: true, scopeMeshCopies: true';
        if (!body.includes(original)) throw new Error('Could not find optimization options in Vite module');
        body = body.replace(original, 'materialDedup: false, cacheMaterials: false, dedupGeometry: false, batchNodes: false, scopeMeshCopies: false');
        await req.respond({status:200,contentType:'application/javascript',body});
      } catch (error) { console.error(error); await req.abort(); }
    });
  }
  try {
    await page.goto(url,{waitUntil:'networkidle2'});
    await page.type('#search','full_assets/CarbonFrameBike/CarbonFrameBike.usdz');
    await page.click('.asset-card');
    await page.waitForFunction(() => /^(Loaded|Failed)/.test(document.querySelector('#status').textContent),{timeout:180000});
    assert.match(await page.$eval('#status',e=>e.textContent),/^Loaded/);
    await page.waitForFunction(() => document.querySelector('#progress').hidden,{timeout:180000});
    assert.doesNotMatch(await page.$eval('#status',e=>e.textContent),/texture.*failed/i);
    assert.deepEqual(noisyMessages, [], 'per-mesh and per-animation diagnostics should be quiet');
    await page.click('#play');
    await page.$eval('#scrub',e=>{e.value='0';e.dispatchEvent(new Event('input',{bubbles:true}));});
    await new Promise(resolve => setTimeout(resolve,250));
    const details = await page.$eval('#details',e=>e.textContent);
    const bytes = await (await page.$('#viewport')).screenshot({type:'png'});
    return {image:PNG.sync.read(bytes), details};
  } finally { await page.close(); }
}
try {
  const baseline = await capture(true); const optimized = await capture(false);
  assert.equal(optimized.image.width,baseline.image.width); assert.equal(optimized.image.height,baseline.image.height);
  const pixels = pixelmatch(baseline.image.data,optimized.image.data,null,baseline.image.width,baseline.image.height,{threshold:0.1});
  const fraction = pixels / (baseline.image.width * baseline.image.height);
  assert.ok(fraction < 0.001, `visual difference ${pixels} pixels (${(fraction*100).toFixed(3)}%)`);
  console.log(`PASS frozen bike visual parity: ${pixels} pixels differ`);
  console.log('baseline:',baseline.details); console.log('optimized:',optimized.details);
} finally {await browser.close();}
