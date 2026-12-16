// SPDX-License-Identifier: Apache-2.0
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { fileURLToPath } from 'node:url';
import { createServer, preview } from 'vite';
import puppeteer from 'puppeteer';

const demo = fileURLToPath(new URL('../../demo/', import.meta.url));
const production = process.argv.includes('--production');
const live = process.argv.includes('--live');
const options = { root: demo, configFile: `${demo}vite.config.js`,
  build: { outDir: process.env.SIMREADY_DEMO_DIST || 'dist' },
  server: { host: '127.0.0.1', port: 0 }, preview: { host: '127.0.0.1', port: 0 } };
const server = production ? await preview(options) : await createServer(options);
if (!production) await server.listen();

const hub = 'https://huggingface.co/api/datasets/nvidia/simready-assets/tree/main';
const media = 'https://nvidia-simready-central.hf.space/library_media/usdsearch-dev/';
const texture = readFileSync(new URL('../../../examples/lmetalview/tests/textures/bc1_color.ktx2', import.meta.url));
const names = ['box_cube_a06', 'appliance_dishwasher_a01', 'slow_preview_a01'];
const ids = ['1111111111111111', '2222222222222222', '3333333333333333'];
const manifest = { assets: Object.fromEntries(names.map((name, index) => [
  `https://huggingface.co/datasets/nvidia/simready-assets/blob/${'a'.repeat(40)}/${name}/root.usd`,
  { id: ids[index], still: index < 2 ? { files: { tile: 'still_tile.png' } } : undefined,
    drop: { meta: { mass_kg: 1 } }, usd: { profile: 'simready-web-usd/1', ktx2: { tier1: index === 0 ? ['usd/tex/fixture.ktx2'] : [] }, files:
    { asset: 'usd/asset.usdc', colliders: 'usd/colliders.usdc', articulation: 'usd/articulation.json', hd: 'usd/hd.usdc' } } },
])) };
const mesh = `
    uniform token subdivisionScheme = "none"
    point3f[] points = [(-0.2,0,-0.2),(0.2,0,-0.2),(0,0,0.2),(0,0.35,0)]
    int[] faceVertexCounts = [3,3,3,3]
    int[] faceVertexIndices = [0,1,2,0,3,1,1,3,2,2,3,0]
`;
const body = (id, x = 0, material = 'Look') => `
        def Xform "${id}" (prepend apiSchemas = ["PhysicsRigidBodyAPI"]) {
            double3 xformOp:translate = (${x},0,0)
            uniform token[] xformOpOrder = ["xformOp:translate"]
            def Mesh "visual" {
                rel material:binding = </Asset/${material}>
                texCoord2f[] primvars:st = [(0,0),(1,0),(0,1),(1,1)] (interpolation = "vertex")
                ${mesh}
            }
        }`;
const usd = articulated => `#usda 1.0
(
    defaultPrim = "Asset"
    upAxis = "Y"
    metersPerUnit = 1
)
def Xform "Asset" {
    def Material "Look" {
        token outputs:surface.connect = </Asset/Look/Surface.outputs:surface>
        token outputs:mtlx:surface.connect = </Asset/Look/OpenPBR.outputs:out>
        def Shader "OpenPBR" {
            uniform token info:id = "ND_open_pbr_surface_surfaceshader"
            float inputs:transmission_weight = 0
            token outputs:out
        }
        def Shader "Surface" {
            uniform token info:id = "UsdPreviewSurface"
            color3f inputs:diffuseColor.connect = </Asset/Look/Map.outputs:rgb>
            token outputs:surface
        }
        def Shader "Map" {
            uniform token info:id = "UsdUVTexture"
            asset inputs:file = @./tex/fixture.ktx2@
            token inputs:sourceColorSpace = "sRGB"
            float3 outputs:rgb
        }
    }
    def Material "Glass" {
        token outputs:surface.connect = </Asset/Glass/Surface.outputs:surface>
        token outputs:mtlx:surface.connect = </Asset/Glass/OpenPBR.outputs:out>
        def Shader "Surface" {
            uniform token info:id = "UsdPreviewSurface"
            float inputs:opacity = 1
            token outputs:surface
        }
        def Shader "OpenPBR" {
            uniform token info:id = "ND_open_pbr_surface_surfaceshader"
            float inputs:geometry_opacity = 1
            float inputs:specular_roughness = 0
            float inputs:transmission_weight = 1
            token outputs:out
        }
    }
    def Scope "Bodies" (prepend payload = @colliders.usdc@</Bodies>) {
        ${body('b00')}${articulated ? body('b01', 0.5, 'Glass') + body('b02', 1) : ''}
    }
}
`;
const collider = `#usda 1.0
def Scope "Bodies" {
    over "b00" {
        def Mesh "collider" (prepend apiSchemas = ["PhysicsCollisionAPI", "PhysicsMeshCollisionAPI"]) {
            uniform token purpose = "guide"
            uniform token physics:approximation = "convexHull"
            ${mesh}
        }
    }
}`;
const articulation = { version: 1, frame: 'gltf', units: { length: 'm', angle: 'deg' },
  tree: [{ joint: 'j00', parent: 'b00', child: 'b01' }, { joint: 'j01', parent: 'b01', child: 'b02' }],
  joints: [
    { id: 'j00', label: 'Door', type: 'revolute', body0: 'b00', body1: 'b01', axis: [0, 1, 0],
      pivot: [0, 0, 0], lower: 0, upper: 90, home: 0, rest: 0 },
    { id: 'j01', label: 'Tray', type: 'prismatic', body0: 'b01', body1: 'b02', axis: [1, 0, 0],
      pivot: [0.5, 0, 0], lower: 0, upper: 0.5, home: 0, rest: 0 },
  ] };
let browser;
try {
  const executablePath = process.env.CHROME_PATH || process.env.PUPPETEER_EXECUTABLE_PATH;
  browser = await puppeteer.launch({ headless: true, executablePath,
    args: ['--no-sandbox', '--disable-dev-shm-usage', '--enable-unsafe-swiftshader'] });
  const page = await browser.newPage();
  await page.evaluateOnNewDocument(() => {
    window.__THREE_DEVTOOLS__ = new EventTarget();
    window.__THREE_DEVTOOLS__.addEventListener('observe', ({ detail }) => {
      if (detail.isScene && !window.simReadyTestScene) window.simReadyTestScene = detail;
    });
  });
  const errors = [], requests = [];
  let failed = false;
  const slow = Promise.withResolvers();
  page.on('pageerror', error => errors.push(error.message));
  if (process.env.SIMREADY_TEST_DEBUG) page.on('console', message => console.log(message.text().slice(0, 1600)));
  page.on('request', request => requests.push(request.url()));
  if (!live) {
    await page.setRequestInterception(true);
    page.on('request', async request => {
      const url = new URL(request.url());
      const headers = { 'access-control-allow-origin': '*', 'access-control-expose-headers': 'Link' };
      const json = (data, extra = {}) => request.respond({ status: 200,
        contentType: 'application/json', headers: { ...headers, ...extra }, body: JSON.stringify(data) });
      const bytes = body => request.respond({ status: 200, headers, contentType: 'application/octet-stream', body });
      try {
        if (url.href.startsWith(hub)) {
          const paths = url.searchParams.has('cursor') ? names.slice(1) : names.slice(0, 1);
          return await json(paths.map(path => ({ path, type: 'directory' })),
            url.searchParams.has('cursor') ? {} : { link: `<${hub}?cursor=two>; rel="next"` });
        }
        if (!url.href.startsWith(media)) return await request.continue();
        if (url.pathname.endsWith('manifest.json')) return await json(manifest);
        if (url.pathname.endsWith('/still_tile.png')) {
          if (!url.pathname.includes(ids[0])) return await request.respond({ status: 404, headers });
          const png = 'iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+jRyoAAAAASUVORK5CYII=';
          return await request.respond({ status: 200, contentType: 'image/png', headers, body: Buffer.from(png, 'base64') });
        }
        if (url.pathname.endsWith('/tex/fixture.ktx2')) return await bytes(texture);
        const [id, , file] = url.href.slice(media.length).split('/');
        if (file === 'colliders.usdc') return await bytes(collider);
        if (file === 'articulation.json') return await json(id === ids[1] ? articulation : {});
        if (file === 'asset.usdc' && id === ids[2]) {
          slow.resolve(request);
          return;
        }
        if (file === 'asset.usdc' && id === ids[0] && !failed) {
          failed = true;
          return await request.respond({ status: 503, headers });
        }
        if (file === 'asset.usdc') return await bytes(usd(id === ids[1]));
        return await request.abort();
      } catch (error) { errors.push(error.message); }
    });
  }
  const base = `http://127.0.0.1:${server.httpServer.address().port}`;
  await page.goto(`${base}/simready-physics.html`);
  const timeout = { timeout: live ? 90000 : 25000 };
  const ready = async () => {
    try {
      await page.waitForFunction(() => document.querySelector('#asset-status').textContent === 'Lightweight USD loaded.', timeout);
    } catch (error) {
      const status = await page.$eval('#asset-status', element => element.textContent);
      const catalog = await page.$eval('#catalog-status', element => element.textContent);
      throw new Error(`${status} (${catalog})`, { cause: error });
    }
  };
  if (!live) {
    await page.waitForSelector('#retry-asset:not([hidden])', timeout);
    await page.click('#retry-asset');
  }
  await ready();
  if (live) await page.type('#asset-search', 'box_cube_a06');
  await page.waitForFunction(() => [...document.querySelectorAll('#asset-list button')]
    .some(button => button.textContent === 'box_cube_a06' && button.querySelector('img')?.naturalWidth > 0), timeout);
  if (!live) {
    await page.waitForFunction(() => {
      const rows = [...document.querySelectorAll('#asset-list button')];
      return ['appliance_dishwasher_a01', 'slow_preview_a01'].every(name => {
        const row = rows.find(button => button.textContent === name);
        return row?.querySelector('.asset-thumbnail') && !row.querySelector('img');
      });
    }, timeout);
  }
  await page.waitForSelector('#drop-panel:not([hidden])', timeout);
  const canvas = await page.$('#viewport canvas');
  const shot = () => canvas.screenshot();
  const materials = () => page.evaluate(() => {
    const result = {};
    window.simReadyTestScene.traverse(object => {
      if (!object.isMesh) return;
      for (const material of [object.material].flat()) {
        const path = material.userData.coreMaterial?.primPath;
        if (path) result[path] = {
          shader: material.userData.rawData?.shaderType,
          transmission: material.transmission,
          opacity: material.opacity,
          transparent: material.transparent,
        };
      }
    });
    return result;
  });
  await page.waitForFunction(count =>
    Number(document.querySelector('#asset-status').dataset.texturesLoaded) >= count, timeout, live ? 3 : 1);
  const withoutColliders = await shot();
  await page.click('#colliders');
  assert.equal(await page.$eval('#colliders', element => element.checked), true);
  assert.notDeepEqual(await shot(), withoutColliders);
  await page.click('#play-drop');
  await page.waitForSelector('#drop-time[data-contact="true"]', timeout);
  await page.click('#play-drop');
  const paused = await page.$eval('#drop-time', element => element.textContent);
  await page.evaluate(() => new Promise(resolve => requestAnimationFrame(() => requestAnimationFrame(resolve))));
  assert.equal(await page.$eval('#drop-time', element => element.textContent), paused);
  await page.click('#reset-drop');
  assert.equal(await page.$eval('#drop-time', element => element.textContent), '0.00 s');

  if (!live) {
    await page.type('#asset-search', 'slow_preview');
    await Promise.all([
      page.waitForRequest(request => request.url().includes(`${ids[2]}/usd/asset.usdc`), timeout),
      page.click('#asset-list button'),
    ]);
  }
  await page.click('#example-joints');
  await ready();
  if (!live) await (await slow.promise).abort().catch(() => {});
  if (!live) {
    const rendered = await materials();
    assert.deepEqual(rendered['/Asset/Glass'],
      { shader: 'OpenPBR', transmission: 1, opacity: 1, transparent: false });
    assert.deepEqual(rendered['/Asset/Look'],
      { shader: 'PreviewSurface', transmission: 0, opacity: 1, transparent: false });
  }
  if (live) await page.waitForFunction(() =>
    Number(document.querySelector('#asset-status').dataset.texturesLoaded) >= 3, timeout);
  const restPose = await shot();
  const sliders = await page.$$('#joint-controls input[type="range"]');
  assert.ok(sliders.length >= 2);
  for (const slider of [sliders[0], sliders[live ? 2 : 1]]) {
    assert.equal(await slider.evaluate(element => {
      element.value = element.max;
      element.dispatchEvent(new Event('input'));
      return element.nextElementSibling.textContent;
    }).then(text => /^(90\.0 °|0\.290 m|0\.500 m)/.test(text)), true);
  }
  assert.notDeepEqual(await shot(), restPose);
  await page.click('#reset-joints');
  assert.equal(await sliders[0].evaluate(element => element.value), '0');
  assert.ok(!requests.some(url => url.startsWith(media) && /hd\.usdc/.test(url)));
  if (live) {
    await page.click('#asset-search', { clickCount: 3 });
    await page.type('#asset-search', 'accessory_eyeglasses_a01');
    await page.waitForFunction(() => document.querySelector('#asset-list button')?.textContent ===
      'accessory_eyeglasses_a01', timeout);
    await page.click('#asset-list button');
    await ready();
    const rendered = await materials();
    assert.deepEqual(rendered['/Asset/Looks/lo/M002'],
      { shader: 'OpenPBR', transmission: 1, opacity: 1, transparent: false });
    assert.ok(Object.values(rendered).some(material => material.shader === 'PreviewSurface'));
  }
  if (!production || process.argv.includes('--full')) {
    await page.goto(`${base}/usd-physics.html`);
    await page.waitForFunction(() => document.querySelector('#status')?.textContent.startsWith('Simulating.'), timeout);
  }
  assert.ok(requests.some(url => url.startsWith(media) && url.endsWith('.ktx2')));
  assert.deepEqual(errors, []);
  console.log(`PASS SimReady physics (${live ? 'live assets' : 'mocked REST'})`);
} finally {
  await browser?.close();
  await server.close();
}
