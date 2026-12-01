// Diagnostic comparison of loading responsiveness, not a timing gate.
import puppeteer from 'puppeteer';
import {readFile} from 'node:fs/promises';
const base = process.env.VIEWER_TEST_URL || 'http://127.0.0.1:4175/';
const asset = process.env.VIEWER_WORKER_ASSET || 'full_assets/CarbonFrameBike/CarbonFrameBike.usdz';
const extraArgs = process.env.VIEWER_BENCH_CHROME_ARGS ? JSON.parse(process.env.VIEWER_BENCH_CHROME_ARGS) : ['--enable-unsafe-swiftshader'];
// Linux-only process-tree RSS estimate. Shared pages may be counted more than
// once; this is useful for comparing runs, not an exact unique-memory total.
async function processTreeRss(pid, seen = new Set()) {
  if (!pid || seen.has(pid)) return 0;
  seen.add(pid);
  try {
    const [status, children] = await Promise.all([
      readFile(`/proc/${pid}/status`, 'utf8'), readFile(`/proc/${pid}/task/${pid}/children`, 'utf8')]);
    const rss = Number(/^VmRSS:\s+(\d+)\s+kB/m.exec(status)?.[1] || 0) * 1024;
    const descendants = await Promise.all(children.trim().split(/\s+/).filter(Boolean).map(value => processTreeRss(Number(value), seen)));
    return rss + descendants.reduce((sum, value) => sum + value, 0);
  } catch { return 0; }
}
for (const worker of [false, true]) {
  const browser = await puppeteer.launch({headless:true, protocolTimeout:300000, args:['--no-sandbox',...extraArgs]});
  try {
    const page = await browser.newPage();
    await page.goto(new URL(worker ? 'usd-viewer.html' : 'usd-viewer.html?main-thread', base).href, {waitUntil:'domcontentloaded', timeout:120000});
    await page.waitForFunction(() => !!window.__usdViewer, {timeout:120000});
    let peakRss = 0, pendingRss = Promise.resolve(), measuring = false;
    const sampleRss = () => {
      if (measuring) return;
      measuring = true;
      pendingRss = processTreeRss(browser.process()?.pid).then(value => { peakRss = Math.max(peakRss, value); }).finally(() => { measuring = false; });
    };
    sampleRss(); const rssTimer = setInterval(sampleRss, 100);
    let result;
    try { result = await page.evaluate(async url => {
      const samples = []; let last = performance.now(), phase = '';
      const timer = setInterval(() => { const now = performance.now(); samples.push({delay:now - last, phase}); last = now; phase = document.querySelector('#fetch-progress-label').textContent; }, 25);
      const start = performance.now();
      try {
        await window.__usdViewer.loadURL(url);
        while (!window.__usdViewer.lastFrame && /^Loaded/.test(document.querySelector('#status').textContent)) {
          if (performance.now() - start > 180000) throw Error('First frame timed out');
          await new Promise(resolve => setTimeout(resolve, 25));
        }
      }
      finally { clearInterval(timer); }
      const sorted = samples.slice().sort((a,b) => a.delay-b.delay);
      return {loadMs:performance.now() - start, longestTick:sorted.at(-1) || null,
        p95TickMs:sorted[Math.floor(sorted.length * .95)]?.delay || 0,
        mode:document.querySelector('#rendering-mode').textContent,
        firstFrame:window.__usdViewer.lastFrame,
        userAgent:navigator.userAgent,
        status:document.querySelector('#status').textContent,
        loadStages:document.querySelector('#load-timings').textContent, buildStages:document.querySelector('#build-timings').textContent};
    }, new URL(`__lightusd_assets/usd-wg/${asset}`, base).href); }
    finally { clearInterval(rssTimer); await pendingRss; }
    if (!/^Loaded/.test(result.status)) throw Error(result.status);
    console.log(JSON.stringify({asset, worker, peakProcessTreeRssBytes:peakRss || null, ...result}));
  } finally { await browser.close(); }
}
