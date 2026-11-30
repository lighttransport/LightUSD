// Compare the same frozen asset with optimized and unoptimized transfer and
// hierarchy construction. Requires the Vite server and LIGHTUSD_ASSETS_ROOT.
import assert from 'node:assert/strict';
import fs from 'node:fs';
import puppeteer from 'puppeteer';
import {PNG} from 'pngjs';
import pixelmatch from 'pixelmatch';
const base = process.env.VIEWER_TEST_URL || 'http://127.0.0.1:4175/';
const browser = await puppeteer.launch({headless:true, protocolTimeout:300000, args:['--no-sandbox','--enable-unsafe-swiftshader']});
async function capture(asset, baseline) {
  const page = await browser.newPage();
  await page.setViewport({width:1280,height:800,deviceScaleFactor:1});
  const errors = [];
  page.on('pageerror', error => errors.push(error.message));
  if (baseline) {
    await page.setRequestInterception(true);
    page.on('request', async request => {
      if (!new URL(request.url()).pathname.endsWith('/src/entries/usd-viewer.js')) return request.continue();
      try {
        const response = await fetch(request.url()); let body = await response.text();
        const options = 'materialDedup:false, cacheMaterials:true, dedupGeometry:false, batchNodes:!openChess, scopeMeshCopies:true';
        assert.ok(body.includes(options) && body.includes('pruneEmptyNodes: true') && body.includes('batchViewerPointInstances(rootNode);') && body.includes("if (!cache.reason && renderer.extensions.has('WEBGL_multi_draw')) batchViewerStaticMeshes(rootNode);"), 'viewer optimization options not found');
        body = body.replace(options, 'materialDedup:false, cacheMaterials:false, dedupGeometry:false, batchNodes:false, scopeMeshCopies:false');
        body = body.replace('pruneEmptyNodes: true', 'pruneEmptyNodes: false');
        body = body.replace('batchViewerPointInstances(rootNode);', '/* baseline: individual point draws */');
        body = body.replace("if (!cache.reason && renderer.extensions.has('WEBGL_multi_draw')) batchViewerStaticMeshes(rootNode);", '/* baseline: individual meshes */');
        await request.respond({status:200,contentType:'application/javascript',body});
      } catch (error) { errors.push(error.message); await request.abort(); }
    });
  }
  try {
    await page.goto(new URL('usd-viewer.html', base).href, {waitUntil:'networkidle2'});
    await page.waitForFunction(() => !!window.__usdViewer);
    const start = Date.now();
    const assetUrl = new URL(`__lightusd_assets/usd-wg/${asset}`, base).href;
    await page.evaluate(url => window.__usdViewer.loadURL(url), assetUrl);
    const elapsed = Date.now() - start;
    assert.match(await page.$eval('#status', e => e.textContent), /^Loaded/);
    const playing = await page.evaluate(() => window.__usdViewer.state.playing);
    if (playing) {
      await page.click('#play-btn');
      await page.$eval('#scrub', e => { e.value='0'; e.dispatchEvent(new Event('input', {bubbles:true})); });
    }
    await new Promise(resolve => setTimeout(resolve, 500));
    const stats = await page.evaluate(() => {
      const v = window.__usdViewer; let nodes=0, meshes=0, instances=0, skins=0;
      v.world.traverse(o => { nodes++; if(o.isMesh) meshes++; if(o.userData?.usdPointInstances) instances += o.userData.usdPointInstances.length; else if(o.userData?.usdPointInstance) instances++; if(o.isSkinnedMesh) skins++; });
      let representedMeshes=0; v.world.traverse(o => { if(o.isMesh) representedMeshes += o.isInstancedMesh ? o.count : o.isBatchedMesh ? o.instanceCount : 1; });
      return {nodes,meshes,representedMeshes,instances,skins,clips:v.state.clips.length,drawCalls:v.renderer.info.render.calls};
    });
    const viewport = await page.$('#viewport');
    const image = PNG.sync.read(await viewport.screenshot({type:'png'}));
    await page.select('#aov-select', 'normal');
    await page.evaluate(() => new Promise(resolve => requestAnimationFrame(() => requestAnimationFrame(resolve))));
    const normalImage = PNG.sync.read(await viewport.screenshot({type:'png'}));
    await page.select('#aov-select', 'beauty');
    await page.evaluate(() => new Promise(resolve => requestAnimationFrame(() => requestAnimationFrame(resolve))));
    let animatedImage = null;
    if (playing && await page.evaluate(() => window.__usdViewer.state.duration > 0)) {
      await page.$eval('#scrub', e => { e.value='0.5'; e.dispatchEvent(new Event('input', {bubbles:true})); });
      await page.evaluate(() => new Promise(resolve => requestAnimationFrame(() => requestAnimationFrame(resolve))));
      animatedImage = PNG.sync.read(await viewport.screenshot({type:'png'}));
    }
    assert.deepEqual(errors, []);
    return {image, normalImage, animatedImage, stats, elapsed};
  } finally { await page.close(); }
}
try {
  const assets = process.env.VIEWER_OPT_ASSETS?.split(',') || ['full_assets/CarbonFrameBike/CarbonFrameBike.usdz', 'full_assets/OpenChessSet/chess_set.usda', 'test_assets/USDZ/CesiumMan/CesiumMan.usdz'];
  for (const asset of assets) {
    const baseline = await capture(asset, true), optimized = await capture(asset, false);
    assert.equal(optimized.image.width, baseline.image.width); assert.equal(optimized.image.height, baseline.image.height);
    const diff = pixelmatch(baseline.image.data, optimized.image.data, null, optimized.image.width, optimized.image.height, {threshold:0.1});
    const fraction = diff / (optimized.image.width * optimized.image.height);
    if (fraction >= 0.001) { fs.writeFileSync('/tmp/viewer-baseline.png', PNG.sync.write(baseline.image)); fs.writeFileSync('/tmp/viewer-optimized.png', PNG.sync.write(optimized.image)); }
    assert.ok(fraction < 0.001, `${asset}: ${diff} pixels differ (${(fraction*100).toFixed(3)}%)`);
    const normalDiff = pixelmatch(baseline.normalImage.data, optimized.normalImage.data, null, optimized.image.width, optimized.image.height, {threshold:0.1});
    assert.ok(normalDiff / (optimized.image.width * optimized.image.height) < 0.001, `${asset}: ${normalDiff} pixels differ in normal AOV`);
    if (/CarbonFrameBike|CesiumMan/.test(asset)) assert.ok(baseline.animatedImage && optimized.animatedImage, `${asset}: animated pose was not tested`);
    if (baseline.animatedImage || optimized.animatedImage) {
      assert.ok(baseline.animatedImage && optimized.animatedImage, `${asset}: animation availability differs`);
      const animatedDiff = pixelmatch(baseline.animatedImage.data, optimized.animatedImage.data, null, optimized.image.width, optimized.image.height, {threshold:0.1});
      assert.ok(animatedDiff / (optimized.image.width * optimized.image.height) < 0.001, `${asset}: ${animatedDiff} pixels differ in animated pose`);
    }
    for (const key of ['representedMeshes','instances','skins','clips']) assert.equal(optimized.stats[key], baseline.stats[key], `${asset}: ${key}`);
    console.log(`PASS ${asset}: ${diff} pixels differ; nodes ${baseline.stats.nodes} -> ${optimized.stats.nodes}, draw calls ${baseline.stats.drawCalls} -> ${optimized.stats.drawCalls}, load ${baseline.elapsed} -> ${optimized.elapsed} ms`);
  }
} finally { await browser.close(); }
