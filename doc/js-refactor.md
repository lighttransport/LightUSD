# JS/WASM refactor (P0~P2) — work in progress

Branch: `js-refactor-p0-p2`. This note records what has landed and what is
still open. The work is **not ready to merge** yet.

## Landed

- **P0 MaterialX cleanup**: removed the legacy synchronous
  `convertOpenPBRToMeshPhysicalMaterial` / `applyNormalMapLegacy` paths; only
  the async, loaded-resource variants remain.
- **`lightusd_tydra` WASM module**: independently linked feature with its own
  heap. Compiles the render binding TUs and exposes the full
  `RenderStream` / `AssetStore` / `LayerDocument` / `FlattenSession` API plus a
  copy-in `convertToRenderScene(bytes)` bridge. Generated glue is kept in
  `web/js/src/lightusd/` for both wasm32 and wasm64.
- **RenderStream relocation (JS level)**: core's post-JS now ends with
  `web/render-delegate.js`, which resolves the render classes through
  `loadFeature('tydra')` and explicitly forwards `_lightusd_wasm_render_*`,
  `_asset_store_*` and `_flatten_*` C hooks to the feature module that owns
  the objects. `lightusd.js` contains only 2 `RenderStream` references (the
  delegate) versus 205 in `lightusd_tydra.js`; geometry/validator/exr modules
  contain none.
- **`core-api.js` split**: 8751 → ~2575 lines plus `render-api.js` (~6088)
  and `image-api.js`. Feature-module link flags are derived from a shared base
  so core-only post-JS files cannot leak into feature modules.
- **One canonical texture manager**: `TextureLoadingManager.js` owns the
  queue/dedup/concurrency/lifecycle; `RenderSceneUtils.js` and
  `LightUSDLoaderUtils.js` supply path-specific queue/decode hooks through a
  driver and both return instances of the *same* class (no subclasses). Cache
  keys unified in `TextureCacheKeys.js`.
- **`MeshBatching`** exported from the npm package and covered by tests.
- **Three-free `lightusd/core` entry**: `web/npm/core.js`, verified by a smoke
  fixture with no `three` installed.
- **True C++ ownership split**: render/flatten C exports moved from
  `binding-core-api.cc` into `binding-core-api-render.cc`; the shared handle
  table lives in `binding-core-slots.hh` so handles created by
  `lightusd_wasm_create` are visible to both TUs in a module. Core's object
  factory excludes render/flatten kinds via `LIGHTUSD_WASM_CORE_ONLY`;
  `lightusd.js` exports no `_lightusd_wasm_render_*` / `_flatten_*` symbols
  (tydra exports all of them).
- **Further TU splits**: `render-api.js` split into `render-api.js` +
  `render-api-core.js` at a boundary with a single shared decoder;
  `LightUSDLoaderUtils.js` now delegates its texture manager to
  `LightUSDLoaderTextureManager.js`; `LightUSDMaterialX.js` exports its
  self-contained node-graph optimizer from `LightUSDMaterialXOptimizer.js`;
  `binding-core.cc` split into a converter/factory TU plus
  `binding-core-flatten.{hh,cc}` (Tydra-only).
- **CMake**: `web/cmake/LightUSDWasm.cmake` helper with `EXCLUDE_FROM_ALL`,
  shared binding source lists for core and tydra, and correct `LINK_DEPENDS`
  for every post-JS file.
- **npm packaging**: staging/validation/build scripts and README updated for
  tydra, the core entry and MeshBatching.

## Verification performed

- `npm run test:node` (web/js): **67 passed / 0 failed** on wasm32 and wasm64.
- `core-features-browser.test.mjs`: PASS (both widths, main thread + Worker).
- npm `build:stage` / `validate` / `test`: **533 passed / 0 failed**.
- Native C++ build `[680/680]`, native `ctest` 109/109 (earlier in the series;
  no native code changed after that run).
- `git diff --check` clean; all changed JS files pass `node --check`.

## Remaining items

1. **Test-hook migration hardening (in progress).** C-level hooks in several
   tests were moved from `module` to the tydra module and buffer views now use
   `stream.__lightusdModule.HEAPU8`. A shared helper
   (`web/js/tests/helpers/tydra-heap.mjs`) now provides `loadTydra`,
   `renderHeap` and `stageBytes`, the main migrated tests use it, and
   `tydra-heap-helper.test.mjs` pins its contract on both pointer widths. Further
   tests added in future should use the helper rather than reaching into the
   core heap for render buffers.
2. **Browser GPU gate.** `core-materialx-demos.test.mjs` cannot run on this
   headless host: Vulkan/SwiftShader flags give WebGL1 only (three.js r185
   needs WebGL2), and flag sets that give WebGL2 expose no WebGPU adapter.
   Evidence is recorded in `web/js/docs/regression.md`. Needs a GPU-backed
   run on a developer machine.
3. **Docs / status hygiene**: update module-level JSDoc and any published API
   inventory JSONs for the new delegated classes; re-run the full web/WASM
   regression profiles on a GPU host before merging.
4. **Commit hygiene**: generated glue `lightusd_tydra{,_64}.js` is tracked in
   source (matching the existing glue files); `.wasm` binaries stay ignored.
   Confirm nothing unrelated is staged before merge.
