# Web architecture and demos

LightUSD's web layer combines C++/Emscripten bindings, JavaScript adapters,
and separate browser applications. The default path is the core implementation;
older compatibility and experimental backends still exist and should not be
assumed to have the same behavior. The authoritative build and test commands
are in [the web regression procedure](../js/docs/regression.md).

## Layout and data flow

- `web/CMakeLists.txt` and `web/binding-core-*.{h,hh,cc}` build the core WASM
  interface. `web/core-api.js`, `web/render-api.js`, and feature-specific API
  files expose JS wrappers; `web/feature-runtime.js` loads optional modules.
- `web/js/src/lightusd/LightUSDLoader.js` provides the loader and
  `RenderSceneAdapter`. A load parses/composes USD, converts it to RenderStream
  records, then builds Three.js objects using `RenderSceneUtils.js`. Composition
  and external dependencies use `web/js/http-asset-resolver.js` and the core
  `FlattenSession` interface. The input, memory, ownership, and cancellation
  rules of each path remain significant; see the heap and regression references
  in [the index](README.md).
- `web/js/src/lightusd/` contains shared scene construction, materials,
  textures, animation, skinning, and worker utilities. `web/js/` also contains
  browser tools, command-line tools, and regression tests. `web/npm/` contains
  npm packaging; the version and publishing workflow are in
  [doc/ci.md](../../doc/ci.md).
- `web/demo/` contains Vite demo pages. `src/core-scene.js` shares core scene
  building and texture setup, `src/demo-renderer.js` shares WebGL setup and
  resize behavior, and `src/demo-foundation.js` supports several demos.
  Standalone entries still have their own controls and render loops; OpenChess
  and the online viewer have specialized renderer behavior.
- The online viewer's `src/entries/usd-viewer.js` composes files, folders, or
  URLs with bounded inputs, optional worker loading, scene inspection, animation,
  and WebGL rendering. Its companion modules under `src/viewer-*.js` implement
  diagnostics, batching, picking, bounds, and resource ownership. The assets
  browser shares the scene path and load diagnostics; its asset catalog can use
  a local checkout or remote GitHub sources. The validation entry delegates to
  the shared `web/js/validation.js` application.

## Pages and local development

`web/site/index.html` is the Pages landing page. The Pages build uses
`web/site/build-pages.sh` and the curated inputs in `web/demo/vite.config.js`:
Online USD Viewer, USD Assets browser, MuJoCo Menagerie physics, OpenChessSet,
and USD validation. Other demo source remains in the repository but is not
necessarily published by that build. `.github/workflows/static.yml` deploys
Pages on `pages-v*` tags or manual dispatch; `v*.*.*` release tags have separate
publishing implications described in `doc/ci.md`.

For local asset-backed development, after the WASM and npm setup described in
the regression procedure, start the demo from `web/demo`:

```sh
LIGHTUSD_ASSETS_ROOT=/path/to/lightusd-assets npx vite --host 127.0.0.1 --port 4175
```

Use the local host notes for the checkout path. Without that variable the asset
browser uses its remote sources. `npm run dev` also prepares the local WASM
before starting Vite; `LIGHTUSD_PAGES_BUILD=1 npx vite build` selects the curated
Pages inputs. The demo build and Pages build have different asset preparation
requirements, so use the corresponding scripts rather than assuming that a
local Vite build reproduces deployment.

## Known boundaries

Rendering uses Three.js WebGL for the online viewer and assets browser. The
worker loader and multi-draw batching are opt-in; fewer draw calls do not always
improve GPU time. Timings labelled render submission are CPU timings. The
viewer is not a complete USD renderer: unsupported prims, missing assets,
variant availability, and its perspective-camera snapshot behavior are surfaced
in the [viewer guide](../js/docs/online-viewer.md). Optional experimental
WebGPU, path-tracing, physics, and other demos have separate implementations.
