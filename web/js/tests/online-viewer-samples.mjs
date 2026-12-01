// Requires the demo Vite server with LIGHTUSD_ASSETS_ROOT set to the asset checkout.
import assert from 'node:assert/strict';
import puppeteer from 'puppeteer';
const browser = await puppeteer.launch({headless:true, args:['--no-sandbox','--enable-unsafe-swiftshader']});
try {
  const page = await browser.newPage();
  const errors = [];
  page.on('pageerror', error => errors.push(error.message));
  const viewerURL = new URL(process.env.VIEWER_TEST_URL || 'http://127.0.0.1:4175/usd-viewer.html');
  viewerURL.searchParams.set('main-thread', '');
  await page.goto(viewerURL.href);
  await page.waitForSelector('#sample-select');
  for (const label of ['Teapot', 'OpenChessSet', 'Damaged Helmet']) {
    const value = await page.$eval('#sample-select', (el, label) => [...el.options].find(option => option.text.includes(label))?.value, label);
    assert.ok(value, `missing ${label} sample`);
    await page.select('#sample-select', value);
    await page.click('#url-btn');
    await page.waitForFunction((name) => {
      const s = document.querySelector('#status').textContent;
      return s.startsWith('Failed:') || (s.startsWith('Loaded ') && s.toLowerCase().includes(name));
    }, {timeout:180000}, label === 'OpenChessSet' ? 'chess_set' : label === 'Damaged Helmet' ? 'damagedhelmet' : 'teapot');
    const status = await page.$eval('#status', el => el.textContent);
    assert.match(status, /^Loaded/, status);
    const meshCount = await page.$eval('#stat-meshes', el => Number(el.textContent));
    assert.ok(meshCount > 0, `${label} has no meshes`);
    if (label === 'OpenChessSet') assert.ok(await page.evaluate(() => window.__usdViewer.world.children.some(child => child.userData.openChessTexturedMaterials > 0)), 'OpenChess pieces must have textures');
  }
  await page.waitForFunction(() => { let ready = false; window.__usdViewer.world.traverse(o => { if (o.isMesh && o.material?.emissiveMap && o.material?.metalnessMap && o.material?.roughnessMap) ready = true; }); return ready; }, {timeout:60000});
  const helmet = await page.evaluate(() => { let result; window.__usdViewer.world.traverse(o => { if (o.isMesh && o.material?.emissiveMap) { const m = o.material; result = {metalness:m.metalness, roughness:m.roughness, opacity:m.opacity, transparent:m.transparent, emission:m.emissive.toArray(), intensity:m.emissiveIntensity}; } }); return result; });
  assert.deepEqual(helmet, {metalness:1, roughness:1, opacity:1, transparent:false, emission:[1,1,1], intensity:1});
  await page.evaluate(() => new Promise(resolve => requestAnimationFrame(() => requestAnimationFrame(resolve))));
  assert.equal(await page.evaluate(() => window.__usdViewer.key.shadow.needsUpdate), false, 'static shadow should not be regenerated every frame');
  assert.deepEqual(errors, []);
  console.log('PASS: Teapot, OpenChessSet, helmet material and cached static shadow');
} finally { await browser.close(); }
