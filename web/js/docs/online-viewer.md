# Online USD viewer

The online viewer composes USD/USDZ inputs and displays the resulting scene
with Three.js WebGL. It accepts a single file, a folder, or a URL. Referenced
assets must be present in the folder or accessible to the browser; remote
servers must allow cross-origin requests. The combined input and dependency
budget is 200 MiB on public hosts and 400 MiB on loopback, private IPv4, or
Tailscale IPv4 hosts. The default conversion limit is 512 MiB; large USDZ
packages loaded by file range use 1 GiB. Input budget is not a guarantee that a
scene fits in the conversion or browser memory budget.

The Performance panel lets you set the **process peak RSS target**, defaulting
to **640 MiB**. The target is saved in this browser and guides local large-scene
measurements; the viewer cannot read process RSS. Measure a Node.js CLI run
externally (for example, with `/usr/bin/time -v` in a fresh Node.js 26 process),
or monitor the browser process with the operating system. Changing the target
does not change the converter's memory budget or impose a browser memory cap.
The panel also shows the HTML/JS commit or source hash and a separate SHA-256
prefix for the copied WASM artifact set.

The **Scene tree** uses bounded composed prim path/type metadata, supplemented
by render-scene nodes, rather than the optimized draw hierarchy. Select a row or click the viewport, then use **Frame
selected** to frame it. Point-instance and multi-draw hits retain their source
identity. Selection does not change which branches are open. Prim details show
available transform, material, purpose, UV and texture information. Purpose
filters and hide/show are viewer display settings, not USD edits. Hiding a
selected point instance hides its instancer. Authored perspective
cameras can be copied into the interactive camera; this is a snapshot and
does not follow subsequent authored camera animation.
When a USD scene provides a usable DomeLight, **Use USD DomeLight environment**
selects its lighting and background. Turn it off to use the chosen viewer
environment preset. The preference is retained when another scene is loaded.
**Save PNG** captures the current viewport; **Save view** exports camera,
lighting and display settings as JSON alongside it.

Scenes with multiple animation clips play all clips together on load by default.
The **Play all clips together** toggle switches between concurrent playback and
the selected clip; the Play button label reflects the active mode. The selected
clip controls the timeline scrubber, and the toggle preference is saved in this
browser.

**Find variants** shows choices observed in the composed scene, including
referenced layers. Nested choices in unselected branches become available after
their parent is selected and the list is refreshed. Changing a selection
recomposes the original source and preserves the current resolver. The viewer
does not write variant choices back to the file. Older WASM modules fall back
to root-layer inspection.

The optional **Performance** panel shows load stages and CPU-side frame,
animation-mixer and render-submission timings, plus draw and triangle counts.
Render submission is not GPU execution time. The panel samples only when the
viewer already renders and does not keep an idle scene active. Pixel ratio and
shadow quality are adjustable immediately; texture decode concurrency applies
to the next load and is not a hard memory limit.
Multi-draw batching is opt-in; use **Reload** to apply its setting to the
current scene. Fewer draw calls do not guarantee faster frames on every GPU, so
compare the available timings. Per-object culling inside batches is separately
configurable: disabling it can reduce submission overhead but may render more
offscreen geometry.
Material deduplication is enabled by default for new loads; disable it in the
Performance panel and reload to compare behavior.
**Low-memory processing** is enabled by default. It streams root-layer input,
keeps package media deferred, and uses compact node records. Turn it off in the
Performance panel to compare loading behavior; this affects package and node
copying, not the converter memory limit. File-range USDZ loading still streams
its root layer when **Read file ranges** is selected.

**Offscreen rendering** runs by default when the browser supports WebGL in a
dedicated worker. The worker owns the canvas, USD conversion, textures, scene,
and rendering. The Performance panel shows the active mode. Open
`usd-viewer.html?main-thread` to compare against the compatibility renderer.
Replacing or clearing a scene during a load can restart the worker so the page
can interrupt synchronous WASM conversion.

Animated scenes initially frame the current pose. Use **Fit motion** or
press **A** to sample the full animation range and fit the camera and shadow
frustum to it. Sampling pauses scene updates and is reused on later requests.

For range-loaded packages, the viewer shows root-layer bytes read separately
from WASM parsing and conversion. Performance reports root read and native
time separately.

The authored DomeLight uses its packaged texture when available. Solid-color
domes default to a balanced preview that limits the peak light value. Clear
**Balance bright solid-color USD domes** to use full authored intensity and
exposure. The viewer presets include supplemental lights, which are disabled
when the authored dome is active.

The page keeps the progress clock running independently of the worker and
shows when the first full frame is being rendered. Multi-draw batching is
enabled by default where supported. The orbit preview uses cutouts for
eligible textured point instances in large static scenes. When the camera
settles, the viewer restores the original alpha blending. PNG exports also
use the original materials. Disable the orbit preview in Performance and
reload to retain blended materials during camera movement.

To run the browser smoke test, serve the demo production build and pass its
viewer URL to the test script. It uses the Puppeteer dependency in `web/js`.

```sh
LIGHTUSD_VIEWER_URL=http://localhost:4173/usd-viewer.html \
  node web/js/tests/online-viewer-offscreen.test.mjs
```

A headless Chrome measurement on a Radeon RX 9070 XT found that batching
reduced CarbonFrameBike draw calls from 332 to 185. CPU submission and GPU time
varied with batch culling and between runs.

A headless run on Windows with Edge and an RX 570 (ANGLE Direct3D 11)
also found identical initial images for the bike, chess set and CesiumMan.
For the bike, batching changed CPU submission from 2.32 to 2.46 ms and GPU
time from 1.45 to 2.30 ms. For the chess set, the corresponding values were
1.02 to 1.22 ms and 2.43 to 2.65 ms. These are single-run averages of ten
frames after warmup, not general performance guarantees.

For repeatable tests and diagnostic benchmarks, see
[the web regression procedure](regression.md#online-viewer-rendering). Run
hardware measurements only with the display and GPU procedure required by the
repository's test instructions; headless SwiftShader numbers are not GPU
performance measurements.

For the remote PC and Chrome setup, capture commands, and trace interpretation,
see [Remote browser profiling and debugging](../../docs/remote-browser-profiling.md).

For a single local USDZ, **Performance → Local USDZ loading** defaults to
**Auto**. Auto reads file ranges for archives of 64 MiB or larger. Choose
**Read file ranges** to try it on a smaller archive or **Read full file** to
use the buffered path. Range mode reads the ZIP directory and entry headers,
streams the root layer to WASM, and keeps texture entries backed by the file
until decode. Packages larger than 256 MiB get a 1 GiB converter budget in
range mode. That budget is separate from total process memory. URL loads,
file sets with sidecars, and variant recomposition use the buffered path.
