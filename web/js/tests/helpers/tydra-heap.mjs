// SPDX-License-Identifier: Apache-2.0
// Shared helpers for tests that exercise the render API. RenderStream,
// AssetStore, LayerDocument and FlattenSession live in the Tydra feature's
// WASM heap, not in core's. Using these helpers keeps that boundary explicit.

export async function loadTydra(core, {exr = false, validator = false} = {}) {
  const tydra = await core.loadFeature('tydra');
  // RenderStream's EXR path and LayerDocument validation use the feature's
  // own bridges; loading them on core also mirrors them into every feature.
  if (exr) await tydra.loadFeature('exr');
  if (validator) await tydra.loadFeature('validator');
  return tydra;
}

export function renderHeap(core, stream) {
  return stream?.__lightusdModule?.HEAPU8 || core.HEAPU8;
}

// Stage a byte view inside a specific module's heap. Returns the pointer, a
// heap-backed view valid until release(), and a release callback.
export function stageBytes(module, bytes) {
  const ptr = module._lightusd_wasm_alloc(Math.max(bytes.length, 1));
  if (!ptr) throw new Error('staging allocation failed');
  module.HEAPU8.set(bytes, Number(ptr));
  return {
    ptr,
    view: module.HEAPU8.subarray(Number(ptr), Number(ptr) + bytes.length),
    release: () => module._lightusd_wasm_free(ptr)
  };
}
