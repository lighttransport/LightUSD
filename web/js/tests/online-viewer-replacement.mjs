import assert from 'node:assert/strict';
import puppeteer from 'puppeteer';
const browser = await puppeteer.launch({headless:true, args:['--no-sandbox','--enable-unsafe-swiftshader']});
try {
  const page = await browser.newPage();
  const errors = []; page.on('pageerror', error => errors.push(error.message));
  const viewerURL = new URL(process.env.VIEWER_TEST_URL || 'http://127.0.0.1:4187/usd-viewer.html');
  viewerURL.searchParams.set('main-thread', '');
  await page.goto(viewerURL.href);
  await page.waitForFunction(() => !!window.__usdViewer);
  const scene = '#usda 1.0\n( defaultPrim = "World" )\ndef Xform "World" {\n def Sphere "Ball" {}\n}\n';
  await page.evaluate(text => window.__usdViewer.loadFile(new File([text], 'first.usda')), scene);
  assert.match(await page.$eval('#status', e => e.textContent), /^Loaded/);
  assert.ok(await page.evaluate(() => window.__usdViewer.world.children.length > 0));
  await page.evaluate(() => {
    const layer = window.__usdViewer.state.record.layer;
    const original = layer.delete.bind(layer);
    window.oldDeleted = false;
    layer.delete = () => { window.oldDeleted = true; original(); };
    const originalFetch = window.fetch;
    window.fetch = (input, options) => {
      if (String(input) !== 'https://example.test/next.usda') return originalFetch(input, options);
      window.releasedBeforeFetch = window.oldDeleted && window.__usdViewer.world.children.length === 0;
      return Promise.resolve(new Response('missing', {status:404}));
    };
    window.nextLoad = window.__usdViewer.loadURL('https://example.test/next.usda');
  });
  assert.equal(await page.evaluate(() => window.__usdViewer.world.children.length), 0, 'old scene is detached immediately');
  await page.evaluate(() => window.nextLoad);
  assert.equal(await page.evaluate(() => window.releasedBeforeFetch), true, 'adapter is deleted before fetching the next scene');
  assert.match(await page.$eval('#status', e => e.textContent), /^Failed:/);
  assert.equal(await page.evaluate(() => window.__usdViewer.state.record), null);
  await page.evaluate(text => window.__usdViewer.loadFile(new File([text], 'second.usda')), scene);
  assert.match(await page.$eval('#status', e => e.textContent), /^Loaded/);
  assert.deepEqual(errors, []);
  console.log('PASS: old scene is released before the next load, including failure recovery');
} finally { await browser.close(); }
