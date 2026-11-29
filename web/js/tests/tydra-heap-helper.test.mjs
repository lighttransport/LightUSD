// SPDX-License-Identifier: Apache-2.0
// The shared helper must make the core/render heap boundary explicit and safe.
import assert from 'node:assert/strict';
import {loadTydra, renderHeap, stageBytes} from './helpers/tydra-heap.mjs';

const suffix = process.env.LIGHTUSD_WASM64 === '1' ? '_64' : '';
const {default: factory} = await import(`../src/lightusd/lightusd${suffix}.js`);
const core = await factory();
const tydra = await loadTydra(core, {exr: true, validator: true});

assert.notEqual(tydra.HEAPU8.buffer, core.HEAPU8.buffer, 'independent feature heap');
assert.equal(renderHeap(core, null), core.HEAPU8, 'no stream means core heap');
const stream = new tydra.RenderStream();
assert.equal(renderHeap(core, stream), tydra.HEAPU8, 'render objects use feature heap');
stream.delete();

const bytes = new TextEncoder().encode('#usda 1.0\ndef Xform "Root" {}\n');
const staged = stageBytes(tydra, bytes);
assert.deepEqual(Array.from(staged.view), Array.from(bytes));
assert.equal(staged.view.buffer, tydra.HEAPU8.buffer);
const loaded = new tydra.RenderStream();
assert.equal(loaded.begin(staged.view).success, true);
staged.release();
loaded.delete();

console.log('ok - shared tydra heap helper');
