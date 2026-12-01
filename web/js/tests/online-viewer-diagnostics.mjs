import assert from 'node:assert/strict';
import puppeteer from 'puppeteer';
const viewerURL = worker => {
  const url = new URL(process.env.VIEWER_TEST_URL || 'http://127.0.0.1:4175/usd-viewer.html');
  if (!worker) url.searchParams.set('main-thread', '');
  return url.href;
};

const source = `#usda 1.0
def Xform "World" {
 def Shader "Texture" {
  uniform token info:id = "UsdUVTexture"
  asset inputs:file = @missing.png@
 }
 def Mesh "M" {
  point3f[] points = [(0,0,0), (1,0,0), (0,1,0)]
  int[] faceVertexCounts = [3]
  int[] faceVertexIndices = [0,1,2]
 }
}`;
const browser = await puppeteer.launch({headless:true, protocolTimeout:300000, args:['--no-sandbox','--enable-unsafe-swiftshader']});
try {
  for (const worker of [false, true]) {
    const page = await browser.newPage();
    try {
      await page.goto(viewerURL(worker));
      await page.evaluate(text => window.__usdViewer.loadFile(new File([text], 'missing-texture.usda')), source);
      assert.match(await page.$eval('#status', element => element.textContent), /^Loaded.*diagnostic/);
      assert.match(await page.$eval('#load-warnings', element => element.textContent), /Missing asset:.*missing\.png/);
      console.log(`PASS missing asset diagnostics (${worker ? 'worker' : 'main'})`);
    } finally { await page.close(); }
  }
} finally { await browser.close(); }
