# Remote browser profiling and debugging

Use this procedure to inspect the online viewer on a different machine and
capture evidence that another developer or an LLM can analyze. The browser
runs on the target GPU; the Vite server and Puppeteer controller run on the
local machine. The DevTools connection travels through an SSH tunnel. This
procedure was exercised with headless Windows Chrome and an RX 570; verify the
actual renderer on every machine rather than assuming that Chrome used the GPU.
Machine-specific addresses, accounts, executable locations, and asset checkout
paths belong in the ignored repository-root `.local/host-info.md`.

## Start the viewer and remote Chrome

1. Prepare the local WASM and JavaScript dependencies as described in
   [the regression procedure](../js/docs/regression.md). From `web/demo`, serve
   the local asset checkout at a port reachable by the remote machine:

   ```sh
   LIGHTUSD_ASSETS_ROOT=/path/to/lightusd-assets npx vite --host 0.0.0.0 --port 4186 --strictPort
   ```

   Use a trusted network or bind to the desired reachable interface. The
   `__lightusd_assets/usd-wg/` URL is available only when the local asset root
   is configured. If the remote machine cannot reach the server, check its
   address and firewall before investigating the viewer.

2. On the Windows machine, start a **separate headless** Chrome instance with a
   temporary user-data directory. Substitute the installed Chrome path; do not
   reuse an existing browser profile. Keep the session that launched it open if
   the remote SSH server terminates child processes on disconnect:

   ```powershell
   & 'C:\path\to\chrome.exe' --headless=new --remote-debugging-port=9225 `
     --user-data-dir="$env:TEMP\lightusd-chrome-profile" --enable-gpu `
     --use-angle=d3d11 --no-first-run about:blank
   ```

   The DevTools endpoint is a browser-control interface. Keep it bound to the
   remote machine's loopback and do not expose it publicly. From the controller,
   forward it over SSH in a separate terminal:

   ```sh
   ssh -N -L 127.0.0.1:9225:127.0.0.1:9225 USER@REMOTE_HOST
   ```

3. Check `http://127.0.0.1:9225/json/version` on the controller. In the remote
   page, inspect the `WEBGL_debug_renderer_info` renderer string and confirm
   that the context is not lost. The capture script also records both the
   browser user agent and renderer. If it reports SwiftShader or a different
   adapter, investigate the driver/browser flags before comparing timings.

For Linux hardware or a real display, follow the repository's display and GPU
rules in [AGENTS.md](../../AGENTS.md) and the existing
[headless hardware browser guide](../js/docs/headless-hw-browser.md). Do not
use the developer's real display without consent. Hardware availability, Chrome
flags, and graphics APIs vary; do not assume the Windows D3D11 flags apply on
other systems.

## Capture and inspect

From `web/js`, with its Puppeteer dependency installed, run:

```sh
VIEWER_TEST_URL=http://SERVER_REACHABLE_FROM_REMOTE:4186/ \
VIEWER_PROFILE_BROWSER_URL=http://127.0.0.1:9225 \
VIEWER_PROFILE_ASSET=full_assets/CarbonFrameBike/CarbonFrameBike.usdz \
VIEWER_PROFILE_OUTPUT=/tmp/lightusd-profile \
node tests/online-viewer-profile.mjs
```

The controller connects to the existing remote browser, opens and closes its
own page, and writes a Chrome trace (`.trace.json`), a DevTools CPU profile
(`.cpuprofile`), and a summary (`.json`) locally. The summary records the
asset, user agent, WebGL renderer, canvas size, draw and triangle counts,
load stages, and sampled CPU hotspots. The script reports errors on a failed
load or lost WebGL context. It does not close the remote browser.

Open the trace in Chrome DevTools Performance and the CPU profile in the
Profiler tools. `window.__usdViewer.setProfiling(true)` enables timestamp
markers named `LightUSD: load …`, `frame start`, `render submitted`, and
`frame end`; frame markers occur every 30 frames to reduce overhead. Disable
with `setProfiling(false)`. Loading spans include composition, conversion,
scene construction, and texture work. The frame markers surround the viewer's
CPU work and render submission: they do not measure completed GPU execution.
Use the GPU timer-query benchmark in the
[regression procedure](../js/docs/regression.md#online-viewer-rendering) when
available, and report unavailable/disjoint queries explicitly.

For an assistant-led investigation, provide the JSON summary and CPU profile,
and the trace when necessary. First identify whether the expensive work is in
load, animation, rendering submission, or another phase; inspect call stacks
and source maps before proposing a change. Compare before and after with the
same asset, browser, viewport, hardware, renderer settings, warmup, and sample
duration. Run visual and animation regressions alongside timings. Tracing and
instrumentation add overhead; a single capture is evidence for investigation,
not a performance guarantee. Captures can contain asset URLs or local paths;
review them before sharing or committing them.

Close the temporary browser, SSH tunnel, and server when finished. Do not stop
an existing user browser or server. Local traces and screenshots are generated
artifacts and should stay outside the repository.

## Planned timing markers

Extend the existing opt-in `setProfiling(true)` timeline markers and the
profile runner to record the UI thread, render worker, and GPU separately.

- Add paired User Timing spans per load generation for root I/O, native
  conversion, mesh and animation copying, Three.js scene construction,
  animation binding, current-pose bounds, textures, and first scene submit.
  Record full-motion sampling as a separate span with clip and pose counts.
- Include worker CPU samples in the exported profile. Keep page long tasks
  and worker render submission separate, and use GPU timer queries where
  available. Treat compositor presentation as a separate measurement.
- Export durations and scene counts in the JSON summary. Cap frame sampling
  and keep asset names, paths, and texture URLs out of marker labels.
  Regression checks should verify that first-frame submission precedes any
  optional motion bounds span.
