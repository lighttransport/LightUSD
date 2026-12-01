// Requires the local Vite server and LIGHTUSD_ASSETS_ROOT.
import assert from 'node:assert/strict';
import puppeteer from 'puppeteer';
const base = process.env.VIEWER_TEST_URL || 'http://127.0.0.1:4175/';
const asset = process.env.VIEWER_ANIMATION_ASSET || 'full_assets/CarbonFrameBike/CarbonFrameBike.usdz';
const extraArgs = process.env.VIEWER_BENCH_CHROME_ARGS ? JSON.parse(process.env.VIEWER_BENCH_CHROME_ARGS) : ['--enable-unsafe-swiftshader'];
const browser = await puppeteer.launch({headless:true, protocolTimeout:300000, args:['--no-sandbox',...extraArgs]});
try {
  const page = await browser.newPage();
  await page.goto(new URL('usd-viewer.html?main-thread', base).href, {waitUntil:'networkidle2'});
  await page.$eval('#multi-draw', element => { element.checked = true; });
  await page.evaluate(url => window.__usdViewer.loadURL(url), new URL(`__lightusd_assets/usd-wg/${asset}`, base).href);
  assert.match(await page.$eval('#status', element => element.textContent), /^Loaded/);
  await page.click('#play-btn');
  const results = await page.evaluate(() => {
    const v = window.__usdViewer, controller = v.state.clipTransformController;
    if (!controller) throw Error('clip transform controller unavailable');
    const proto = v.world.matrix.constructor.prototype, originalCompose = proto.compose, originalMultiply = proto.multiplyMatrices;
    function run(optimized, clipIndex) {
      if (optimized) controller.select(clipIndex); else controller.restore();
      let compose = 0, multiply = 0, mixerMs = 0, renderMs = 0;
      proto.compose = function (...args) { compose++; return originalCompose.apply(this, args); };
      proto.multiplyMatrices = function (...args) { multiply++; return originalMultiply.apply(this, args); };
      try {
        const matrices = [];
        for (let i=0; i<5; i++) {
          v.state.actions[clipIndex].time = v.state.duration * i / 5;
          const start = performance.now(); v.state.mixer.update(0); const mixerEnd = performance.now();
          v.renderer.render(v.world.parent, v.camera); const renderEnd = performance.now();
          mixerMs += mixerEnd - start; renderMs += renderEnd - mixerEnd;
          const frame = []; v.world.traverse(object => frame.push(...object.matrixWorld.elements)); matrices.push(frame);
        }
        return {compose, multiply, mixerMs, renderMs, matrices};
      } finally { proto.compose = originalCompose; proto.multiplyMatrices = originalMultiply; }
    }
    const comparisons = [];
    for (let index=0; index<Math.min(2, v.state.actions.length); index++) {
      const select = document.querySelector('#clip-select'); select.value = String(index); select.dispatchEvent(new Event('change', {bubbles:true}));
      comparisons.push({baseline:run(false, index), optimized:run(true, index)});
    }
    return comparisons;
  });
  for (const {baseline, optimized} of results) {
    assert.deepEqual(optimized.matrices, baseline.matrices, 'clip-aware matrices must preserve every sampled pose');
    assert.ok(optimized.compose < baseline.compose, 'inactive clips should not rebuild their local matrices');
    console.log(`PASS clip transforms (5 frames): compose ${baseline.compose} -> ${optimized.compose}; multiply ${baseline.multiply} -> ${optimized.multiply}; CPU mixer ${baseline.mixerMs.toFixed(2)} -> ${optimized.mixerMs.toFixed(2)} ms; CPU render submission ${baseline.renderMs.toFixed(2)} -> ${optimized.renderMs.toFixed(2)} ms`);
  }
} finally { await browser.close(); }
