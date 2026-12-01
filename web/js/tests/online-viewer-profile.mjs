// Connect to a locally launched or SSH-forwarded Chromium DevTools endpoint.
// Writes a Chrome trace and CPU profile for later inspection; does not modify the scene.
import fs from 'node:fs/promises';
import puppeteer from 'puppeteer';

const endpoint = process.env.VIEWER_PROFILE_BROWSER_URL || 'http://127.0.0.1:9224';
const base = process.env.VIEWER_TEST_URL || 'http://127.0.0.1:4175/';
const asset = process.env.VIEWER_PROFILE_ASSET || 'test_assets/USDZ/CesiumMan/CesiumMan.usdz';
const output = process.env.VIEWER_PROFILE_OUTPUT || '/tmp/lightusd-viewer-profile';
const browser = await puppeteer.connect({browserURL:endpoint, protocolTimeout:300000});
const page = await browser.newPage();
let cdp;
try {
  await page.setViewport({width:1280, height:800, deviceScaleFactor:1});
  await page.goto(new URL('usd-viewer.html?main-thread', base).href, {waitUntil:'networkidle2'});
  await page.waitForFunction(() => !!window.__usdViewer);
  await page.evaluate(() => window.__usdViewer.setProfiling(true));
  cdp = await page.createCDPSession();
  await cdp.send('Profiler.enable');
  await cdp.send('Profiler.start');
  await page.tracing.start({path:`${output}.trace.json`, categories:['devtools.timeline','blink.user_timing','disabled-by-default-devtools.timeline','v8','console']});
  await page.evaluate(url => window.__usdViewer.loadURL(url), new URL(`__lightusd_assets/usd-wg/${asset}`, base).href);
  const status = await page.$eval('#status', e => e.textContent);
  if (!/^Loaded/.test(status)) throw Error(status);
  await new Promise(resolve => setTimeout(resolve, 5000));
  await page.tracing.stop();
  const {profile} = await cdp.send('Profiler.stop');
  await fs.writeFile(`${output}.cpuprofile`, JSON.stringify(profile));
  const frames = new Map(profile.nodes.map(node => [node.id, node.callFrame]));
  const samples = new Map();
  for (let i = 0; i < (profile.samples || []).length; i++) {
    const frame = frames.get(profile.samples[i]);
    if (!frame) continue;
    const key = JSON.stringify([frame.functionName || '(anonymous)', frame.url, frame.lineNumber]);
    samples.set(key, (samples.get(key) || 0) + (profile.timeDeltas?.[i] || 0));
  }
  const cpuHotspots = [...samples].sort((a,b) => b[1] - a[1]).slice(0,30).map(([key, microseconds]) => {
    const [name,url,line] = JSON.parse(key);
    return {name, url, line:line + 1, sampledMs:microseconds / 1000};
  });
  const info = await page.evaluate(() => {
    const v = window.__usdViewer, gl = v.renderer.getContext(), debug = gl.getExtension('WEBGL_debug_renderer_info');
    if (gl.isContextLost()) throw Error('WebGL context lost');
    return {userAgent:navigator.userAgent, renderer:debug ? gl.getParameter(debug.UNMASKED_RENDERER_WEBGL) : gl.getParameter(gl.RENDERER),
      canvas:[v.renderer.domElement.width,v.renderer.domElement.height], draws:v.renderer.info.render.calls,
      triangles:v.renderer.info.render.triangles, clips:v.state.clips.length, timings:document.querySelector('#load-timings').textContent};
  });
  await fs.writeFile(`${output}.json`, JSON.stringify({asset,...info,cpuHotspots}, null, 2));
  console.log(JSON.stringify({asset, ...info, output}));
} finally {
  await page.close();
  browser.disconnect();
}
