// Requires the demo Vite server with LIGHTUSD_ASSETS_ROOT set to the asset checkout.
import assert from 'node:assert/strict';
import path from 'node:path';
import puppeteer from 'puppeteer';
const browser = await puppeteer.launch({headless:true, args:['--no-sandbox','--enable-unsafe-swiftshader']});
try {
  const page = await browser.newPage();
  await page.setViewport({width:1280,height:800});
  const viewerURL = new URL(process.env.VIEWER_TEST_URL || 'http://127.0.0.1:4175/usd-viewer.html');
  viewerURL.searchParams.set('main-thread', '');
  await page.goto(viewerURL.href);
  await page.waitForFunction(() => !!window.__usdViewer);
  await (await page.$('#file-input')).uploadFile(path.resolve('../../tests/usda/alpha-billboard-sidedness.usda'));
  await page.waitForFunction(() => /^(Loaded|Failed:)/.test(document.querySelector('#status').textContent), {timeout:90000});
  assert.match(await page.$eval('#status', el => el.textContent), /^Loaded/);
  // Compare identical draws with forced world-matrix recomputation and with
  // the viewer's static caching. Parent edits must still propagate on demand.
  const matrices = await page.evaluate(() => {
    const v = window.__usdViewer, root = v.world.children[0];
    const child = root.children[0] || root;
    v.renderer.render(v.world.parent, v.camera);
    const x = child.matrixWorld.elements[12];
    v.world.position.x += 0.1; v.world.updateMatrix();
    v.renderer.render(v.world.parent, v.camera);
    const moved = child.matrixWorld.elements[12] - x;
    v.world.position.x -= 0.1; v.world.updateMatrix();
    v.renderer.render(v.world.parent, v.camera);
    const proto = v.world.matrixWorld.constructor.prototype, original = proto.multiplyMatrices;
    let count = 0; proto.multiplyMatrices = function(...args) { count++; return original.apply(this, args); };
    try {
      v.world.traverse(object => { object.matrixWorldNeedsUpdate = true; });
      v.renderer.render(v.world.parent, v.camera); const forced = count;
      count = 0; v.renderer.render(v.world.parent, v.camera); const cached = count;
      return {moved, forced, cached};
    } finally { proto.multiplyMatrices = original; }
  });
  assert.ok(Math.abs(matrices.moved - 0.1) < 1e-5, 'parent edits must propagate');
  assert.ok(matrices.cached < matrices.forced, `cached matrices should reduce multiplications: ${JSON.stringify(matrices)}`);
  console.log(`Static draw world-matrix multiplications: ${matrices.forced} forced, ${matrices.cached} cached`);
  await new Promise(resolve => setTimeout(resolve, 1000));
  const before = await page.evaluate(() => {
    const v = window.__usdViewer; let frozen = 0;
    v.world.traverse(o => { if (!o.matrixAutoUpdate && o !== v.world) frozen++; });
    return {frame:v.renderer.info.render.frame, frozen};
  });
  assert.ok(before.frozen > 0, 'static USD transforms should be cached');
  await page.evaluate(() => { const original = window.requestAnimationFrame; window.idleFrameRequests = 0; window.requestAnimationFrame = function(callback) { window.idleFrameRequests++; return original.call(window, callback); }; });
  await new Promise(resolve => setTimeout(resolve, 500));
  const after = await page.evaluate(() => window.__usdViewer.renderer.info.render.frame);
  assert.equal(await page.evaluate(() => window.idleFrameRequests), 0, 'an idle viewer should not schedule animation frames');
  assert.equal(after, before.frame, 'an idle static scene should not redraw');
  const viewport = await page.$('#viewport');
  const beauty = await viewport.screenshot();
  await page.select('#aov-select', 'normal');
  await page.waitForFunction(frame => window.__usdViewer.renderer.info.render.frame > frame, {timeout:10000}, after);
  assert.notDeepEqual(await viewport.screenshot(), beauty, 'display changes must update visible pixels');
  const next = await page.evaluate(() => window.__usdViewer.renderer.info.render.frame);
  const box = await (await page.$('#viewport')).boundingBox();
  await page.mouse.move(box.x + box.width / 2, box.y + box.height / 2);
  await page.mouse.down(); await page.mouse.move(box.x + box.width / 2 + 80, box.y + box.height / 2 + 20, {steps:5}); await page.mouse.up();
  await page.waitForFunction(frame => window.__usdViewer.renderer.info.render.frame > frame, {timeout:10000}, next);
  const value = await page.$eval('#sample-select', el => [...el.options].find(o => o.text.includes('Cesium Man')).value);
  await page.select('#sample-select', value); await page.click('#url-btn');
  await page.waitForFunction(() => /^(Loaded CesiumMan|Failed:)/.test(document.querySelector('#status').textContent), {timeout:180000});
  assert.match(await page.$eval('#status', el => el.textContent), /^Loaded CesiumMan/);
  const dynamic = await page.evaluate(() => {
    const v = window.__usdViewer; let skinned = 0, frozenSkinned = 0;
    v.world.traverse(o => { if (o.isSkinnedMesh) { skinned++; if (!o.matrixAutoUpdate) frozenSkinned++; } });
    return {frame:v.renderer.info.render.frame, time:v.state.mixer?.time, skinned, frozenSkinned};
  });
  assert.ok(dynamic.skinned > 0 && dynamic.frozenSkinned === 0, 'skinned transforms must remain live');
  await new Promise(resolve => setTimeout(resolve, 500));
  const advanced = await page.evaluate(() => ({frame:window.__usdViewer.renderer.info.render.frame,time:window.__usdViewer.state.mixer?.time}));
  assert.ok(advanced.frame > dynamic.frame && advanced.time > dynamic.time, 'playing animation must continue to render and advance');
  await page.click('#play-btn');
  await page.evaluate(() => {
    const v = window.__usdViewer;
    const playAll = document.querySelector('#play-all-clips');
    playAll.checked = false;
    playAll.dispatchEvent(new Event('change', {bubbles:true}));
    for (let i = 0; i < 4; i++) {
      const clip = v.state.clips[0].clone(); clip.name = `test clip ${i}`; clip.duration = i + 1;
      v.state.clips.push(clip); v.state.actions.push(v.state.mixer.clipAction(clip));
      const option = document.createElement('option'); option.value = String(i + 1); option.textContent = clip.name;
      document.querySelector('#clip-select').append(option);
    }
  });
  await page.click('#play-btn');
  assert.equal(await page.evaluate(() => window.__usdViewer.state.actions.filter(action => action.isRunning()).length), 1, 'resuming must not start every clip');
  await page.select('#clip-select', '1');
  assert.equal(await page.evaluate(() => window.__usdViewer.state.actions.filter(action => action.isRunning()).length), 1, 'clip switching must play only the selected clip');
  assert.equal(await page.evaluate(() => window.__usdViewer.state.duration), 1, 'timeline duration must follow selected clip');
  await page.evaluate(() => { const v = window.__usdViewer; v.state.actions[0].time = 0.75; const slider = document.querySelector('#scrub'); slider.value = '0.5'; slider.dispatchEvent(new Event('input', {bubbles:true})); });
  assert.equal(await page.evaluate(() => window.__usdViewer.state.actions[0].time), 0.75, 'scrubbing must not modify inactive clips');
  await page.click('#play-btn');
  await new Promise(resolve => setTimeout(resolve, 1000));
  const paused = await page.evaluate(() => window.__usdViewer.renderer.info.render.frame);
  await new Promise(resolve => setTimeout(resolve, 500));
  assert.ok((await page.evaluate(() => window.__usdViewer.renderer.info.render.frame)) - paused <= 2, 'paused animation should not redraw continuously');
  console.log('PASS: idle rendering, camera/display invalidation, live skinning and paused animation');
} finally { await browser.close(); }
