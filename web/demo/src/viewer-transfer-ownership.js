// SPDX-License-Identifier: Apache-2.0
import {markOwnedFloat32Array, markOwnedUint32Array} from '../../js/src/lightusd/TypedArrayOwnership.js';

// Structured cloning does not preserve the loader's WeakSet ownership marks.
// Only call this on the payload from our dedicated worker, which transfers
// every ordinary ArrayBuffer and never transfers a WASM heap view.
export function markTransferredArrays(root) {
  const seen = new Set(), pending = [root];
  while (pending.length) {
    const value = pending.pop();
    if (!value || typeof value !== 'object' || seen.has(value)) continue;
    seen.add(value);
    if (ArrayBuffer.isView(value)) {
      if (value.buffer instanceof ArrayBuffer) {
        if (value instanceof Float32Array) markOwnedFloat32Array(value);
        else if (value instanceof Uint32Array) markOwnedUint32Array(value);
      }
      continue;
    }
    if (value instanceof ArrayBuffer) continue;
    if (value instanceof Map) { for (const [key, item] of value) pending.push(key, item); }
    else for (const item of Object.values(value)) pending.push(item);
  }
}
