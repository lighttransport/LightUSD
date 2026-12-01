// Compare the same frozen asset with optimized and unoptimized transfer and
// hierarchy construction. Requires the Vite server and LIGHTUSD_ASSETS_ROOT.
import assert from 'node:assert/strict';
import fs from 'node:fs';
import puppeteer from 'puppeteer';
import {PNG} from 'pngjs';
import pixelmatch from 'pixelmatch';
const base = process.env.VIEWER_TEST_URL || 'http://127.0.0.1:4175/';
const batchOnly = process.env.VIEWER_COMPARE_BATCH_ONLY === '1';
const extraArgs = process.env.VIEWER_BENCH_CHROME_ARGS ? JSON.parse(process.env.VIEWER_BENCH_CHROME_ARGS) : ['--enable-unsafe-swiftshader'];
const remoteBrowser = process.env.VIEWER_BENCH_BROWSER_URL;
const browser = remoteBrowser
  ? await puppeteer.connect({browserURL:remoteBrowser, protocolTimeout:300000})
  : await puppeteer.launch({headless:true, protocolTimeout:300000, args:['--no-sandbox',...extraArgs]});
async function capture(asset, baseline) {
  const page = await browser.newPage();
  await page.setViewport({width:1280,height:800,deviceScaleFactor:1});
  const errors = [];
  page.on('pageerror', error => errors.push(error.message));
  if (baseline && !batchOnly) {
    await page.setRequestInterception(true);
    page.on('request', async request => {
      if (!new URL(request.url()).pathname.endsWith('/src/viewer-engine.js')) return request.continue();
      try {
        const response = await fetch(request.url()); let body = await response.text();
        const options = "materialDedup:$('material-dedup').checked, cacheMaterials:true, dedupGeometry:false, batchNodes:!openChess, scopeMeshCopies:true";
        const batchCall = "if (!cache.reason && $('multi-draw').checked && renderer.extensions.has('WEBGL_multi_draw')) batchViewerStaticMeshes(rootNode, {perObjectCulling:$('batch-culling').checked});";
        assert.ok(body.includes(options) && body.includes('pruneEmptyNodes: true') && body.includes('batchViewerPointInstances(rootNode);') && body.includes(batchCall), 'viewer optimization options not found');
        body = body.replace(options, 'materialDedup:false, cacheMaterials:false, dedupGeometry:false, batchNodes:false, scopeMeshCopies:false');
        body = body.replace('pruneEmptyNodes: true', 'pruneEmptyNodes: false');
        body = body.replace('batchViewerPointInstances(rootNode);', 'void 0; /* baseline: individual point draws */');
        body = body.replace(batchCall, '/* baseline: individual meshes */');
        await request.respond({status:200,contentType:'application/javascript',body});
      } catch (error) { errors.push(error.message); await request.abort(); }
    });
  }
  try {
    await page.goto(new URL('usd-viewer.html?main-thread', base).href, {waitUntil:'networkidle2'});
    await page.waitForFunction(() => !!window.__usdViewer);
    await page.$eval('#multi-draw', (element, enabled) => { element.checked = enabled; }, !batchOnly || !baseline);
    const start = Date.now();
    const assetUrl = new URL(`__lightusd_assets/usd-wg/${asset}`, base).href;
    await page.evaluate(url => window.__usdViewer.loadURL(url), assetUrl);
    const elapsed = Date.now() - start;
    assert.match(await page.$eval('#status', e => e.textContent), /^Loaded/);
    if (process.env.VIEWER_BATCH_NO_SORT === '1' || process.env.VIEWER_BATCH_NO_CULL === '1' || process.env.VIEWER_BATCH_SORT === '1') {
      await page.evaluate((noSort, noCull, sort) => window.__usdViewer.world.traverse(object => {
        if (!object.isBatchedMesh) return;
        if (sort) object.sortObjects = true;
        if (noSort) object.sortObjects = false;
        if (noCull) object.perObjectFrustumCulled = false;
      }), process.env.VIEWER_BATCH_NO_SORT === '1', process.env.VIEWER_BATCH_NO_CULL === '1', process.env.VIEWER_BATCH_SORT === '1');
    }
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
    const performance = process.env.VIEWER_MEASURE_GPU === '1' ? await page.evaluate(async () => {
      const v = window.__usdViewer, gl = v.renderer.getContext();
      const ext = gl.getExtension('EXT_disjoint_timer_query_webgl2');
      const queries = [], cpu = [];
      for (let i=0; i<15; i++) {
        v.state.mixer?.update(1 / 60);
        if (v.state.mixer && v.state.shadowClipDirty?.[0] !== false) v.key.shadow.needsUpdate = true;
        const query = ext && i >= 5 ? gl.createQuery() : null;
        if (query) gl.beginQuery(ext.TIME_ELAPSED_EXT, query);
        const start = globalThis.performance.now(); v.renderer.render(v.world.parent, v.camera);
        if (i >= 5) cpu.push(globalThis.performance.now() - start);
        if (query) { gl.endQuery(ext.TIME_ELAPSED_EXT); queries.push(query); }
      }
      gl.flush(); const deadline = globalThis.performance.now() + 10000;
      while (queries.length && globalThis.performance.now() < deadline && !queries.every(q => gl.getQueryParameter(q, gl.QUERY_RESULT_AVAILABLE))) await new Promise(resolve => setTimeout(resolve, 20));
      const gpuMs = queries.length && !gl.getParameter(ext.GPU_DISJOINT_EXT) && queries.every(q => gl.getQueryParameter(q, gl.QUERY_RESULT_AVAILABLE))
        ? queries.reduce((sum, q) => sum + gl.getQueryParameter(q, gl.QUERY_RESULT), 0) / queries.length / 1e6 : null;
      for (const query of queries) gl.deleteQuery(query);
      return {cpuMs:cpu.reduce((sum, value) => sum + value, 0) / cpu.length, gpuMs};
    }) : null;
    assert.deepEqual(errors, []);
    return {image, normalImage, animatedImage, stats, elapsed, performance};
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
      if (animatedDiff / (optimized.image.width * optimized.image.height) >= 0.001) {
        fs.writeFileSync('/tmp/viewer-animated-baseline.png', PNG.sync.write(baseline.animatedImage));
        fs.writeFileSync('/tmp/viewer-animated-optimized.png', PNG.sync.write(optimized.animatedImage));
      }
      assert.ok(animatedDiff / (optimized.image.width * optimized.image.height) < 0.001, `${asset}: ${animatedDiff} pixels differ in animated pose`);
    }
    for (const key of ['representedMeshes','instances','skins','clips']) assert.equal(optimized.stats[key], baseline.stats[key], `${asset}: ${key}`);
    console.log(`PASS ${asset}: ${diff} pixels differ; nodes ${baseline.stats.nodes} -> ${optimized.stats.nodes}, draw calls ${baseline.stats.drawCalls} -> ${optimized.stats.drawCalls}, load ${baseline.elapsed} -> ${optimized.elapsed} ms`);
    if (baseline.performance) console.log(`CPU render submission ${baseline.performance.cpuMs.toFixed(2)} -> ${optimized.performance.cpuMs.toFixed(2)} ms; GPU ${baseline.performance.gpuMs?.toFixed(2) ?? 'unavailable'} -> ${optimized.performance.gpuMs?.toFixed(2) ?? 'unavailable'} ms`);
  }
} finally { if (remoteBrowser) browser.disconnect(); else await browser.close(); }
