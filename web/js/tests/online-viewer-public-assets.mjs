// SPDX-License-Identifier: Apache-2.0
import assert from 'node:assert/strict';
import {createHash} from 'node:crypto';
import {mkdir, writeFile} from 'node:fs/promises';
import {fileURLToPath} from 'node:url';
import {join} from 'node:path';
import {PNG} from 'pngjs';
import puppeteer from 'puppeteer';
import {createServer} from 'vite';

const timeout = 180000;
const hardware = process.argv.includes('--hardware');
const outputDir = process.env.LIGHTUSD_REGRESSION_OUT;
assert.ok(process.env.LIGHTUSD_ASSETS_ROOT, 'Set LIGHTUSD_ASSETS_ROOT to a lightusd-assets checkout with its usd-wg/assets submodule initialized.');
if (outputDir) await mkdir(outputDir, {recursive:true});

const demoRoot = fileURLToPath(new URL('../../demo/', import.meta.url));
const server = await createServer({root:demoRoot, logLevel:'error', server:{host:'127.0.0.1', port:0, hmr:false}});
let browser;
const shaderBallRoot = '/standard_shader_ball_scene';
const shaderBallSurface = shaderBallRoot + '/shader_ball/material_surface';
const scenes = [
  {path:'CarbonFrameBike/CarbonFrameBike.usdz', textures:true, animated:true},
  {path:'OpenChessSet/chess_set.usda', textures:true},
  {path:'UsdCookie/UsdCookie.usdz', textures:true},
  {path:'ElephantWithMonochord/SoC-ElephantWithMonochord.usdc', textures:true},
  {path:'StandardShaderBall/standard_shader_ball_scene.usda'},
];

function expectImage(pixels, label) {
  const {width, height, data} = PNG.sync.read(Buffer.from(pixels));
  const colors = new Set();
  for (let y = 0; y < height; y += 8) {
    for (let x = 0; x < width; x += 8) {
      const i = (y * width + x) * 4;
      if (data[i+3]) colors.add((data[i] << 16) | (data[i+1] << 8) | data[i+2]);
    }
  }
  assert.ok(colors.size >= 8, `${label}: viewport is unexpectedly uniform`);
}

try {
  await server.listen();
  const base = new URL(`http://127.0.0.1:${server.httpServer.address().port}/`);
  const asset = path => new URL('/__lightusd_assets/usd-wg/full_assets/' + path, base).href;
  for (const {path} of scenes) {
    const response = await fetch(asset(path), {method:'HEAD'});
    assert.ok(response.ok, `${path}: local asset server returned HTTP ${response.status}`);
  }
  browser = await puppeteer.launch({
    headless:true,
    executablePath:process.env.PUPPETEER_EXECUTABLE_PATH,
    protocolTimeout:timeout + 30000,
    args:['--no-sandbox', '--disable-dev-shm-usage', '--use-gl=angle',
      ...(hardware
        ? ['--ignore-gpu-blocklist', ...(process.platform === 'linux' ? ['--use-angle=vulkan', '--enable-features=Vulkan'] : [])]
        : ['--use-angle=swiftshader', '--enable-unsafe-swiftshader'])],
  });
  const page = await browser.newPage();
  const errors = [];
  const rows = [];
  page.on('pageerror', error => errors.push(error.message));
  await page.setViewport({width:1100, height:760, deviceScaleFactor:1});
  await page.evaluateOnNewDocument(() => {
    const WorkerClass = window.Worker;
    window.publicAssetFrames = 0;
    window.Worker = class extends WorkerClass {
      constructor(url, options) {
        super(url, options);
        if (String(url).includes('viewer-render-worker')) {
          this.addEventListener('message', event => {
            const {data} = event;
            if (data.type === 'frame') window.publicAssetFrames++;
            if (data.type === 'error' || data.type === 'fatal') window.publicAssetWorkerError = data.message;
            if (data.type === 'ui' && data.operation === 'download' && data.args[1] === 'lightusd-view.png') {
              event.stopImmediatePropagation();
              window.publicAssetCapture = data.args[0];
            }
          });
        }
      }
    };
  });
  await page.goto(new URL('usd-viewer.html', base).href);
  await page.waitForFunction(() => document.getElementById('rendering-mode')?.textContent.startsWith('Offscreen rendering'));
  const worker = page.workers().find(target => target.url().includes('viewer-render-worker'));
  assert.ok(worker, 'Expected a rendering worker');
  const renderer = await worker.evaluate(() => {
    const gl = new OffscreenCanvas(1, 1).getContext('webgl2');
    const debug = gl?.getExtension('WEBGL_debug_renderer_info');
    const name = debug && gl.getParameter(debug.UNMASKED_RENDERER_WEBGL);
    gl?.getExtension('WEBGL_lose_context')?.loseContext();
    return name;
  });
  assert.ok(renderer, 'Missing WebGL2 renderer identity in the worker');
  if (hardware) assert.doesNotMatch(renderer, /swiftshader|llvmpipe|softpipe|software|basic render|warp/i,
    'Hardware mode requires an actual GPU renderer');
  console.log('Public asset viewer WebGL2 renderer:', renderer);

  await worker.evaluate(() => {
    const fetchAsset = self.fetch.bind(self);
    self.publicAssetFetches = [];
    self.fetch = async (...args) => {
      const response = await fetchAsset(...args);
      if (response.url.includes('/__lightusd_assets/')) {
        self.publicAssetFetches.push({url:response.url, status:response.status});
      }
      return response;
    };
  });

  async function renderCase(label, action, {textures, animated} = {}) {
    const previous = await page.evaluate(() => window.publicAssetFrames);
    const start = performance.now();
    await action();
    await page.waitForFunction(previous => {
      const status = document.getElementById('status').textContent;
      const progress = document.getElementById('fetch-progress');
      return window.publicAssetWorkerError || status.startsWith('Failed:') ||
        (window.publicAssetFrames > previous && status.startsWith('Loaded ') && getComputedStyle(progress).display === 'none');
    }, {timeout}, previous);
    const elapsedMs = Math.round(performance.now() - start);
    const scene = await page.evaluate(() => {
      const field = id => document.getElementById(id).textContent;
      return {
        status:field('status'), diagnostics:field('load-warnings'), timings:field('load-timings'),
        meshes:Number(field('stat-meshes')), materials:Number(field('stat-materials')),
        textures:Number(field('stat-textures')), clips:Number(field('stat-anims')),
        frame:window.__usdViewer.lastFrame, error:window.publicAssetWorkerError,
      };
    });
    assert.ifError(scene.error);
    assert.match(scene.status, /^Loaded /, `${label}: ${scene.status}`);
    assert.ok(scene.meshes > 0 && scene.materials > 0, `${label}: expected meshes and materials`);
    assert.ok(scene.frame?.calls > 0 && scene.frame?.triangles > 0, `${label}: expected rendered triangles`);
    assert.doesNotMatch(scene.diagnostics, /Missing asset:/, `${label}: ${scene.diagnostics}`);
    if (textures) assert.ok(scene.textures > 0, `${label}: expected texture records`);
    if (animated) assert.ok(scene.clips > 0, `${label}: expected animation clips`);
    assert.deepEqual(errors, [], `${label}: browser errors`);
    if (label.startsWith('StandardShaderBall')) {
      assert.ok(await inspectMaterialId(shaderBallSurface), 'Expected a material on the authored ShaderBall mesh');
      await page.$eval('#frame-selection', button => button.click());
      await page.$eval('#clear-selection', button => button.click());
    }
    await page.evaluate(() => {
      window.publicAssetCapture = null;
      document.getElementById('save-image').click();
    });
    await page.waitForFunction(() => window.publicAssetCapture instanceof Blob, {timeout});
    assert.doesNotMatch(await page.$eval('#status', field => field.textContent), /unavailable|Could not capture/i, label);
    const dataUrl = await page.evaluate(() => new Promise((resolve, reject) => {
      const reader = new FileReader();
      reader.onload = () => resolve(reader.result);
      reader.onerror = () => reject(reader.error);
      reader.readAsDataURL(window.publicAssetCapture);
    }));
    const image = Buffer.from(dataUrl.split(',')[1], 'base64');
    expectImage(image, label);
    if (outputDir) await writeFile(join(outputDir, label + '.png'), image);
    rows.push({label, elapsedMs, ...scene});
    console.log(`PASS ${label} (${elapsedMs} ms, ${scene.frame.triangles} triangles, ${scene.textures} textures)`);
    return createHash('sha256').update(image).digest('hex');
  }

  for (const scene of scenes) {
    const name = scene.path.split('/')[0];
    await renderCase(name, () => page.evaluate(url => window.__usdViewer.loadURL(url), asset(scene.path)), scene);
  }

  async function inspectMaterialId(path) {
    await page.$eval('#scene-filter', (input, path) => {
      input.value = path;
      input.dispatchEvent(new Event('input', {bubbles:true}));
    }, path);
    const prim = `[data-prim-path="${path}"]`;
    await page.waitForSelector(prim, {timeout});
    await page.$eval(prim, button => button.click());
    await page.waitForFunction(path =>
      document.getElementById('prim-details').textContent.startsWith(path + ' · '), {timeout}, path);
    return await page.$eval('#prim-details', detail => detail.textContent.match(/ · material (\d+)\b/)?.[1]);
  }
  const variant = set => {
    const path = set === 'material_model' ? shaderBallRoot + '/materials/examples' : shaderBallRoot;
    return `#variant-options select[data-variant-key="${path}{${set}}"]`;
  };
  await page.$eval('#variant-panel', panel => { panel.open = true; });
  await page.click('#discover-variants');
  for (const set of ['material_model', 'example_material']) {
    await page.waitForSelector(variant(set), {timeout});
  }
  const materials = await page.$$eval(variant('example_material') + ' option', options =>
    options.map(option => option.value).filter(name => name.startsWith('mtlx_')).sort());
  assert.deepEqual(materials, ['mtlx_bubblegum', 'mtlx_glass', 'mtlx_gold', 'mtlx_plastic']);
  const models = await page.$$eval(variant('material_model') + ' option', options => options.map(option => option.value).sort());
  assert.deepEqual(models, ['OpenPBRSurface', 'standard_surface']);
  for (const [model, suffix] of [['OpenPBRSurface', '_openpbr'], ['standard_surface', '']]) {
    if (await page.$eval(variant('material_model'), select => select.value) !== model) {
      await renderCase(`StandardShaderBall-${model}`, () => page.select(variant('material_model'), model));
    }
    const imageHashes = new Set();
    for (const selection of materials) {
      const look = selection.slice('mtlx_'.length);
      const hash = await renderCase(`StandardShaderBall-${look}${suffix}`,
        () => page.select(variant('example_material'), selection));
      assert.ok(!imageHashes.has(hash), `${model} ${look}: captured another look's image`);
      imageHashes.add(hash);
      const files = await worker.evaluate(() => self.publicAssetFetches);
      const expected = asset(`StandardShaderBall/example_materials/${look}${suffix}.mtlx`);
      assert.ok(files.some(file => file.url === expected && file.status === 200), `Expected local MaterialX layer ${look}${suffix}.mtlx`);
      const material = await inspectMaterialId(`${shaderBallRoot}/materials/examples/mtlx/${look}`);
      assert.ok(material, `Expected converted MaterialX material ${look}${suffix}`);
      assert.equal(await inspectMaterialId(shaderBallSurface), material, `Expected ShaderBall bound to ${look}${suffix}`);
    }
  }
  if (outputDir) {
    await writeFile(join(outputDir, 'results.json'), JSON.stringify({renderer, cases:rows}, null, 2) + '\n');
  }
} finally {
  await browser?.close();
  await server.close();
}
