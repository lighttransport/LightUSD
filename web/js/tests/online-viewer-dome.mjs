// Run against the local demo server; the fixture is generated in memory.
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
  const scene = `#usda 1.0\n( defaultPrim = "World" )\ndef Xform "World" {\n def Sphere "Ball" {}\n def DomeLight "Sky" {\n color3f inputs:color = (0.2, 0.5, 0.8)\n float inputs:intensity = 2\n }\n}\n`;
  const plain = `#usda 1.0\n( defaultPrim = "World" )\ndef Xform "World" {\n def Sphere "Ball" {}\n}\n`;
  async function load(text) {
    await page.evaluate(async content => window.__usdViewer.loadFile(new File([content], 'scene.usda')), text);
    assert.match(await page.$eval('#status', e => e.textContent), /^Loaded/);
  }
  await load(scene);
  assert.equal(await page.$eval('#dome-environment-control', e => e.hidden), false);
  assert.equal(await page.$eval('#use-dome-environment', e => e.checked), true);
  assert.equal(await page.evaluate(() => window.__usdViewer.state.activeEnvironment === window.__usdViewer.state.domeEnvironment), true);
  await page.click('#use-dome-environment');
  await page.select('#environment-select', 'furnace');
  await page.waitForFunction(() => window.__usdViewer.state.activeEnvironment !== window.__usdViewer.state.domeEnvironment);
  assert.equal(await page.evaluate(() => window.__usdViewer.state.environmentPreset), 'furnace');
  await load(scene);
  assert.equal(await page.$eval('#use-dome-environment', e => e.checked), false);
  assert.notEqual(await page.evaluate(() => window.__usdViewer.state.activeEnvironment === window.__usdViewer.state.domeEnvironment), true);
  await page.click('#use-dome-environment');
  assert.equal(await page.evaluate(() => window.__usdViewer.state.activeEnvironment === window.__usdViewer.state.domeEnvironment), true);
  await load(plain);
  assert.equal(await page.$eval('#dome-environment-control', e => e.hidden), true);
  assert.equal(await page.evaluate(() => window.__usdViewer.state.domeEnvironment), null);
  await load(scene);
  await page.click('#clear-btn');
  assert.equal(await page.$eval('#dome-environment-control', e => e.hidden), true);
  assert.equal(await page.evaluate(() => window.__usdViewer.state.domeEnvironment), null);
  assert.deepEqual(errors, []);
  console.log('PASS: DomeLight selection, preset fallback, scene replacement and clear');
} finally { await browser.close(); }
