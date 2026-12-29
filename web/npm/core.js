// SPDX-License-Identifier: Apache-2.0
// Three.js-free entry point.
//
// `lightusd` (index.js) also exposes the three.js-based loaders, material
// converters and scene helpers. Import `lightusd/core` when you only need the
// WASM core module and its independently linked features: nothing in this
// module reaches for `three`, so it can be used in Node, workers and
// non-rendering tools without installing a renderer.
// Resolve only the requested ABI and runtime, including the JS glue.
const factory = load => async options => (await load()).default(options);
export const createLightUSD = factory(() => import('./lightusd.js'));
export const createLightUSD64 = factory(() => import('./lightusd_64.js'));
export const createLeanCore = options => createLightUSD({...options, leanCore: true});
export const createLeanCore64 = options => createLightUSD64({...options, leanCore: true});
export const createRender = factory(() => import('./lightusd_tydra.js'));
export const createRender64 = factory(() => import('./lightusd_tydra_64.js'));

// The feature names accepted by module.loadFeature(). Keep in sync with
// web/core-api.js.
export const FEATURE_NAMES = Object.freeze([
  'geometry', 'raytrace', 'validator', 'exr', 'tydra'
]);
