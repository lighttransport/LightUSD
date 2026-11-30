import assert from 'node:assert/strict';
import {markTransferredArrays} from '../src/viewer-transfer-ownership.js';
import {isOwnedFloat32Array, toOwnedFloat32Array} from '../../js/src/lightusd/TypedArrayOwnership.js';
const original = new Float32Array([1,2,3]);
const received = structuredClone({samples:[original]}, {transfer:[original.buffer]});
assert.equal(original.byteLength, 0, 'the sender must lose the transferred buffer');
assert.equal(isOwnedFloat32Array(received.samples[0]), false, 'ownership marks do not cross realms');
markTransferredArrays(received);
assert.equal(isOwnedFloat32Array(received.samples[0]), true);
assert.equal(toOwnedFloat32Array(received.samples[0]), received.samples[0], 'owned arrays should not be copied again');
const deep = {}, sample = new Float32Array([7]); let cursor = deep;
for (let i=0; i<20000; i++) { cursor.next = {}; cursor = cursor.next; }
cursor.sample = sample; cursor.cycle = deep;
markTransferredArrays(deep);
assert.equal(isOwnedFloat32Array(sample), true, 'deep and cyclic payloads must not overflow the call stack');
if (typeof SharedArrayBuffer !== 'undefined') {
  const shared = new Float32Array(new SharedArrayBuffer(4)); markTransferredArrays({shared});
  assert.equal(isOwnedFloat32Array(shared), false, 'shared memory must not be marked as exclusively transferred');
}
console.log('PASS: transferred scene arrays regain safe ownership marks');
