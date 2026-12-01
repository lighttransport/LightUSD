// SPDX-License-Identifier: Apache-2.0
import {createCoreRenderInspector} from 'lightusd/CoreRenderInspector.js';

// Source inspection is explicit because flattening consumes variant choices.
// Referenced external layers may need their own inspection and path mapping.
export async function inspectRootVariants(native, bytes, filename, sourceLayers = new Map()) {
  const stream = await createCoreRenderInspector(native, bytes, filename, {loadTextures:false, maxMemoryLimitMB:512, memoryAssets:sourceLayers});
  try { return typeof stream.listVariants === 'function' ? stream.listVariants() : []; }
  finally { stream.delete(); }
}
