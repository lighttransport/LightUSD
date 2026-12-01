// SPDX-License-Identifier: Apache-2.0
import assert from 'node:assert/strict';
import {spawnSync} from 'node:child_process';
import {mkdir, writeFile} from 'node:fs/promises';
import path from 'node:path';
import {fileURLToPath} from 'node:url';
import {createServer, preview} from 'vite';
import puppeteer from 'puppeteer';
import {PNG} from 'pngjs';

const demo = fileURLToPath(new URL('../../demo/', import.meta.url));
const args = process.argv.slice(2);
const hardware = args.includes('--hardware');
const modes = (process.env.LIGHTUSD_WEBGPU_MODE || 'raster,mutracer,lightrt').split(',');
const samples = Math.max(1, Math.min(256, Number.parseInt(process.env.LIGHTUSD_WEBGPU_SAMPLES || '4', 10) || 4));
const timeout = Math.max(1000, Number.parseInt(process.env.LIGHTUSD_WEBGPU_TIMEOUT || '150000', 10) || 150000);
const output = process.env.LIGHTUSD_WEBGPU_OUTPUT || path.resolve('.local/webgpu-viewer-chrome');
const server = process.env.LIGHTUSD_WEBGPU_URL ? null : process.env.LIGHTUSD_WEBGPU_DIST
  ? await preview({root: demo, build: {outDir: process.env.LIGHTUSD_WEBGPU_DIST}, preview: {host: '127.0.0.1', port: 0}})
  : await createServer({root: demo, server: {host: '127.0.0.1', port: 0}});
if (server?.listen) await server.listen();
const url = process.env.LIGHTUSD_WEBGPU_URL ?? `http://127.0.0.1:${server.httpServer.address().port}/webgpu-viewer.html`;
let browser, page;
const errors = [];
const results = [];
await mkdir(output, {recursive: true});
try {
  browser = process.env.LIGHTUSD_CHROME_CDP
    ? await puppeteer.connect({browserURL: process.env.LIGHTUSD_CHROME_CDP})
    : await puppeteer.launch({
      executablePath: process.env.CHROME_PATH || process.env.PUPPETEER_EXECUTABLE_PATH,
      headless: true,
      args: ['--no-sandbox', ...JSON.parse(process.env.LIGHTUSD_CHROME_ARGS || '[]'),
        ...(!hardware ? ['--enable-unsafe-webgpu', '--enable-unsafe-swiftshader', '--use-webgpu-adapter=swiftshader'] : [])],
    });
  page = await browser.newPage();
  page.on('pageerror', error => errors.push(error.message));
  page.on('console', message => {
    if (message.type() === 'error' || /validation error|device lost/i.test(message.text())) errors.push(message.text());
  });
  if (process.env.LIGHTUSD_USD_WG_REPO && process.env.LIGHTUSD_MATERIALX_REPO) {
    await page.setRequestInterception(true);
    page.on('request', request => {
      const resource = new URL(request.url());
      const raw = resource.hostname === 'raw.githubusercontent.com'
        && /^\/(usd-wg\/assets|AcademySoftwareFoundation\/MaterialX)\/([a-f0-9]{40})\/(.+)$/.exec(resource.pathname);
      const api = resource.hostname === 'api.github.com'
        && /^\/repos\/(usd-wg\/assets|AcademySoftwareFoundation\/MaterialX)\/contents\/(.+)$/.exec(resource.pathname);
      const headers = {'access-control-allow-origin': '*', 'access-control-allow-headers': 'accept,x-github-api-version'};
      if (!raw && !api) return void request.continue();
      if (request.method() === 'OPTIONS') return void request.respond({status: 204, headers});
      const [, project, revision, pathname] = raw || [null, api[1], resource.searchParams.get('ref'), api[2]];
      if (!/^[a-f0-9]{40}$/.test(revision)) return void request.continue();
      const repo = project === 'usd-wg/assets' ? process.env.LIGHTUSD_USD_WG_REPO : process.env.LIGHTUSD_MATERIALX_REPO;
      const result = spawnSync('git', ['-C', repo, 'show', `${revision}:${decodeURIComponent(pathname)}`], {maxBuffer: 64 * 1024 * 1024});
      void request.respond({status: result.status === 0 ? 200 : 404, headers, body: result.stdout});
    });
  }
  await page.setViewport({width: 900, height: 680});
  const viewerURL = new URL(url);
  viewerURL.searchParams.set('samples', String(samples));
  if (modes.length === 1) viewerURL.searchParams.set('backend', modes[0]);
  if (process.env.LIGHTUSD_WEBGPU_LOOK) viewerURL.searchParams.set('look', process.env.LIGHTUSD_WEBGPU_LOOK);
  await page.goto(viewerURL.href);
  async function waitForFrame(mode, revision) {
    await page.waitForFunction(({mode, revision, samples}) => {
      const status = window.__webgpuViewer;
      return status?.errors.length || status?.mode === mode && status.ready && status.frames > 0
        && (revision === undefined || status.revision >= revision)
        && (mode === 'raster' || status.samples >= samples);
    }, {timeout}, {mode, revision, samples});
  }
  async function capture(mode) {
    const encoded = await page.evaluate(() => window.__webgpuViewer.capture());
    const bytes = Buffer.from(encoded.split(',')[1], 'base64');
    const image = PNG.sync.read(bytes);
    let min = 255, max = 0;
    for (let i = 0; i < image.data.length; i += 4) {
      const value = (image.data[i] + image.data[i + 1] + image.data[i + 2]) / 3;
      min = Math.min(min, value);
      max = Math.max(max, value);
    }
    assert.ok(max - min > 10, `Blank ${mode} frame (range ${min}–${max})`);
    await writeFile(path.join(output, `${mode}.png`), bytes);
    return bytes;
  }
  for (const mode of modes) {
    if (await page.$eval('#backend', element => element.value) !== mode) await page.select('#backend', mode);
    await waitForFrame(mode);
    const result = await page.evaluate(() => ({
      ...window.__webgpuViewer,
      status: document.querySelector('#status').textContent,
      adapter: Object.fromEntries(['vendor', 'architecture', 'device', 'description', 'isFallbackAdapter'].map(key =>
        [key, window.__webgpuViewer.adapter?.[key]])),
      materials: [...document.querySelector('#material').options].map(option => option.text),
      diagnostics: [...document.querySelectorAll('#diagnostics li')].map(item => item.textContent),
    }));
    assert.deepEqual(result.errors, [], JSON.stringify(result, null, 2));
    if (hardware) {
      assert.equal(result.adapter.isFallbackAdapter, false);
      assert.ok(result.adapter.vendor && !/swiftshader|software|llvmpipe/i.test(JSON.stringify(result.adapter)));
    }
    results.push(result);
    assert.ok(result.materials.includes('/ShaderBallOpenPBR'), 'The shell must use the authored ShaderBall look');
    const startImage = await capture(mode);
    console.log(result.status);
    if (args.includes('--no-edits')) continue;
    const inputName = process.env.LIGHTUSD_WEBGPU_LOOK === 'glass' ? 'transmission_color' : 'base_color';
    const selector = `#parameters [data-input="${inputName}"]`;
    await page.waitForSelector(selector);
    await page.$eval(selector, input => {
      input.value = '.9, .08, .02';
      input.dispatchEvent(new Event('change', {bubbles: true}));
    });
    await waitForFrame(mode, result.revision + 1);
    const edited = await capture(`${mode}-edited`);
    assert.notDeepEqual(edited, startImage, `${mode} material edit must change the image`);
    await page.click('#reset-material');
    await waitForFrame(mode, result.revision + 2);
  }
  if (args.includes('--local-inputs')) {
    await page.select('#backend', 'raster');
    await page.evaluate(() => {
      const data = new DataTransfer();
      data.items.add(new File([
        '#usda 1.0\n( defaultPrim = "World" )\n'
        + 'def Xform "World" (\n references = @part.usda@</World>\n) {}',
      ], 'root.usda'));
      data.items.add(new File([
        '#usda 1.0\n( defaultPrim = "World" )\n'
        + 'def Xform "World" {\n def Mesh "Part" {\n'
        + '  uniform token subdivisionScheme = "none"\n'
        + '  point3f[] points = [(-1, -1, 0), (1, -1, 0), (0, 1, 0)]\n'
        + '  int[] faceVertexCounts = [3]\n  int[] faceVertexIndices = [0, 1, 2]\n}'
        + '}',
      ], 'part.usda'));
      const input = document.querySelector('#files');
      input.files = data.files;
      input.dispatchEvent(new Event('change', {bubbles: true}));
    });
    await waitForFrame('raster');
    assert.match(await page.$eval('#status', element => element.textContent), / · 1 triangles$/);
    await capture('local-sidecar');
  }
  assert.deepEqual(errors, []);
} finally {
  if (page) {
    const last = await page.evaluate(() => ({
      ...window.__webgpuViewer,
      status: document.querySelector('#status')?.textContent,
      diagnostics: [...document.querySelectorAll('#diagnostics li')].map(item => item.textContent),
    })).catch(() => null);
    await writeFile(path.join(output, 'report.json'), JSON.stringify({results, errors, last}, null, 2));
    await page.close().catch(() => {});
  }
  if (process.env.LIGHTUSD_CHROME_CDP) browser?.disconnect();
  else await browser?.close();
  await server?.close();
}
