// SPDX-License-Identifier: Apache-2.0
// Render-scene API, split out of core-api.js for navigability.
// Loaded only by the core module; feature modules skip it via the guard.
(() => {
  const internals = Module.__lightusdApiInternals;
  if (!internals) return;
  const {live, defineClass, converterByteView, assetStoreDecoder} = internals;
  defineClass('FlattenSession', 3);
  defineClass('RenderStream', 4);

  // Integer scene counts do not need an emval argument/result round trip.
  // Keep the public methods and receiver checks identical while using the
  // typed C boundary underneath.
  const renderCounts = [
    ['meshCount', 0], ['numMeshes', 0],
    ['nodeCount', 1], ['numNodes', 1],
    ['lightCount', 2], ['numLights', 2],
    ['pointsCount', 3], ['numPoints', 3],
    ['curvesCount', 4], ['numCurves', 4],
    ['cameraCount', 5], ['numCameras', 5],
    ['pointInstancerCount', 6], ['numPointInstancers', 6],
    ['pointInstanceDrawCount', 7], ['numPointInstanceDraws', 7],
    ['skeletonCount', 8], ['numSkeletons', 8],
    ['unsupportedRenderableCount', 9], ['numUnsupportedRenderables', 9],
    ['numAnimations', 10],
    ['numImages', 11], ['numMaterials', 12], ['numTextures', 13],
    ['numRootNodes', 14], ['getDefaultRootNodeId', 15],
  ];
  for (const [name, kind] of renderCounts) {
    Object.defineProperty(Module.RenderStream.prototype, name, {value: function() {
      const state = live.get(this);
      if (!state?.handle || state.kind !== 4) {
        throw new TypeError('Invalid LightUSD receiver');
      }
      if (arguments.length !== 0) {
        throw new TypeError(name + ': wrong argument count');
      }
      ++state.busy;
      try {
        return Module['_lightusd_wasm_render_count'](state.handle, kind);
      } finally {
        --state.busy;
      }
    }});
  }
  Object.defineProperty(Module.RenderStream.prototype, 'getMemoryStats', {value: function() {
    const state = live.get(this);
    if (!state?.handle || state.kind !== 4) throw new TypeError('Invalid LightUSD receiver');
    if (arguments.length !== 0) throw new TypeError('getMemoryStats: wrong argument count');
    const counts = kind => Module['_lightusd_wasm_render_count'](state.handle, kind);
    const numMeshes = counts(0), numNodes = counts(1), numLights = counts(2);
    const numImages = counts(11), numMaterials = counts(12), numTextures = counts(13);
    const values = [numMeshes, numNodes, numLights, numImages, numMaterials, numTextures];
    if (values.some(value => !Number.isSafeInteger(value) || value < 0)) {
      throw new RangeError('getMemoryStats: invalid scene counts');
    }
    const bufferKinds = [0, 1, 2, 3, 4, 5, 6, 7, 8, 9];
    let numBuffers = 0, bufferMemoryBytes = 0;
    const querySize = (meshId, kind) => {
      try {
        return Module['_lightusd_wasm_render_mesh_buffer'](
          state.handle, meshId, kind, 0, 0);
      } catch (error) {
        if (!(error instanceof TypeError)) throw error;
        return Module['_lightusd_wasm_render_mesh_buffer'](
          state.handle, meshId, kind, BigInt(0), 0);
      }
    };
    ++state.busy;
    try {
      for (let meshId = 0; meshId < numMeshes; ++meshId) {
        for (const kind of bufferKinds) {
          const size = querySize(meshId, kind);
          if (!Number.isSafeInteger(size) || size < 0) {
            throw new RangeError('getMemoryStats: invalid mesh buffer size');
          }
          if (size > 0) ++numBuffers;
          bufferMemoryBytes += size;
          if (!Number.isSafeInteger(bufferMemoryBytes)) {
            throw new RangeError('getMemoryStats: buffer size overflow');
          }
        }
      }
    } finally { --state.busy; }
    let assetCacheCount = 0, assetCacheSizeBytes = 0, assetCacheMaxBytes = 0;
    if (state.assetStore) {
      const storeState = live.get(state.assetStore);
      if (storeState?.handle && storeState.kind === 5) {
        const stats = state.assetStore.memoryStats();
        assetCacheCount = stats.assetCount;
        assetCacheSizeBytes = stats.bytesUsed;
        assetCacheMaxBytes = stats.limitBytes;
      }
    }
    return {numMeshes, numMaterials, numTextures, numImages, numBuffers, numNodes,
      numLights, bufferMemoryBytes, bufferMemoryMB: bufferMemoryBytes / (1024 * 1024),
      assetCacheCount, assetCacheSizeBytes, assetCacheMaxBytes,
      // The core renderer does not maintain the legacy reordered-mesh cache.
      reorderedMeshCacheCount: 0};
  }});
  const imageEncoder = new TextEncoder();
  Object.defineProperty(Module.RenderStream.prototype, 'encodeImageNative', {
    value: function(pixels, width, height, channels, format) {
      const name = 'encodeImageNative';

      const state = live.get(this);
      if (!state?.handle || state.kind !== 4) throw new TypeError('Invalid LightUSD receiver');
      if (arguments.length !== 5) throw new TypeError(name + ': wrong argument count');
      const integer = value => {
        if (typeof value !== 'number' || !Number.isFinite(value) ||
            value < -2147483648 || value > 2147483647) {
          throw new TypeError(name + ': expected numeric dimensions');
        }
        return Math.trunc(value);
      };
      const w = integer(width), h = integer(height), c = integer(channels);
      const source = converterByteView(pixels, name);
      if (source.length > 256 * 1024 * 1024) {
        throw new RangeError(name + ': input exceeds 256 MiB');
      }
      let formatBytes;
      if (typeof format === 'string') formatBytes = imageEncoder.encode(format);
      else if (ArrayBuffer.isView(format)) formatBytes = converterByteView(format, name);
      else throw new TypeError(name + ': expected format string or byte view');
      if (formatBytes.length === 3 && formatBytes[0] === 101 &&
          formatBytes[1] === 120 && formatBytes[2] === 114) {
        if (!internals.exr) throw new Error("EXR feature not loaded; await module.loadFeature('exr') first");
        return internals.exr.encode(source, w, h, c, 8);
      }
      const total = source.length + formatBytes.length;
      if (total > 0xffffffff) throw new RangeError(name + ': input too large');
      ++state.busy;
      let input = 0, output = 0;
      let pendingExr = false;
      try {
        input = Module['_lightusd_wasm_alloc'](Math.max(total, 1));
        if (!input) throw new RangeError(name + ': input allocation failed');
        const base = Number(input);
        Module.HEAPU8.set(source, base);
        Module.HEAPU8.set(formatBytes, base + source.length);
        const pointer = offset => typeof input === 'bigint' ? input + BigInt(offset)
                                                             : input + offset;
        const nullPointer = typeof input === 'bigint' ? 0n : 0;
        const encode = (out, cap) => Module['_lightusd_wasm_encode_image'](
          pointer(0), source.length, w, h, c,
          pointer(source.length), formatBytes.length, out, cap);
        const size = encode(nullPointer, 0);
        if (size === 2) return {success: false, error: 'Invalid image dimensions.'};
        if (size === -2 || size === 0) return null;
        if (size < 0) throw new RangeError(name + ': image encoding failed');
        const isExr = formatBytes.length === 3 &&
          formatBytes[0] === 101 && formatBytes[1] === 120 && formatBytes[2] === 114;
        if (isExr) {
          pendingExr = true;
          const encoded = Module['_lightusd_wasm_encoded_image_data']();
          const encodedOffset = Number(encoded);
          if (!Number.isSafeInteger(encodedOffset) || encodedOffset <= 0) {
            throw new RangeError(name + ': EXR result unavailable');
          }
          return Module.HEAPU8.slice(encodedOffset, encodedOffset + size);
        }
        output = Module['_lightusd_wasm_alloc'](size);
        if (!output) throw new RangeError(name + ': output allocation failed');
        const write = out => Module['_lightusd_wasm_encode_image'](
          pointer(0), source.length, w, h, c,
          pointer(source.length), formatBytes.length, out, size);
        let written;
        try { written = write(output); }
        catch (error) {
          if (!(error instanceof TypeError) || typeof output === 'bigint') throw error;
          written = write(BigInt(output));
        }
        if (written !== size) throw new RangeError(name + ': output changed');
        return Module.HEAPU8.slice(Number(output), Number(output) + size);
      } finally {
        if (pendingExr) Module['_lightusd_wasm_encoded_image_release']();
        if (output) Module['_lightusd_wasm_free'](output);
        if (input) Module['_lightusd_wasm_free'](input);
        --state.busy;
      }
    }
  });
  const renderFlags = [
    ['setMaterialDedup', 0], ['setMeshMerge', 1],
    ['setMeshMergeBakeTransform', 2], ['setFlattenRenderTree', 3],
    ['setMeshOnly', 4], ['setComputeTangents', 5],
    ['setBuildVertexIndices', 6], ['setEnableComposition', 7],
    ['setEnableValueClips', 8], ['setLoadTextureInNative', 9],
    ['setCombineUDIMTiles', 10], ['setIncludeCustomAnimation', 11],
    ['setPreferPreviewSurface', 12],
    ['setDeferTangentComputation', 5, true]
  ];
  for (const [name, kind, inverted = false] of renderFlags) {
    const getterName = name.replace(/^set/, 'get');
    Object.defineProperty(Module.RenderStream.prototype, name, {value: function(enabled) {
      const state = live.get(this);
      if (!state?.handle || state.kind !== 4) throw new TypeError('Invalid LightUSD receiver');
      if (arguments.length !== 1) throw new TypeError(name + ': wrong argument count');
      if (typeof enabled !== 'boolean') throw new TypeError(name + ': expected boolean');
      ++state.busy;
      try {
        const value = inverted ? !enabled : enabled;
        if (Module['_lightusd_wasm_render_set_flag'](state.handle, kind, value ? 1 : 0) !== 0) {
          throw new TypeError('Invalid LightUSD receiver');
        }
      } finally { --state.busy; }
    }});
    Object.defineProperty(Module.RenderStream.prototype, getterName, {value: function() {
      if (arguments.length !== 0) throw new TypeError(getterName + ': wrong argument count');
      const state = live.get(this);
      if (!state?.handle || state.kind !== 4) throw new TypeError('Invalid LightUSD receiver');
      ++state.busy;
      try {
        const value = Module['_lightusd_wasm_render_flag'](state.handle, kind);
        if (value !== 0 && value !== 1) throw new RangeError(getterName + ': query failed');
        return inverted ? value === 0 : value === 1;
      } finally { --state.busy; }
    }});
  }
  Object.defineProperty(Module.RenderStream.prototype, 'setSphereSubdivisions', {value: function(value) {
    if (arguments.length !== 1 || !Number.isInteger(value)) {
      throw new TypeError('setSphereSubdivisions: expected one integer');
    }
    const state = live.get(this);
    if (!state?.handle || state.kind !== 4) throw new TypeError('Invalid LightUSD receiver');
    ++state.busy;
    try {
      if (Module['_lightusd_wasm_render_set_mesh_setting'](state.handle, 0, value) !== 0) {
        throw new RangeError('setSphereSubdivisions: setting rejected');
      }
    } finally { --state.busy; }
  }});
  Object.defineProperty(Module.RenderStream.prototype, 'getSphereSubdivisions', {value: function() {
    if (arguments.length !== 0) throw new TypeError('getSphereSubdivisions: wrong argument count');
    const state = live.get(this);
    if (!state?.handle || state.kind !== 4) throw new TypeError('Invalid LightUSD receiver');
    ++state.busy;
    try {
      const value = Module['_lightusd_wasm_render_mesh_setting'](state.handle, 0);
      if (value < 0) throw new RangeError('getSphereSubdivisions: query failed');
      return value;
    } finally { --state.busy; }
  }});
  Object.defineProperty(Module.RenderStream.prototype, 'setEnableBoneReduction', {value: function(enabled) {
    if (arguments.length !== 1 || typeof enabled !== 'boolean') {
      throw new TypeError('setEnableBoneReduction: expected boolean');
    }
    const state = live.get(this);
    if (!state?.handle || state.kind !== 4) throw new TypeError('Invalid LightUSD receiver');
    ++state.busy;
    try {
      if (Module['_lightusd_wasm_render_set_mesh_setting'](state.handle, 1, enabled ? 1 : 0) !== 0) {
        throw new RangeError('setEnableBoneReduction: setting rejected');
      }
    } finally { --state.busy; }
  }});
  Object.defineProperty(Module.RenderStream.prototype, 'getEnableBoneReduction', {value: function() {
    if (arguments.length !== 0) throw new TypeError('getEnableBoneReduction: wrong argument count');
    const state = live.get(this);
    if (!state?.handle || state.kind !== 4) throw new TypeError('Invalid LightUSD receiver');
    ++state.busy;
    try {
      const value = Module['_lightusd_wasm_render_mesh_setting'](state.handle, 1);
      if (value < 0) throw new RangeError('getEnableBoneReduction: query failed');
      return value !== 0;
    } finally { --state.busy; }
  }});
  Object.defineProperty(Module.RenderStream.prototype, 'setTargetBoneCount', {value: function(value) {
    if (arguments.length !== 1 || !Number.isInteger(value)) {
      throw new TypeError('setTargetBoneCount: expected one integer');
    }
    const state = live.get(this);
    if (!state?.handle || state.kind !== 4) throw new TypeError('Invalid LightUSD receiver');
    ++state.busy;
    try {
      if (Module['_lightusd_wasm_render_set_mesh_setting'](state.handle, 2, value) !== 0) {
        throw new RangeError('setTargetBoneCount: setting rejected');
      }
    } finally { --state.busy; }
  }});
  Object.defineProperty(Module.RenderStream.prototype, 'getTargetBoneCount', {value: function() {
    if (arguments.length !== 0) throw new TypeError('getTargetBoneCount: wrong argument count');
    const state = live.get(this);
    if (!state?.handle || state.kind !== 4) throw new TypeError('Invalid LightUSD receiver');
    ++state.busy;
    try {
      const value = Module['_lightusd_wasm_render_mesh_setting'](state.handle, 2);
      if (value < 0) throw new RangeError('getTargetBoneCount: query failed');
      return value;
    } finally { --state.busy; }
  }});
  Object.defineProperty(Module.RenderStream.prototype, 'setRoundBoneCount', {value: function(enabled) {
    if (arguments.length !== 1 || typeof enabled !== 'boolean') {
      throw new TypeError('setRoundBoneCount: expected boolean');
    }
    const state = live.get(this);
    if (!state?.handle || state.kind !== 4) throw new TypeError('Invalid LightUSD receiver');
    ++state.busy;
    try {
      if (Module['_lightusd_wasm_render_set_mesh_setting'](state.handle, 3, enabled ? 1 : 0) !== 0) {
        throw new RangeError('setRoundBoneCount: setting rejected');
      }
    } finally { --state.busy; }
  }});
  Object.defineProperty(Module.RenderStream.prototype, 'getRoundBoneCount', {value: function() {
    if (arguments.length !== 0) throw new TypeError('getRoundBoneCount: wrong argument count');
    const state = live.get(this);
    if (!state?.handle || state.kind !== 4) throw new TypeError('Invalid LightUSD receiver');
    ++state.busy;
    try {
      const value = Module['_lightusd_wasm_render_mesh_setting'](state.handle, 3);
      if (value < 0) throw new RangeError('getRoundBoneCount: query failed');
      return value !== 0;
    } finally { --state.busy; }
  }});
  function setValueClipSetting(name, field, value) {
    const state = live.get(this);
    if (!state?.handle || state.kind !== 4) throw new TypeError('Invalid LightUSD receiver');
    ++state.busy;
    try {
      if (Module['_lightusd_wasm_render_set_value_clip_setting'](
            state.handle, field, value) !== 0) {
        throw new RangeError(name + ': setting rejected');
      }
    } finally { --state.busy; }
  }
  function getValueClipSetting(field) {
    const state = live.get(this);
    if (!state?.handle || state.kind !== 4) throw new TypeError('Invalid LightUSD receiver');
    ++state.busy;
    try {
      const value = Module['_lightusd_wasm_render_value_clip_setting'](state.handle, field);
      if (!Number.isFinite(value)) throw new RangeError('value-clip setting query failed');
      return value;
    } finally { --state.busy; }
  }
  Object.defineProperty(Module.RenderStream.prototype, 'setValueClipSampleRate', {value: function(rate) {
    if (arguments.length !== 1 || typeof rate !== 'number' || !Number.isFinite(rate)) {
      throw new TypeError('setValueClipSampleRate: expected one finite number');
    }
    setValueClipSetting.call(this, 'setValueClipSampleRate', 0, rate);
  }});
  Object.defineProperty(Module.RenderStream.prototype, 'getValueClipSampleRate', {value: function() {
    if (arguments.length !== 0) throw new TypeError('getValueClipSampleRate: wrong argument count');
    return getValueClipSetting.call(this, 0);
  }});
  Object.defineProperty(Module.RenderStream.prototype, 'setValueClipUseTimeRange', {value: function(enabled) {
    if (arguments.length !== 1 || typeof enabled !== 'boolean') {
      throw new TypeError('setValueClipUseTimeRange: expected boolean');
    }
    setValueClipSetting.call(this, 'setValueClipUseTimeRange', 1, enabled ? 1 : 0);
  }});
  Object.defineProperty(Module.RenderStream.prototype, 'getValueClipUseTimeRange', {value: function() {
    if (arguments.length !== 0) throw new TypeError('getValueClipUseTimeRange: wrong argument count');
    return getValueClipSetting.call(this, 1) !== 0;
  }});
  Object.defineProperty(Module.RenderStream.prototype, 'setValueClipTimeRange', {value: function(start, end) {
    if (arguments.length !== 2 || typeof start !== 'number' || typeof end !== 'number' ||
        !Number.isFinite(start) || !Number.isFinite(end)) {
      throw new TypeError('setValueClipTimeRange: expected two finite numbers');
    }
    setValueClipSetting.call(this, 'setValueClipTimeRange', 2, start);
    setValueClipSetting.call(this, 'setValueClipTimeRange', 3, end);
  }});
  Object.defineProperty(Module.RenderStream.prototype, 'getValueClipStartTime', {value: function() {
    if (arguments.length !== 0) throw new TypeError('getValueClipStartTime: wrong argument count');
    return getValueClipSetting.call(this, 2);
  }});
  Object.defineProperty(Module.RenderStream.prototype, 'getValueClipEndTime', {value: function() {
    if (arguments.length !== 0) throw new TypeError('getValueClipEndTime: wrong argument count');
    return getValueClipSetting.call(this, 3);
  }});
  const renderTextEncoder = new TextEncoder();
  function withRenderTexts(state, values, call) {
    const encoded = values.map(value => renderTextEncoder.encode(value));
    const total = encoded.reduce((sum, bytes) => sum + bytes.length, 0);
    if (total > 0xffffffff) throw new RangeError('RenderStream text is too large');
    ++state.busy;
    let ptr = 0;
    try {
      ptr = Module['_lightusd_wasm_alloc'](Math.max(total, 1));
      if (!ptr) throw new RangeError('RenderStream text allocation failed');
      let offset = Number(ptr);
      for (const bytes of encoded) {
        Module.HEAPU8.set(bytes, offset);
        offset += bytes.length;
      }
      const pointer = offset => typeof ptr === 'bigint' ? ptr + BigInt(offset)
                                                    : ptr + offset;
      const offsets = [];
      let cursor = 0;
      for (const bytes of encoded) {
        offsets.push(pointer(cursor));
        cursor += bytes.length;
      }
      let status;
      try { status = call(offsets, encoded.map(bytes => bytes.length)); }
      catch (error) {
        if (!(error instanceof TypeError)) throw error;
        status = call(offsets.map(p => BigInt(p)), encoded.map(bytes => bytes.length));
      }
      if (status !== 0) throw new TypeError('Invalid LightUSD receiver');
    } finally {
      if (ptr) Module['_lightusd_wasm_free'](ptr);
      --state.busy;
    }
  }
  const renderTextSettings = [
    ['setRenderSettingsPath', 0], ['setTangentMethod', 1]
  ];
  for (const [name, kind] of renderTextSettings) {
    Object.defineProperty(Module.RenderStream.prototype, name, {value: function(value) {
      const state = live.get(this);
      if (!state?.handle || state.kind !== 4) throw new TypeError('Invalid LightUSD receiver');
      if (arguments.length !== 1) throw new TypeError(name + ': wrong argument count');
      if (typeof value !== 'string') throw new TypeError(name + ': expected string');
      withRenderTexts(state, [value], (p, n) =>
        Module['_lightusd_wasm_render_set_text'](state.handle, kind, p[0], n[0]));
    }});
  }
  Object.defineProperty(Module.RenderStream.prototype, 'setVariantOverride', {value: function(key, selection) {
    const state = live.get(this);
    if (!state?.handle || state.kind !== 4) throw new TypeError('Invalid LightUSD receiver');
    if (arguments.length !== 2) throw new TypeError('setVariantOverride: wrong argument count');
    if (typeof key !== 'string' || typeof selection !== 'string') {
      throw new TypeError('setVariantOverride: expected strings');
    }
    withRenderTexts(state, [key, selection], (p, n) =>
      Module['_lightusd_wasm_render_set_variant_override'](
        state.handle, p[0], n[0], p[1], n[1]));
  }});
  const renderControls = [
    ['clearAssets', 0], ['clearVariantOverrides', 1], ['end', 2], ['reset', 3],
    ['releaseSourceLayer', 4]
  ];
  for (const [name, kind] of renderControls) {
    Object.defineProperty(Module.RenderStream.prototype, name, {value: function() {
      const state = live.get(this);
      if (!state?.handle || state.kind !== 4) throw new TypeError('Invalid LightUSD receiver');
      if (arguments.length !== 0) throw new TypeError(name + ': wrong argument count');
      if (state.meshCopyScopeActive) throw new TypeError(name + ': object has an active copy scope');
      ++state.busy;
      try {
        if (Module['_lightusd_wasm_render_control'](state.handle, kind) !== 0) {
          throw new TypeError('Invalid LightUSD receiver');
        }
      } finally { --state.busy; }
    }});
  }
  Object.defineProperty(Module.RenderStream.prototype, 'exportUSDCToBuffer', {value: function(buffer, options) {
    const state = live.get(this);
    if (!state?.handle || state.kind !== 4) throw new TypeError('Invalid LightUSD receiver');
    if (arguments.length !== 2) throw new TypeError('exportUSDCToBuffer: expected buffer and options');
    if (buffer === null || buffer === undefined) {
      return {success: false, size: 0, error: 'USDC export output buffer is null.'};
    }
    if (!(buffer instanceof Uint8Array)) {
      return {success: false, size: 0, error: 'USDC export output must be a Uint8Array.'};
    }
    if (buffer.byteLength === 0) {
      return {success: false, size: 0, error: 'USDC export output buffer is empty.'};
    }
    void options;
    const wasmBacked = buffer.buffer === Module.HEAPU8.buffer;
    const byteOffset = buffer.byteOffset;
    const byteLength = buffer.byteLength;
    ++state.busy;
    try {
      const status = Module['_lightusd_wasm_render_export_stage_usdc'](state.handle);
      if (status < 0) throw new TypeError('exportUSDCToBuffer: invalid render stream');
      if (status === 0) return {success: false, size: 0, error: this.error()};
      const size = Module['_lightusd_wasm_render_stage_usdc_size'](state.handle);
      if (!Number.isSafeInteger(size) || size < 0) {
        throw new RangeError('exportUSDCToBuffer: invalid USDC output size');
      }
      if (size > byteLength) {
        return {success: false, size: 0, error: 'USDC export output buffer too small.'};
      }
      const data = Module['_lightusd_wasm_render_stage_usdc_data'](state.handle);
      if (!data && size) throw new RangeError('exportUSDCToBuffer: retained output is missing');
      let target = buffer;
      if (wasmBacked) {
        if (byteOffset > Module.HEAPU8.byteLength || byteLength > Module.HEAPU8.byteLength - byteOffset) {
          throw new RangeError('exportUSDCToBuffer: caller buffer was invalidated by memory growth');
        }
        target = new Uint8Array(Module.HEAPU8.buffer, byteOffset, byteLength);
      }
      if (size) target.set(Module.HEAPU8.subarray(Number(data), Number(data) + size), 0);
      return {success: true, size, warn: ''};
    } finally { --state.busy; }
  }});
  Object.defineProperty(Module.RenderStream.prototype, 'debugLogMemory', {value: function(label) {
    const state = live.get(this);
    if (!state?.handle || state.kind !== 4) throw new TypeError('Invalid LightUSD receiver');
    if (arguments.length !== 1 || typeof label !== 'string') {
      throw new TypeError('debugLogMemory: expected one string label');
    }
    const heapBytes = Module.HEAPU8.byteLength;
    if (typeof Module.onLightUSDDebug === 'function') {
      const event = {phase: 'manual', detail: label, heapBytes,
        inputBytes: 0, isUsdz: false, materialsCurrent: 0,
        materialsTotal: 0, materialName: ''};
      const notify = Module['__lightusdLoadingCallback'] ||
        ((name, value) => Module[name](value));
      notify('onLightUSDDebug', event);
    }
    return {label, heapBytes};
  }});
  const flattenEncoder = new TextEncoder();
  const flattenDecoder = new TextDecoder();
  function withFlattenBytes(state, label, data, call, allowNegative = false) {
    const name = flattenEncoder.encode(label);
    let bytes = data;
    if (bytes.buffer === Module.HEAPU8.buffer) bytes = bytes.slice();
    const total = name.length + bytes.length;
    if (total > 0xffffffff) throw new RangeError('Flatten input too large');
    ++state.busy;
    let ptr = 0;
    try {
      ptr = Module['_lightusd_wasm_alloc'](Math.max(total, 1));
      if (!ptr) throw new RangeError('Flatten input allocation failed');
      Module.HEAPU8.set(name, Number(ptr));
      Module.HEAPU8.set(bytes, Number(ptr) + name.length);
      const dataPtr = typeof ptr === 'bigint' ? ptr + BigInt(name.length)
                                                  : ptr + name.length;
      let status;
      try { status = call(ptr, name.length, dataPtr, bytes.length); }
      catch (error) {
        if (!(error instanceof TypeError)) throw error;
        status = call(BigInt(ptr), name.length, BigInt(dataPtr), bytes.length);
      }
      if (status < 0 && !allowNegative) throw new TypeError('Invalid LightUSD receiver or input');
      return status;
    } finally {
      if (ptr) Module['_lightusd_wasm_free'](ptr);
      --state.busy;
    }
  }
  function flattenAssetRemapJSON(remap, method) {
    if (!remap || typeof remap !== 'object' || Array.isArray(remap)) {
      throw new TypeError(method + ': expected one object mapping asset paths to strings');
    }
    const normalized = Object.create(null);
    for (const key of Object.keys(remap)) {
      const raw = remap[key];
      if (typeof raw === 'string') normalized[key] = raw;
      else if (ArrayBuffer.isView(raw)) {
        try {
          normalized[key] = new TextDecoder('utf-8', {fatal: true}).decode(
            new Uint8Array(raw.buffer, raw.byteOffset, raw.byteLength));
        } catch {
          throw new TypeError(method + ': replacement bytes must contain UTF-8');
        }
      } else throw new TypeError(method + ': each replacement must be a string or byte view');
    }
    return flattenEncoder.encode(JSON.stringify(normalized));
  }
  Object.defineProperty(Module.FlattenSession.prototype, 'error', {value: function() {
    const state = live.get(this);
    if (!state?.handle || state.kind !== 3) throw new TypeError('Invalid LightUSD receiver');
    if (arguments.length !== 0) throw new TypeError('error: wrong argument count');
    ++state.busy;
    let ptr = 0;
    try {
      const query = (p, cap) => {
        try { return Module['_lightusd_wasm_flatten_error'](state.handle, p, cap); }
        catch (error) {
          if (!(error instanceof TypeError)) throw error;
          return Module['_lightusd_wasm_flatten_error'](state.handle, BigInt(p), cap);
        }
      };
      const size = query(0, 0);
      if (size < 0) throw new TypeError('Invalid LightUSD receiver');
      if (size === 0) return '';
      ptr = Module['_lightusd_wasm_alloc'](size);
      if (!ptr) throw new RangeError('error: allocation failed');
      if (query(ptr, size) !== size) throw new RangeError('error: text changed');
      return flattenDecoder.decode(new Uint8Array(
        Module.HEAPU8.buffer, Number(ptr), size));
    } finally {
      if (ptr) Module['_lightusd_wasm_free'](ptr);
      --state.busy;
    }
  }});
  Object.defineProperty(Module.FlattenSession.prototype, 'setMaxInputBytes', {value: function(limit) {
    const state = live.get(this);
    if (!state?.handle || state.kind !== 3) throw new TypeError('Invalid LightUSD receiver');
    if (arguments.length !== 1 || !Number.isInteger(limit) || limit <= 0 || limit > 0x40000000) {
      throw new RangeError('setMaxInputBytes: expected an integer from 1 through 1 GiB');
    }
    ++state.busy;
    try {
      const status = Module['_lightusd_wasm_flatten_set_max_input_bytes'](state.handle, limit);
      return status === 0 ? {success: true} : {success: false, error: this.error()};
    } finally { --state.busy; }
  }});
  Object.defineProperty(Module.FlattenSession.prototype, 'maxInputBytes', {value: function() {
    const state = live.get(this);
    if (!state?.handle || state.kind !== 3) throw new TypeError('Invalid LightUSD receiver');
    if (arguments.length !== 0) throw new TypeError('maxInputBytes: wrong argument count');
    ++state.busy;
    try {
      const value = Module['_lightusd_wasm_flatten_max_input_bytes'](state.handle);
      if (value < 0) throw new TypeError('Invalid LightUSD receiver');
      return value;
    } finally { --state.busy; }
  }});
  Object.defineProperty(Module.FlattenSession.prototype, 'setMaxOutputBytes', {value: function(limit) {
    const state = live.get(this);
    if (!state?.handle || state.kind !== 3) throw new TypeError('Invalid LightUSD receiver');
    if (arguments.length !== 1 || !Number.isInteger(limit) || limit <= 0 || limit > 0x40000000) {
      throw new RangeError('setMaxOutputBytes: expected an integer from 1 through 1 GiB');
    }
    ++state.busy;
    try {
      const status = Module['_lightusd_wasm_flatten_set_max_output_bytes'](state.handle, limit);
      return status === 0 ? {success: true} : {success: false, error: this.error()};
    } finally { --state.busy; }
  }});
  Object.defineProperty(Module.FlattenSession.prototype, 'maxOutputBytes', {value: function() {
    const state = live.get(this);
    if (!state?.handle || state.kind !== 3) throw new TypeError('Invalid LightUSD receiver');
    if (arguments.length !== 0) throw new TypeError('maxOutputBytes: wrong argument count');
    ++state.busy;
    try {
      const value = Module['_lightusd_wasm_flatten_max_output_bytes'](state.handle);
      if (value < 0) throw new TypeError('Invalid LightUSD receiver');
      return value;
    } finally { --state.busy; }
  }});
  Object.defineProperty(Module.FlattenSession.prototype, 'inputBytes', {value: function() {
    const state = live.get(this);
    if (!state?.handle || state.kind !== 3) throw new TypeError('Invalid LightUSD receiver');
    if (arguments.length !== 0) throw new TypeError('inputBytes: wrong argument count');
    ++state.busy;
    try {
      const value = Module['_lightusd_wasm_flatten_input_bytes'](state.handle);
      if (value < 0) throw new TypeError('Invalid LightUSD receiver');
      return value;
    } finally { --state.busy; }
  }});
  Object.defineProperty(Module.FlattenSession.prototype, 'begin', {value: function(root, name, lazyArrays) {
    const state = live.get(this);
    if (!state?.handle || state.kind !== 3) throw new TypeError('Invalid LightUSD receiver');
    if (arguments.length !== 3) throw new TypeError('begin: wrong argument count');
    if (!ArrayBuffer.isView(root)) throw new TypeError('begin: expected byte view');
    if (typeof name !== 'string') throw new TypeError('begin: expected string name');
    const bytes = new Uint8Array(root.buffer, root.byteOffset, root.byteLength);
    if (bytes.length > 0x40000000) throw new RangeError('begin: root exceeds 1 GiB limit');
    if (bytes.length > this.maxInputBytes()) {
      return {success: false, error: 'Root exceeds configured aggregate input byte limit'};
    }
    const status = withFlattenBytes(state, name, bytes, (namePtr, nameSize, dataPtr, dataSize) =>
      Module['_lightusd_wasm_flatten_begin'](
        state.handle, dataPtr, dataSize, namePtr, nameSize, lazyArrays ? 1 : 0));
    return status ? {success: true, status: 'ready'}
                  : {success: false, error: this.error()};
  }});
  Object.defineProperty(Module.FlattenSession.prototype, 'provideLayer', {value: function(key, data) {
    const state = live.get(this);
    if (!state?.handle || state.kind !== 3) throw new TypeError('Invalid LightUSD receiver');
    if (arguments.length !== 2) throw new TypeError('provideLayer: wrong argument count');
    if (typeof key !== 'string') throw new TypeError('provideLayer: expected string key');
    if (!ArrayBuffer.isView(data)) throw new TypeError('provideLayer: expected byte view');
    const bytes = new Uint8Array(data.buffer, data.byteOffset, data.byteLength);
    if (bytes.length > 0x40000000) throw new RangeError('provideLayer: layer exceeds 1 GiB limit');
    let preflight = -1;
    withFlattenBytes(state, key, new Uint8Array(0), (keyPtr, keySize) => {
      preflight = Module['_lightusd_wasm_flatten_preflight_layer'](
        state.handle, keyPtr, keySize, bytes.length);
      return 0;
    });
    if (preflight < 0) return {success: false, error: this.error()};
    const status = withFlattenBytes(state, key, bytes, (keyPtr, keySize, dataPtr, dataSize) =>
      Module['_lightusd_wasm_flatten_provide_layer'](
        state.handle, keyPtr, keySize, dataPtr, dataSize));
    return status ? {success: true} : {success: false, error: this.error()};
  }});
  Object.defineProperty(Module.FlattenSession.prototype, 'addSublayer', {value: function(path) {
    const state = live.get(this);
    if (!state?.handle || state.kind !== 3) throw new TypeError('Invalid LightUSD receiver');
    if (arguments.length !== 1 || typeof path !== 'string' || path.length === 0) {
      throw new TypeError('addSublayer: expected one non-empty path');
    }
    if (flattenEncoder.encode(path).length > (1 << 20)) {
      throw new RangeError('addSublayer: path exceeds 1 MiB');
    }
    const status = withFlattenBytes(state, path, new Uint8Array(0),
      (pathPtr, pathSize) => Module['_lightusd_wasm_flatten_add_sublayer'](
        state.handle, pathPtr, pathSize));
    return status === 1 ? {success: true} : {success: false, error: this.error()};
  }});
  Object.defineProperty(Module.FlattenSession.prototype, 'addPrimArc', {value: function(kind, primPath, assetPath, targetPath, listOp = 'explicit') {
    const state = live.get(this);
    if (!state?.handle || state.kind !== 3) throw new TypeError('Invalid LightUSD receiver');
    const listOps = {explicit: 0, add: 1, prepend: 2, append: 3, delete: 4, reorder: 5};
    if ((arguments.length !== 4 && arguments.length !== 5) ||
        !Number.isInteger(kind) || kind < 0 || kind > 3 ||
        typeof primPath !== 'string' || typeof assetPath !== 'string' ||
        typeof targetPath !== 'string' || primPath.length === 0 || targetPath.length === 0 ||
        !Object.prototype.hasOwnProperty.call(listOps, listOp)) {
      throw new TypeError('addPrimArc: expected kind, prim path, asset path, target path, and optional list-op');
    }
    const primBytes = flattenEncoder.encode(primPath);
    const assetBytes = flattenEncoder.encode(assetPath);
    const targetBytes = flattenEncoder.encode(targetPath);
    if (primBytes.length > (1 << 20) || assetBytes.length > (1 << 20) ||
        targetBytes.length > (1 << 20)) {
      throw new RangeError('addPrimArc: an arc path exceeds 1 MiB');
    }
    const payload = new Uint8Array(assetBytes.length + targetBytes.length);
    payload.set(assetBytes);
    payload.set(targetBytes, assetBytes.length);
    const status = withFlattenBytes(state, primPath, payload,
      (primPtr, primSize, dataPtr) => {
        const targetPtr = typeof dataPtr === 'bigint'
          ? dataPtr + BigInt(assetBytes.length) : dataPtr + assetBytes.length;
        return Module['_lightusd_wasm_flatten_add_prim_arc'](
          state.handle, kind, listOps[listOp], primPtr, primSize, dataPtr, assetBytes.length,
          targetPtr, targetBytes.length);
      });
    return status === 1 ? {success: true} : {success: false, error: this.error()};
  }});
  Object.defineProperty(Module.FlattenSession.prototype, 'setCompositionMask', {value: function(mask) {
    const state = live.get(this);
    if (!state?.handle || state.kind !== 3) throw new TypeError('Invalid LightUSD receiver');
    if (arguments.length !== 1 || !Number.isInteger(mask) || mask < 0 || mask > 63)
      throw new TypeError('setCompositionMask: expected an integer in [0,63]');
    const status = Module['_lightusd_wasm_flatten_set_composition_mask'](state.handle, mask);
    if (status !== 1) throw new RangeError('setCompositionMask: ' + this.error());
    return {success: true};
  }});
  Object.defineProperty(Module.FlattenSession.prototype, 'setRebaseAssetPaths', {value: function(enabled) {
    const state = live.get(this);
    if (!state?.handle || state.kind !== 3) throw new TypeError('Invalid LightUSD receiver');
    if (arguments.length !== 1 || typeof enabled !== 'boolean') {
      throw new TypeError('setRebaseAssetPaths: expected one boolean');
    }
    const status = Module['_lightusd_wasm_flatten_set_rebase_asset_paths'](state.handle, Number(enabled));
    if (status !== 1) throw new RangeError('setRebaseAssetPaths: ' + this.error());
    return {success: true};
  }});
  Object.defineProperty(Module.FlattenSession.prototype, 'setCollectPrimInfo', {value: function(enabled) {
    const state = live.get(this);
    if (!state?.handle || state.kind !== 3) throw new TypeError('Invalid LightUSD receiver');
    if (arguments.length !== 1 || typeof enabled !== 'boolean') throw new TypeError('setCollectPrimInfo: expected a boolean');
    const status = Module['_lightusd_wasm_flatten_set_collect_prim_info'](state.handle, Number(enabled));
    if (status !== 1) throw new RangeError('setCollectPrimInfo: ' + this.error());
    return {success: true};
  }});
  Object.defineProperty(Module.FlattenSession.prototype, 'setAssetPathRemap', {value: function(remap) {
    const state = live.get(this);
    if (!state?.handle || state.kind !== 3) throw new TypeError('Invalid LightUSD receiver');
    if (arguments.length !== 1) throw new TypeError('setAssetPathRemap: wrong argument count');
    const bytes = flattenAssetRemapJSON(remap, 'setAssetPathRemap');
    const status = withFlattenBytes(state, '', bytes,
      (_base, _nameSize, data, size) =>
        Module['_lightusd_wasm_flatten_set_asset_path_remap'](
          state.handle, data, size));
    if (status !== 1) throw new RangeError('setAssetPathRemap: ' + this.error());
    return {success: true};
  }});
  Object.defineProperty(Module.FlattenSession.prototype, 'remapLayerAssetPaths', {value: function(remap) {
    const state = live.get(this);
    if (!state?.handle || state.kind !== 3) throw new TypeError('Invalid LightUSD receiver');
    if (arguments.length !== 1) throw new TypeError('remapLayerAssetPaths: wrong argument count');
    const bytes = flattenAssetRemapJSON(remap, 'remapLayerAssetPaths');
    const count = withFlattenBytes(state, '', bytes,
      (_base, _nameSize, data, size) =>
        Module['_lightusd_wasm_flatten_remap_layer_asset_paths'](
          state.handle, data, size), true);
    if (count < 0) throw new RangeError('remapLayerAssetPaths: ' + this.error());
    return count;
  }});
  Object.defineProperty(Module.FlattenSession.prototype, 'setVariantOverride', {value: function(key, selection) {
    const state = live.get(this);
    if (!state?.handle || state.kind !== 3) throw new TypeError('Invalid LightUSD receiver');
    if (arguments.length !== 2) throw new TypeError('setVariantOverride: wrong argument count');
    if (typeof key !== 'string' || typeof selection !== 'string') {
      throw new TypeError('setVariantOverride: expected strings');
    }
    withFlattenBytes(state, key, flattenEncoder.encode(selection),
      (keyPtr, keySize, valuePtr, valueSize) =>
        Module['_lightusd_wasm_flatten_set_variant'](
          state.handle, keyPtr, keySize, valuePtr, valueSize));
    return {success: true};
  }});
  Object.defineProperty(Module.FlattenSession.prototype, 'end', {value: function() {
    const state = live.get(this);
    if (!state?.handle || state.kind !== 3) throw new TypeError('Invalid LightUSD receiver');
    if (arguments.length !== 0) throw new TypeError('end: wrong argument count');
    ++state.busy;
    try {
      if (Module['_lightusd_wasm_flatten_end'](state.handle) !== 0) {
        throw new TypeError('Invalid LightUSD receiver');
      }
    } finally { --state.busy; }
  }});
  const flattenCallbacks = new Map();
  let flattenCallbackId = 1;
  Module['__lightusdFlattenEmit'] = (id, offset, size) => {
    const entry = flattenCallbacks.get(id);
    if (!entry) return 0;
    try {
      return entry.callback(new Uint8Array(Module.HEAPU8.buffer, offset, size)) === false ? 0 : 1;
    } catch (error) {
      entry.error = error;
      entry.errorSet = true;
      return 0;
    }
  };
  Object.defineProperty(Module.FlattenSession.prototype, 'step', {value: function(callback) {
    const state = live.get(this);
    if (!state?.handle || state.kind !== 3) throw new TypeError('Invalid LightUSD receiver');
    if (arguments.length !== 1) throw new TypeError('step: wrong argument count');
    if (callback != null && typeof callback !== 'function') {
      throw new TypeError('step: expected callback or null');
    }
    let callbackId = 0;
    let entry;
    if (callback != null) {
      do {
        callbackId = flattenCallbackId++ >>> 0;
      } while (callbackId === 0 || flattenCallbacks.has(callbackId));
      entry = {callback, error: null, errorSet: false};
      flattenCallbacks.set(callbackId, entry);
    }
    ++state.busy;
    let ptr = 0;
    try {
      ptr = Module['_lightusd_wasm_alloc'](80);
      if (!ptr) throw new RangeError('step: allocation failed');
      new DataView(Module.HEAPU8.buffer).setUint32(Number(ptr), 80, true);
      let result;
      try { result = Module['_lightusd_wasm_flatten_step'](state.handle, callbackId, ptr); }
      catch (error) {
        if (!(error instanceof TypeError)) throw error;
        result = Module['_lightusd_wasm_flatten_step'](state.handle, callbackId, BigInt(ptr));
      }
      if (entry?.errorSet) throw entry.error;
      if (result !== 0) throw new RangeError('step: query failed');
      const info = new DataView(Module.HEAPU8.buffer, Number(ptr), 80);
      const status = info.getInt32(4, true);
      const assetCount = info.getUint32(8, true);
      const compositionErrorCount = info.getUint32(12, true);
      const layerDependencyCount = Module[
        '_lightusd_wasm_flatten_layer_dependency_count'](state.handle);
      if (layerDependencyCount < 0) throw new RangeError('step: dependency query failed');
      const stats = {
        inputBytes: info.getFloat64(16, true), outputBytes: info.getFloat64(24, true),
        primCount: info.getFloat64(32, true), arraysPassedThrough: info.getFloat64(40, true),
        arraysReencoded: info.getFloat64(48, true), readMs: info.getFloat64(56, true),
        composeMs: info.getFloat64(64, true), writeMs: info.getFloat64(72, true)
      };
      const copy = (kind, index) => {
        let buffer = 0;
        try {
          const query = (p, cap) => {
            try { return Module['_lightusd_wasm_flatten_step_buffer'](
              state.handle, kind, index, p, cap); }
            catch (error) {
              if (!(error instanceof TypeError)) throw error;
              return Module['_lightusd_wasm_flatten_step_buffer'](
                state.handle, kind, index, BigInt(p), cap);
            }
          };
          const bytes = query(0, 0);
          if (bytes < 0) throw new RangeError('step: invalid output buffer');
          if (bytes === 0) return new Uint8Array(0);
          buffer = Module['_lightusd_wasm_alloc'](bytes);
          if (!buffer) throw new RangeError('step: output allocation failed');
          if (query(buffer, bytes) !== bytes) throw new RangeError('step: output changed');
          return new Uint8Array(Module.HEAPU8.buffer, Number(buffer), bytes).slice();
        } finally {
          if (buffer) Module['_lightusd_wasm_free'](buffer);
        }
      };
      if (status === -1) return {success: false, error: this.error()};
      const copyCompositionErrors = () => {
        const errors = [];
        for (let i = 0; i < compositionErrorCount; ++i) {
          errors.push(flattenDecoder.decode(copy(3, i)));
        }
        return errors;
      };
      const copyLayerDependencies = () => {
        const dependencies = [];
        for (let i = 0; i < layerDependencyCount; ++i) {
          dependencies.push(flattenDecoder.decode(copy(4, i)));
        }
        return dependencies;
      };
      const attachLayerDependencies = result => {
        if (layerDependencyCount) {
          result.layerDependencies = copyLayerDependencies();
          result.layerDependencyCount = layerDependencyCount;
        }
        return result;
      };
      if (status === 0) {
        const failure = {success: false, status: 'error', error: this.error()};
        if (compositionErrorCount) {
          failure.compositionErrors = copyCompositionErrors();
          failure.compositionErrorCount = compositionErrorCount;
        }
        return attachLayerDependencies(failure);
      }
      if (status === 1) return attachLayerDependencies({success: true, status: 'ready'});
      if (status === 2) {
        return attachLayerDependencies({success: true, status: 'need-layer',
          key: flattenDecoder.decode(copy(1, 0))});
      }
      if (status !== 3) throw new RangeError('step: invalid status');
      const output = {success: true, status: 'done'};
      try {
        const bytes = copy(5, 0);
        if (bytes.length) output.variants = JSON.parse(flattenDecoder.decode(bytes));
      } catch (error) {
        // Older core modules do not expose variant observations.
        if (!(error instanceof RangeError) || error.message !== 'step: invalid output buffer') throw error;
      }
      if (!callbackId) output.data = copy(0, 0);
      Object.assign(output, stats);
      output.assetPaths = [];
      for (let i = 0; i < assetCount; ++i) {
        output.assetPaths.push(flattenDecoder.decode(copy(2, i)));
      }
      output.assetPathCount = assetCount;
      if (compositionErrorCount) {
        output.compositionErrors = copyCompositionErrors();
        output.compositionErrorCount = compositionErrorCount;
      }
      return attachLayerDependencies(output);
    } finally {
      Module['_lightusd_wasm_flatten_release_step'](state.handle);
      if (ptr) Module['_lightusd_wasm_free'](ptr);
      if (callbackId) flattenCallbacks.delete(callbackId);
      --state.busy;
    }
  }});
  const renderErrorDecoder = new TextDecoder();
  Object.defineProperty(Module.RenderStream.prototype, 'error', {value: function() {
    const state = live.get(this);
    if (!state?.handle || state.kind !== 4) throw new TypeError('Invalid LightUSD receiver');
    if (arguments.length !== 0) throw new TypeError('error: wrong argument count');
    ++state.busy;
    let ptr = 0;
    try {
      const query = (p, cap) => {
        try { return Module['_lightusd_wasm_render_error'](state.handle, p, cap); }
        catch (error) {
          if (!(error instanceof TypeError)) throw error;
          return Module['_lightusd_wasm_render_error'](state.handle, BigInt(p), cap);
        }
      };
      const bytes = query(0, 0);
      if (bytes < 0) throw new TypeError('Invalid LightUSD receiver');
      if (bytes === 0) return '';
      ptr = Module['_lightusd_wasm_alloc'](bytes + 1);
      if (!ptr) throw new RangeError('error: allocation failed');
      if (query(ptr, bytes + 1) !== bytes) throw new RangeError('error: text changed');
      return renderErrorDecoder.decode(new Uint8Array(
        Module.HEAPU8.buffer, Number(ptr), bytes));
    } finally {
      if (ptr) Module['_lightusd_wasm_free'](ptr);
      --state.busy;
    }
  }});
  Object.defineProperty(Module.RenderStream.prototype, 'warning', {value: function() {
    const state = live.get(this);
    if (!state?.handle || state.kind !== 4) throw new TypeError('Invalid LightUSD receiver');
    if (arguments.length !== 0) throw new TypeError('warning: wrong argument count');
    ++state.busy;
    let ptr = 0;
    try {
      const query = (p, cap) => {
        try { return Module['_lightusd_wasm_render_warning'](state.handle, p, cap); }
        catch (error) {
          if (!(error instanceof TypeError)) throw error;
          return Module['_lightusd_wasm_render_warning'](state.handle, BigInt(p), cap);
        }
      };
      const bytes = query(0, 0);
      if (bytes < 0) throw new TypeError('Invalid LightUSD receiver');
      if (bytes === 0) return '';
      ptr = Module['_lightusd_wasm_alloc'](bytes + 1);
      if (!ptr) throw new RangeError('warning: allocation failed');
      if (query(ptr, bytes + 1) !== bytes) throw new RangeError('warning: text changed');
      return renderErrorDecoder.decode(new Uint8Array(
        Module.HEAPU8.buffer, Number(ptr), bytes));
    } finally {
      if (ptr) Module['_lightusd_wasm_free'](ptr);
      --state.busy;
    }
  }});
  Object.defineProperty(Module.RenderStream.prototype, 'warn', {value: function() {
    if (arguments.length) throw new TypeError('warn: wrong argument count');
    return this.warning();
  }});
  Object.defineProperty(Module.RenderStream.prototype, 'ok', {value: function() {
    const state = live.get(this);
    if (!state?.handle || state.kind !== 4) throw new TypeError('Invalid LightUSD receiver');
    if (arguments.length) throw new TypeError('ok: wrong argument count');
    ++state.busy;
    try {
      const loaded = Module['_lightusd_wasm_render_loaded'](state.handle);
      if (loaded !== 0 && loaded !== 1) throw new RangeError('ok: state query failed');
      return loaded === 1;
    } finally { --state.busy; }
  }});

  // Shared with the remaining render API post-JS file.
  Module.__renderApiShared = {renderErrorDecoder};
})();
