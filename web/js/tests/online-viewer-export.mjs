import assert from 'node:assert/strict';
import path from 'node:path';
import puppeteer from 'puppeteer';
const browser = await puppeteer.launch({headless:true, args:['--no-sandbox','--enable-unsafe-swiftshader']});
try {
  const page = await browser.newPage();
  await page.goto(process.env.VIEWER_TEST_URL || 'http://127.0.0.1:4175/usd-viewer.html');
  await (await page.$('#file-input')).uploadFile(path.resolve('../../tests/usda/alpha-billboard-sidedness.usda'));
  await page.waitForFunction(() => /^Loaded/.test(document.querySelector('#status').textContent), {timeout:90000});
  await page.evaluate(() => {
    window.exportedBlobs = [];
    URL.createObjectURL = blob => { window.exportedBlobs.push(blob); return 'blob:test'; };
    URL.revokeObjectURL = () => {};
    HTMLAnchorElement.prototype.click = () => {};
  });
  await page.click('#save-image');
  await page.waitForFunction(() => window.exportedBlobs.length === 1);
  const png = await page.evaluate(async () => [...new Uint8Array(await window.exportedBlobs[0].slice(0,8).arrayBuffer())]);
  assert.deepEqual(png, [137,80,78,71,13,10,26,10]);
  await page.click('#save-view');
  await page.waitForFunction(() => window.exportedBlobs.length === 2);
  const view = await page.evaluate(async () => JSON.parse(await window.exportedBlobs[1].text()));
  assert.equal(view.camera.position.length, 3); assert.equal(view.camera.quaternion.length, 4);
  assert.ok(Number.isFinite(view.display.exposureEV)); assert.ok(view.environment.preset);
  console.log('PASS: PNG capture and view-settings export');
} finally { await browser.close(); }
