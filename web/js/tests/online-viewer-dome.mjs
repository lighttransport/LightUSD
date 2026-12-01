// Run against the local demo server; the fixture is generated in memory.
import assert from 'node:assert/strict';
import puppeteer from 'puppeteer';
import { PNG } from 'pngjs';
import { crc32 } from 'node:zlib';
import { buildUSDZWithNewRoot } from '../src/usdzconvert.js';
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
  const gain = () => page.evaluate(() => window.__usdViewer.world.parent.environmentIntensity);
  assert.ok(Math.abs(await gain() - 1.25) < 1e-5, 'preview should cap the peak solid-color radiance at one');
  const spherePixel = () => page.evaluate(() => {
    const v = window.__usdViewer, gl = v.renderer.getContext();
    const value = new Uint8Array(4);
    v.renderer.render(v.world.parent, v.camera);
    gl.readPixels(gl.drawingBufferWidth >> 1, gl.drawingBufferHeight >> 1, 1, 1, gl.RGBA, gl.UNSIGNED_BYTE, value);
    return value[0] + value[1] + value[2];
  });
  const balancedPixel = await spherePixel();
  assert.ok(balancedPixel > 30, 'the solid probe must light the sphere');
  await page.click('#balance-usd-dome');
  assert.equal(await gain(), 2, 'disabling balance restores the authored gain');
  assert.ok(await spherePixel() > balancedPixel, 'authored gain should render brighter');
  assert.equal(await page.evaluate(() => window.__usdViewer.key.visible), false, 'authored dome does not get the supplemental key');
  await page.click('#balance-usd-dome');
  await page.click('#use-dome-environment');
  await page.select('#environment-select', 'furnace');
  await page.waitForFunction(() => window.__usdViewer.state.activeEnvironment !== window.__usdViewer.state.domeEnvironment);
  assert.equal(await page.evaluate(() => window.__usdViewer.state.environmentPreset), 'furnace');
  await load(scene);
  assert.equal(await page.$eval('#use-dome-environment', e => e.checked), false);
  assert.notEqual(await page.evaluate(() => window.__usdViewer.state.activeEnvironment === window.__usdViewer.state.domeEnvironment), true);
  await page.click('#use-dome-environment');
  assert.equal(await page.evaluate(() => window.__usdViewer.state.activeEnvironment === window.__usdViewer.state.domeEnvironment), true);
  const texture = new PNG({width:2, height:1});
  for (let i = 0; i < texture.data.length; i += 4) texture.data.set([24, 56, 128, 255], i);
  const png = PNG.sync.write(texture);
  const textured = scene.replace('float inputs:intensity = 2', 'float inputs:intensity = 2\n asset inputs:texture:file = @textures/dome.png@');
  const packageBytes = buildUSDZWithNewRoot('root.usda', new TextEncoder().encode(textured), [
    {name:'textures/dome.png', data:png, crc32:crc32(png)},
  ]);
  await page.select('#usdz-memory', 'range');
  await page.evaluate(async bytes => {
    await window.__usdViewer.loadFile(new File([Uint8Array.from(bytes)], 'dome.usdz'));
  }, Array.from(packageBytes));
  assert.match(await page.$eval('#status', e => e.textContent), /^Loaded/);
  assert.deepEqual(await page.evaluate(() => {
    const dome = window.__usdViewer.state.domeEnvironment;
    return {colorSpace:dome.sourceTexture.colorSpace, width:dome.sourceTexture.image.width,
      textured:!dome.constantColor, gain:window.__usdViewer.world.parent.environmentIntensity};
  }), {colorSpace:'srgb', width:64, textured:true, gain:2});
  assert.match(await page.$eval('#conversion-timings', e => e.textContent), /root read/);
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
