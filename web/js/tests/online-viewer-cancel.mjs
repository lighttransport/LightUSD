import assert from 'node:assert/strict';
import {createServer} from 'node:http';
import puppeteer from 'puppeteer';
let disconnected = false;
const server = createServer((request, response) => {
  response.writeHead(200, {'Access-Control-Allow-Origin':'*', 'Cross-Origin-Resource-Policy':'cross-origin', 'Content-Type':'text/plain'});
  response.write('#usda 1.0\n');
  const interval = setInterval(() => response.write(' '.repeat(1024)), 20);
  response.on('close', () => { clearInterval(interval); disconnected = true; });
});
await new Promise(resolve => server.listen(0, '127.0.0.1', resolve));
const browser = await puppeteer.launch({headless:true, args:['--no-sandbox','--enable-unsafe-swiftshader']});
try {
  const page = await browser.newPage();
  await page.goto(process.env.VIEWER_TEST_URL || 'http://127.0.0.1:4175/usd-viewer.html');
  await page.evaluate(url => { window.pending = window.__usdViewer.loadURL(url); }, `http://127.0.0.1:${server.address().port}/slow.usda`);
  await page.waitForFunction(() => document.querySelector('#fetch-progress').style.display === 'block');
  await page.waitForFunction(() => document.querySelector('#fetch-progress-label').textContent.includes('slow.usda'));
  await page.click('#clear-btn');
  await page.evaluate(() => window.pending);
  for (let i=0; i<50 && !disconnected; i++) await new Promise(resolve => setTimeout(resolve, 20));
  assert.equal(disconnected, true, 'clearing a scene should abort the HTTP response');
  assert.match(await page.$eval('#status', element => element.textContent), /^Scene cleared/);
  console.log('PASS: clearing a load aborts the HTTP stream');
} finally { await browser.close(); await new Promise(resolve => server.close(resolve)); }
