// Diagnostic only: run under xctest for a headless baseline, or explicitly
// select a hardware browser/display according to the repository test policy.
import puppeteer from 'puppeteer';
const base = process.env.VIEWER_TEST_URL || 'http://127.0.0.1:4175/';
const assets = process.env.VIEWER_BENCH_ASSETS?.split(',') || [
  'full_assets/CarbonFrameBike/CarbonFrameBike.usdz',
  'full_assets/OpenChessSet/chess_set.usda',
  'test_assets/USDZ/CesiumMan/CesiumMan.usdz',
];
const extraArgs = process.env.VIEWER_BENCH_CHROME_ARGS ? JSON.parse(process.env.VIEWER_BENCH_CHROME_ARGS) : ['--enable-unsafe-swiftshader'];
for (const asset of assets) {
  const browser = await puppeteer.launch({headless:true, protocolTimeout:300000, executablePath:process.env.VIEWER_BENCH_CHROME || undefined, args:['--no-sandbox',...extraArgs]});
  try {
    const page = await browser.newPage();
    try {
      await page.setViewport({width:1280,height:800});
      await page.goto(new URL('usd-viewer.html', base).href, {waitUntil:'domcontentloaded', timeout:120000});
      await page.waitForFunction(() => !!window.__usdViewer, {timeout:120000});
      if (process.env.VIEWER_BENCH_BATCH === '1') await page.$eval('#multi-draw', element => { element.checked = true; });
      if (process.env.VIEWER_BENCH_WORKER === '1') await page.$eval('#worker-load', element => { element.checked = true; });
      const start = Date.now();
      await page.evaluate(url => window.__usdViewer.loadURL(url), new URL(`__lightusd_assets/usd-wg/${asset}`, base).href);
      const loadMs = Date.now() - start;
      const result = await page.evaluate(async () => {
        const v = window.__usdViewer;
        if (v.state.playing) document.querySelector('#play-btn').click();
        const gl = v.renderer.getContext(), ext = gl.getExtension('WEBGL_debug_renderer_info');
        if (gl.isContextLost()) throw Error('WebGL context was lost during benchmark');
        const rendererName = ext ? gl.getParameter(ext.UNMASKED_RENDERER_WEBGL) : gl.getParameter(gl.RENDERER);
        const mixerTimes = [], renderTimes = [];
        for (let i=0; i<25; i++) {
          const t = performance.now(); v.state.mixer?.update(1 / 60);
          if (v.state.mixer && v.state.shadowClipDirty?.[0] !== false) v.key.shadow.needsUpdate = true;
          const m = performance.now();
          v.renderer.render(v.world.parent, v.camera); const r = performance.now();
          if (i >= 5) { mixerTimes.push(m - t); renderTimes.push(r - m); }
        }
        // GPU timer queries are asynchronous and may be unavailable or
        // disjoint. Never infer GPU time from renderer.render() duration.
        const timer = gl.getExtension('EXT_disjoint_timer_query_webgl2');
        let gpuMs = null;
        if (timer) {
          const queries = [];
          for (let i=0; i<10; i++) {
            v.state.mixer?.update(1 / 60);
            if (v.state.mixer && v.state.shadowClipDirty?.[0] !== false) v.key.shadow.needsUpdate = true;
            const query = gl.createQuery(); gl.beginQuery(timer.TIME_ELAPSED_EXT, query);
            v.renderer.render(v.world.parent, v.camera); gl.endQuery(timer.TIME_ELAPSED_EXT); queries.push(query);
          }
          gl.flush();
          const deadline = performance.now() + 10000;
          while (performance.now() < deadline && !queries.every(query => gl.getQueryParameter(query, gl.QUERY_RESULT_AVAILABLE))) await new Promise(resolve => setTimeout(resolve, 20));
          if (!gl.getParameter(timer.GPU_DISJOINT_EXT) && queries.every(query => gl.getQueryParameter(query, gl.QUERY_RESULT_AVAILABLE))) {
            gpuMs = queries.reduce((sum, query) => sum + gl.getQueryParameter(query, gl.QUERY_RESULT), 0) / queries.length / 1e6;
          }
          for (const query of queries) gl.deleteQuery(query);
        }
        const avg = values => values.reduce((a,b) => a+b, 0) / values.length;
        return {renderer:rendererName, userAgent:navigator.userAgent, canvas:[v.renderer.domElement.width,v.renderer.domElement.height], mixerCpuMs:avg(mixerTimes), renderSubmissionCpuMs:avg(renderTimes),
          gpuMs,
          calls:v.renderer.info.render.calls, triangles:v.renderer.info.render.triangles, clips:v.state.clips.length,
          loadStages:document.querySelector('#load-timings').textContent, status:document.querySelector('#status').textContent};
      });
      if (!/^Loaded/.test(result.status)) throw Error(result.status);
      if (!result.renderer || result.calls < 1) throw Error('No active WebGL renderer or draw calls');
      console.log(JSON.stringify({asset, loadMs, ...result}));
    } finally { await page.close(); }
  } finally { await browser.close(); }
}
