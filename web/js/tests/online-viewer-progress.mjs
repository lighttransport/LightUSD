// Run with the demo Vite server on localhost; no external assets required.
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
  await page.waitForFunction(() => !!window.__usdViewer);
  await page.evaluate(() => {
    const original = window.fetch;
    window.fetch = (input, options) => {
      const url = String(input);
      if (!url.startsWith('https://example.test/')) return original(input, options);
      if (url.endsWith('/missing.usda')) return Promise.resolve(new Response('missing', {status:404}));
      const bytes = new TextEncoder().encode('#usda 1.0\n\ndef Xform "World" { }\n');
      return Promise.resolve(new Response(new ReadableStream({start(controller) {
        setTimeout(() => { controller.enqueue(bytes.subarray(0, 10)); }, 150);
        setTimeout(() => { controller.enqueue(bytes.subarray(10)); controller.close(); }, 450);
      }}), {status:200, headers:{'content-length':String(bytes.length)}}));
    };
    window.progressMessages = [];
    new MutationObserver(() => window.progressMessages.push(document.querySelector('#fetch-progress-label').textContent))
      .observe(document.querySelector('#fetch-progress-label'), {childList:true, subtree:true, characterData:true});
    document.querySelector('#timeline').hidden = false;
    window.__usdViewer.loadURL('https://example.test/slow.usda');
  });
  await page.waitForFunction(() => document.querySelector('#fetch-progress').style.display === 'block');
  assert.equal(await page.$eval('#timeline', el => el.hidden), true, 'loading hides the previous animation controls');
  await page.waitForFunction(() => /Downloading.*10 B/.test(document.querySelector('#fetch-progress-label').textContent), {timeout:10000});
  assert.ok(Number(await page.$eval('#fetch-progress-fill', el => el.getAttribute('aria-valuenow'))) > 0);
  assert.match(await page.$eval('#fetch-progress-label', el => el.textContent), /\d+%/);
  await page.waitForFunction(() => /^(Loaded|Failed:)/.test(document.querySelector('#status').textContent), {timeout:90000});
  assert.match(await page.$eval('#status', el => el.textContent), /^Loaded/);
  await page.waitForFunction(() => document.querySelector('#fetch-progress').style.display === 'none', {timeout:30000});
  const messages = await page.evaluate(() => window.progressMessages);
  assert.ok(messages.some(message => message.startsWith('Composing')), messages.join('\n'));
  assert.ok(messages.some(message => message.startsWith('Building scene')), messages.join('\n'));
  await page.evaluate(() => window.__usdViewer.loadURL('https://example.test/missing.usda'));
  await page.waitForFunction(() => document.querySelector('#status').textContent.startsWith('Failed:'), {timeout:10000});
  assert.equal(await page.$eval('#fetch-progress', el => el.style.display), 'none');
  await page.evaluate(() => window.__usdViewer.loadURL('https://example.test/slow.usda'));
  await page.click('#clear-btn');
  await new Promise(resolve => setTimeout(resolve, 800));
  assert.equal(await page.$eval('#fetch-progress', el => el.style.display), 'none');
  assert.match(await page.$eval('#status', el => el.textContent), /^Scene cleared/);
  await page.evaluate(() => window.__usdViewer.loadFile({name:'oversized.usdz', size:401 * 1024 * 1024}));
  assert.equal(await page.$eval('#load-error-dialog', el => el.open), true);
  assert.match(await page.$eval('#load-error-message', el => el.textContent), /400\.0 MiB/);
  await page.click('#load-error-dialog button');
  assert.equal(await page.$eval('#load-error-dialog', el => el.open), false);
  assert.deepEqual(errors, []);
  console.log('PASS: viewer progress, failure cleanup, and cancellation');
} finally { await browser.close(); }
