# Web documentation

Start with [Web architecture and demos](overview.md) for the current source
layout, loading and rendering paths, published demos, and development commands.
For browser performance investigations, use [Remote browser profiling and
debugging](remote-browser-profiling.md). Machine-specific hostnames, addresses,
and checkout paths belong in the ignored repository-root `.local/host-info.md`.

The authoritative Web/WASM build and regression procedure is
[web/js/docs/regression.md](../js/docs/regression.md); it includes headless
browser and hardware test requirements. The [online viewer guide](../js/docs/online-viewer.md)
documents user controls and measured tradeoffs. Other focused references:

- [Menagerie profile](menagerie-profile.md): offline MJCF import and USDC conversion measurements.
- [Menagerie runtime plan](menagerie-runtime-plan.md): tendon controls, muscles, and soft bodies.

- [USDZ converter](usdzconvert.md): browser, CLI, and library use.
- [WASM heap ownership](../js/docs/wasm-heap.md) and [typed memory views](../js/docs/WASM_TYPED_MEMORY_VIEW.md).
- [Skinning and animation](../js/docs/skeletal-animation.md), [instancing](../js/docs/instancing.md), and [USD lights](../js/docs/usdlux.md).
- [PBR debugging](../js/docs/pbr-debugging.md), [MaterialX demo](../js/docs/materialx-demo.md), and [WebGPU MaterialX](../js/docs/webgpu-mtlx.md).
- [Headless hardware browsers](../js/docs/headless-hw-browser.md), [OffscreenCanvas](../js/docs/offscreenwebgl.md), and [asset screenshots](../js/docs/usd-assets-screenshots.md).
- [MJCF roundtrip](../js/docs/mjcf-roundtrip.md) and [UDIM baking](../js/docs/udim-baking.md).

`web/README.md`, `web/js/README.md`, and `web/demo/README.md` also contain
component-specific material; where setup guidance conflicts, prefer the
regression procedure and current build scripts.
