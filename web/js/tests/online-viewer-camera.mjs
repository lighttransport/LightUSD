import assert from 'node:assert/strict';
import puppeteer from 'puppeteer';
const source = `#usda 1.0
(defaultPrim = "World")
def Xform "World" {
    def Camera "Shot" {
        float focalLength = 50
        float horizontalAperture = 36
        float verticalAperture = 24
        double3 xformOp:translate = (1, 2, 3)
        uniform token[] xformOpOrder = ["xformOp:translate"]
    }
    def Mesh "Triangle" {
        point3f[] points = [(0,0,0), (1,0,0), (0,1,0)]
        int[] faceVertexCounts = [3]
        int[] faceVertexIndices = [0,1,2]
    }
    def Mesh "Guide" {
        uniform token purpose = "guide"
        point3f[] points = [(0,0,0), (1,0,0), (0,1,0)]
        int[] faceVertexCounts = [3]
        int[] faceVertexIndices = [0,1,2]
    }
}`;
const browser = await puppeteer.launch({headless:true, args:['--no-sandbox','--enable-unsafe-swiftshader']});
try {
  const page = await browser.newPage();
  const viewerURL = new URL(process.env.VIEWER_TEST_URL || 'http://127.0.0.1:4175/usd-viewer.html');
  viewerURL.searchParams.set('main-thread', '');
  await page.goto(viewerURL.href, {waitUntil:'networkidle2'});
  await page.evaluate(text => window.__usdViewer.loadFile(new File([text], 'camera.usda')), source);
  assert.match(await page.$eval('#status', e => e.textContent), /^Loaded/);
  await page.$eval('#scene-panel', e => { e.open = true; });
  assert.equal(await page.$$eval('#authored-camera option', options => options.length), 2);
  await page.select('#authored-camera', '0');
  const pose = await page.evaluate(() => ({position:window.__usdViewer.camera.position.toArray(), fov:window.__usdViewer.camera.fov, status:document.querySelector('#status').textContent}));
  assert.ok(!pose.status.includes('unavailable'), pose.status);
  assert.deepEqual(pose.position.map(v => Math.round(v * 1000) / 1000), [1,2,3]);
  assert.ok(pose.fov > 1 && pose.fov < 179);
  const guideVisible = () => page.evaluate(() => { let result; window.__usdViewer.world.traverse(o => { if (o.userData?.usdMesh?.primPath?.endsWith('/Guide')) result = o.visible; }); return result; });
  assert.equal(await guideVisible(), false);
  await page.click('[data-purpose="guide"]'); assert.equal(await guideVisible(), true);
  await page.click('[data-purpose="guide"]'); assert.equal(await guideVisible(), false);
  console.log('PASS: authored camera survives pruning and supplies its view');
} finally { await browser.close(); }
