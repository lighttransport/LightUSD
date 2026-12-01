# Online USD viewer

The online viewer composes USD/USDZ inputs and displays the resulting scene
with Three.js WebGL. It accepts a single file, a folder, or a URL. Referenced
assets must be present in the folder or accessible to the browser; remote
servers must allow cross-origin requests. The combined input and dependency
budget is 200 MiB on public hosts and 400 MiB on loopback, private IPv4, or
Tailscale IPv4 hosts. The default conversion limit is 512 MiB; large USDZ
packages loaded by file range use 1 GiB. Input budget is not a guarantee that a
scene fits in the conversion or browser memory budget.

Use **640 MiB process peak RSS** as the default target for local large-scene
viewer load measurements with Node.js 26 and file-backed USDZ input. Measure a
fresh process (for example, with `/usr/bin/time -v`) so the result is comparable
to the recorded regression runs. This is a performance target, not a process or
browser memory cap. Keep it separate from the converter's memory budget, which
can be raised for large range-loaded packages.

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

**Load in worker** is an experimental opt-in. It moves composition and
conversion to a dedicated worker, transfers owned scene arrays and texture
bytes, and terminates the worker when the load is cancelled. The normal path
remains available if a browser or scene exposes a worker-specific issue. A
worker may use more peak memory, since the root input is copied for transfer
and the browser holds a separate WASM instance.

One headless Chrome measurement on a Radeon RX 9070 XT illustrates these
tradeoffs; it is not a cross-device benchmark. For CarbonFrameBike, batching
reduced draw calls from 332 to 185, but CPU submission and GPU time varied
with batch culling and between runs. In a separate load measurement, the
worker reduced the longest observed main-thread scheduling delay from about
781 ms to 227 ms, while interactive load time increased from 4.8 s to 8.2 s.
Estimated aggregate process RSS rose from 1.15 GB to 1.21 GB; that estimate
can count shared memory more than once. Test your own scenes and device before
enabling either option.

A second headless run on Windows with Edge and an RX 570 (ANGLE Direct3D 11)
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
