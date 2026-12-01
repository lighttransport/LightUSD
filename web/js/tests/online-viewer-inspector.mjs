// Requires a running local demo server.
import assert from 'node:assert/strict';
import path from 'node:path';
import puppeteer from 'puppeteer';
const browser = await puppeteer.launch({headless:true, args:['--no-sandbox','--enable-unsafe-swiftshader']});
try {
  const page = await browser.newPage();
  const viewerURL = new URL(process.env.VIEWER_TEST_URL || 'http://127.0.0.1:4175/usd-viewer.html');
  viewerURL.searchParams.set('main-thread', '');
  await page.goto(viewerURL.href);
  await (await page.$('#file-input')).uploadFile(path.resolve('../../tests/usda/alpha-billboard-sidedness.usda'));
  await page.waitForFunction(() => /^(Loaded|Failed:)/.test(document.querySelector('#status').textContent), {timeout:90000});
  assert.match(await page.$eval('#status', e => e.textContent), /^Loaded/);
  assert.match(await page.$eval('#load-timings', e => e.textContent), /Download .*Compose .*Convert .*Build .*Interactive/);
  await page.$eval('#scene-panel', e => { e.open = true; });
  const rows = await page.$$eval('#scene-tree [data-prim-path]', nodes => nodes.map(node => node.dataset.primPath));
  assert.ok(rows.length > 0, 'source prim tree should be populated');
  await page.click('#scene-tree [data-prim-path]');
  assert.match(await page.$eval('#prim-details', e => e.textContent), /\//);
  await page.click('#toggle-prim');
  assert.ok(await page.evaluate(() => { let hidden = 0; window.__usdViewer.world.traverse(o => { if (o.isMesh && o.layers.mask === 0) hidden++; }); return hidden > 0; }), 'hiding a parent prim must hide its draws');
  await page.click('#toggle-prim');
  const count = await page.$$eval('#scene-tree [data-prim-path]', nodes => nodes.length);
  await page.click('#scene-tree [data-prim-path]');
  assert.equal(await page.$$eval('#scene-tree [data-prim-path]', nodes => nodes.length), count, 'selecting a prim must preserve expansion');
  await page.click('#frame-selection');
  await page.click('#clear-selection');
  assert.match(await page.$eval('#prim-details', e => e.textContent), /No prim selected/);
  await page.$eval('#performance-panel', e => { e.open = true; });
  await page.select('#aov-select', 'normal');
  await page.waitForFunction(() => document.querySelector('#frame-timings').textContent.includes('render submission'), {timeout:10000});
  assert.match(await page.$eval('#frame-timings', e => e.textContent), /draws .*triangles/);
  await page.select('#pixel-ratio', '0.5');
  assert.equal(await page.evaluate(() => window.__usdViewer.renderer.getPixelRatio()), 0.5);
  await page.select('#shadow-quality', '0');
  assert.equal(await page.evaluate(() => window.__usdViewer.renderer.shadowMap.enabled), false);
  await page.select('#shadow-quality', '512');
  assert.equal(await page.evaluate(() => window.__usdViewer.key.shadow.mapSize.x), 512);
  await page.evaluate(() => { window.previousRecord = window.__usdViewer.state.record; document.querySelector('#multi-draw').checked = false; });
  await page.click('#reload-btn');
  await page.waitForFunction(() => window.__usdViewer.state.record && window.__usdViewer.state.record !== window.previousRecord && /^Loaded/.test(document.querySelector('#status').textContent), {timeout:90000});
  assert.equal(await page.evaluate(() => { let count = 0; window.__usdViewer.world.traverse(object => { if (object.isBatchedMesh) count++; }); return count; }), 0, 'disabled multi-draw must leave individual meshes');
  const source = `#usda 1.0
def Xform "World" {
 def Scope "Looks" {
  def Material "Mat" {
   def Shader "Shader" {
    uniform token info:id = "UsdPreviewSurface"
   }
  }
 }
 def Mesh "M" {
  point3f[] points = [(0,0,0), (1,0,0), (0,1,0)]
  int[] faceVertexCounts = [3]
  int[] faceVertexIndices = [0,1,2]
 }
 def Mesh "N" {
  point3f[] points = [(0,0,1), (1,0,1), (0,1,1)]
  int[] faceVertexCounts = [3]
  int[] faceVertexIndices = [0,1,2]
 }
}`;
  await page.evaluate(text => window.__usdViewer.loadFile(new File([text], 'types.usda')), source);
  await page.$eval('#scene-filter', element => { element.value = 'Shader'; element.dispatchEvent(new Event('input', {bubbles:true})); });
  assert.match(await page.$eval('[data-prim-path="/World/Looks/Mat/Shader"]', element => element.textContent), /\(Shader\)/);
  const multiDraw = await page.evaluate(() => window.__usdViewer.renderer.extensions.has('WEBGL_multi_draw'));
  if (multiDraw) {
    await page.evaluate(() => { window.previousRecord = window.__usdViewer.state.record; document.querySelector('#multi-draw').checked = true; document.querySelector('#batch-culling').checked = false; });
    await page.click('#reload-btn');
    await page.waitForFunction(() => window.__usdViewer.state.record && window.__usdViewer.state.record !== window.previousRecord && /^Loaded/.test(document.querySelector('#status').textContent), {timeout:90000});
    assert.ok(await page.evaluate(() => { let found = false; window.__usdViewer.world.traverse(object => { if (object.isBatchedMesh && !object.perObjectFrustumCulled) found = true; }); return found; }), 'batch culling setting must apply on reload');
  }
  console.log('PASS: shared timings, performance panel and scene tree interaction');
} finally { await browser.close(); }
