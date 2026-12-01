// Compare exact animation bounds with and without static-object reuse.
// Requires the local Vite server and LIGHTUSD_ASSETS_ROOT.
import assert from 'node:assert/strict';
import puppeteer from 'puppeteer';
const base = process.env.VIEWER_TEST_URL || 'http://127.0.0.1:4175/';
const asset = process.env.VIEWER_BOUNDS_ASSET || 'full_assets/CarbonFrameBike/CarbonFrameBike.usdz';
const browser = await puppeteer.launch({headless:true, protocolTimeout:300000, args:['--no-sandbox','--enable-unsafe-swiftshader']});
async function run(cached) {
  const page = await browser.newPage();
  await page.setRequestInterception(true);
  page.on('request', async request => {
    if (!new URL(request.url()).pathname.endsWith('/src/viewer-engine.js')) return request.continue();
    try {
      const response = await fetch(request.url()); let body = await response.text();
      const original = 'useCachedStaticBounds:canCacheMotionBounds';
      assert.ok(body.includes(original));
      body = body.replace(original, `useCachedStaticBounds:${cached ? 'canCacheMotionBounds' : 'false'}`);
      await request.respond({status:200, contentType:'application/javascript', body});
    } catch { await request.abort(); }
  });
  try {
    await page.goto(new URL('usd-viewer.html?main-thread', base).href, {waitUntil:'networkidle2'});
    await page.evaluate(url => window.__usdViewer.loadURL(url), new URL(`__lightusd_assets/usd-wg/${asset}`, base).href);
    assert.match(await page.$eval('#status', element => element.textContent), /^Loaded/);
    await page.waitForFunction(() => getComputedStyle(document.querySelector('#fetch-progress')).display === 'none');
    return await page.evaluate(async () => {
      const viewer = window.__usdViewer;
      if (viewer.state.animationBounds !== null) throw Error('Motion bounds sampled during load');
      const start = performance.now();
      await viewer.fitScene('all');
      const ms = performance.now() - start;
      const bounds = window.__usdViewer.state.animationBounds;
      return {ms, bounds:[bounds.min.toArray(), bounds.max.toArray()]};
    });
  } finally { await page.close(); }
}
try {
  const baseline = await run(false), cached = await run(true);
  assert.ok(Number.isFinite(baseline.ms) && Number.isFinite(cached.ms));
  for (let i=0; i<2; i++) for (let j=0; j<3; j++) assert.ok(Math.abs(baseline.bounds[i][j] - cached.bounds[i][j]) < 1e-5, 'animation bounds changed');
  console.log(`PASS animation bounds: ${baseline.ms.toFixed(1)} ms baseline, ${cached.ms.toFixed(1)} ms cached`);
} finally { await browser.close(); }
