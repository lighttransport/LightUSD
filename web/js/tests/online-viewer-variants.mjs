import assert from 'node:assert/strict';
import puppeteer from 'puppeteer';
import {createServer} from 'node:http';
import {readFile} from 'node:fs/promises';
const source = `#usda 1.0
(defaultPrim = "Root")
def Xform "Root" (
    prepend variantSets = "shape"
    variants = { string shape = "box" }
) {
    variantSet "shape" = {
        "box" { def Mesh "Box" {
            point3f[] points = [(0,0,0), (1,0,0), (0,1,0)]
            int[] faceVertexCounts = [3]
            int[] faceVertexIndices = [0,1,2]
        } }
        "ball" { def Mesh "Ball" {
            point3f[] points = [(0,0,0), (2,0,0), (0,2,0)]
            int[] faceVertexCounts = [3]
            int[] faceVertexIndices = [0,1,2]
        } }
    }
}`;
const referenced = `#usda 1.0
(defaultPrim = "Root")
def Xform "Root" (
    prepend variantSets = "shape"
    variants = { string shape = "box" }
) {
    variantSet "shape" = {
        "box" { def Xform "Choice" (prepend references = @box.usda@</Asset>) {} }
        "ball" { def Xform "Choice" (prepend references = @ball.usda@</Asset>) {} }
    }
}`;
const dependency = name => `#usda 1.0
(defaultPrim = "Asset")
def Xform "Asset" {
 def Mesh "${name}" {
  point3f[] points = [(0,0,0), (1,0,0), (0,1,0)]
  int[] faceVertexCounts = [3]
  int[] faceVertexIndices = [0,1,2]
 }
}`;
const nestedRoot = `#usda 1.0
(defaultPrim = "Root")
def Xform "Root" {
 def Xform "Choice" (references = @nested.usda@</Asset>) {}
}`;
const nestedDependency = source.replaceAll('"Root"', '"Asset"');
const browser = await puppeteer.launch({headless:true, protocolTimeout:300000, args:['--no-sandbox','--enable-unsafe-swiftshader']});
const server = createServer((request, response) => {
  const data = {'/root.usda':referenced, '/box.usda':dependency('Box'), '/ball.usda':dependency('Ball'),
    '/nested-root.usda':nestedRoot, '/nested.usda':nestedDependency}[request.url];
  response.writeHead(data ? 200 : 404, {'Access-Control-Allow-Origin':'*', 'Cross-Origin-Resource-Policy':'cross-origin', 'Content-Type':'text/plain'});
  response.end(data || 'missing');
});
await new Promise(resolve => server.listen(0, '127.0.0.1', resolve));
try {
  for (const worker of [false, true]) {
    const page = await browser.newPage();
    try {
      await page.goto(process.env.VIEWER_TEST_URL || 'http://127.0.0.1:4175/usd-viewer.html', {waitUntil:'networkidle2'});
      await page.$eval('#worker-load', (element, enabled) => { element.checked = enabled; }, worker);
      await page.evaluate(text => window.__usdViewer.loadFile(new File([text], 'variant.usda')), source);
      assert.match(await page.$eval('#status', e => e.textContent), /^Loaded/);
      assert.ok(await page.evaluate(() => window.__usdViewer.state.record.layer.nodes.some(node => node.primPath.endsWith('/Box'))));
      await page.$eval('#variant-panel', e => { e.open = true; });
      await page.click('#discover-variants');
      await page.waitForFunction(() => !document.querySelector('#discover-variants').disabled, {timeout:30000});
      console.log('Variant discovery:', await page.$eval('#variant-options', e => e.textContent));
      await page.waitForSelector('#variant-options select', {timeout:30000});
      await page.select('#variant-options select', 'ball');
      await page.waitForFunction(() => window.__usdViewer.state.record?.layer?.nodes.some(node => node.primPath.endsWith('/Ball')), {timeout:90000});
      assert.ok(!await page.evaluate(() => window.__usdViewer.state.record.layer.nodes.some(node => node.primPath.endsWith('/Box'))));
      console.log(`PASS root variant recomposition (${worker ? 'worker' : 'main'})`);
    } finally { await page.close(); }
  }
  for (const worker of [false, true]) {
    const page = await browser.newPage();
    try {
      await page.goto(process.env.VIEWER_TEST_URL || 'http://127.0.0.1:4175/usd-viewer.html', {waitUntil:'networkidle2'});
      await page.$eval('#worker-load', (element, enabled) => { element.checked = enabled; }, worker);
      await page.evaluate(([root, box, ball]) => {
        const files = [new File([root], 'root.usda'), new File([box], 'box.usda'), new File([ball], 'ball.usda')];
        return window.__usdViewer.loadFolder(files);
      }, [referenced, dependency('Box'), dependency('Ball')]);
      assert.match(await page.$eval('#status', e => e.textContent), /^Loaded/);
      await page.$eval('#variant-panel', e => { e.open = true; });
      await page.click('#discover-variants');
      await page.waitForFunction(() => !document.querySelector('#discover-variants').disabled, {timeout:30000});
      assert.ok(await page.$('#variant-options select'), await page.$eval('#variant-options', e => e.textContent));
      await page.select('#variant-options select', 'ball');
      await page.waitForFunction(() => window.__usdViewer.state.record?.layer?.nodes.some(node => node.primPath.endsWith('/Ball')), {timeout:90000});
      console.log(`PASS referenced variant recomposition (${worker ? 'worker' : 'main'})`);
    } finally { await page.close(); }
  }
  for (const worker of [false, true]) {
    const page = await browser.newPage();
    try {
      await page.goto(process.env.VIEWER_TEST_URL || 'http://127.0.0.1:4175/usd-viewer.html', {waitUntil:'networkidle2'});
      await page.$eval('#worker-load', (element, enabled) => { element.checked = enabled; }, worker);
      await page.evaluate(url => window.__usdViewer.loadURL(url), `http://127.0.0.1:${server.address().port}/root.usda`);
      assert.match(await page.$eval('#status', e => e.textContent), /^Loaded/);
      await page.$eval('#variant-panel', e => { e.open = true; });
      await page.click('#discover-variants');
      await page.waitForFunction(() => !document.querySelector('#discover-variants').disabled, {timeout:30000});
      assert.ok(await page.$('#variant-options select'), await page.$eval('#variant-options', e => e.textContent));
      await page.select('#variant-options select', 'ball');
      await page.waitForFunction(() => window.__usdViewer.state.record?.layer?.nodes.some(node => node.primPath.endsWith('/Ball')), {timeout:90000});
      console.log(`PASS HTTP referenced variant recomposition (${worker ? 'worker' : 'main'})`);
    } finally { await page.close(); }
  }
  for (const worker of [false, true]) {
    const page = await browser.newPage();
    try {
      await page.goto(process.env.VIEWER_TEST_URL || 'http://127.0.0.1:4175/usd-viewer.html', {waitUntil:'networkidle2'});
      await page.$eval('#worker-load', (element, enabled) => { element.checked = enabled; }, worker);
      await page.evaluate(url => window.__usdViewer.loadURL(url), `http://127.0.0.1:${server.address().port}/nested-root.usda`);
      assert.match(await page.$eval('#status', e => e.textContent), /^Loaded/);
      await page.$eval('#variant-panel', e => { e.open = true; }); await page.click('#discover-variants');
      await page.waitForSelector('#variant-options select', {timeout:30000});
      assert.equal(await page.$eval('#variant-options select', e => e.dataset.variantKey), '/Root/Choice{shape}');
      await page.select('#variant-options select', 'ball');
      await page.waitForFunction(() => window.__usdViewer.state.record?.layer?.nodes.some(node => node.primPath.endsWith('/Ball')), {timeout:90000});
      console.log(`PASS referenced-layer variant namespace (${worker ? 'worker' : 'main'})`);
    } finally { await page.close(); }
  }
  {
    const page = await browser.newPage();
    try {
      await page.goto(process.env.VIEWER_TEST_URL || 'http://127.0.0.1:4175/usd-viewer.html', {waitUntil:'networkidle2'});
      const nested = await readFile('../../tests/usda/feat-nested-variantset.usda', 'utf8');
      await page.evaluate(text => window.__usdViewer.loadFile(new File([text], 'nested-variant.usda')), nested);
      assert.match(await page.$eval('#status', e => e.textContent), /^Loaded/);
      await page.$eval('#variant-panel', e => { e.open = true; }); await page.click('#discover-variants');
      await page.waitForSelector('#variant-options select', {timeout:30000});
      const keys = await page.$$eval('#variant-options select', elements => elements.map(element => element.dataset.variantKey));
      assert.ok(keys.includes('/root{geo}') && keys.includes('/root{geo_vis}'), `nested sets missing: ${keys}`);
      console.log('PASS nested variant discovery');
    } finally { await page.close(); }
  }
} finally { await browser.close(); await new Promise(resolve => server.close(resolve)); }
