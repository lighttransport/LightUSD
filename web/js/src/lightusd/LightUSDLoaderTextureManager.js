// SPDX-License-Identifier: Apache-2.0
// Texture-loading manager for the native texture-ID pipeline. The shared
// lifecycle lives in TextureLoadingManager.js; only these hooks are path
// specific. Kept in its own module so LightUSDLoaderUtils can focus on the
// loader/material helpers.
import * as THREE from 'three';
import {
  installTextureColorTransform,
  textureColorTransform
} from './ColorSpaceUtils.js';
import {TextureLoadingManager as BaseTextureLoadingManager} from './TextureLoadingManager.js';
import {LightUSDLoaderUtils} from './LightUSDLoaderUtils.js';

const nativeTextureDriver = {
  alreadyLoadingThrows: false,
  resetAborts: false,
  reset(manager) {
    manager.isLoading = false;
    manager.textureSignatureCache.clear();
    manager.aborted = false;
  },
  defaultConcurrency: () => LightUSDLoaderUtils.defaultTextureConcurrency(),
  queue(manager, material, mapProperty, textureId, usdScene, options = {}) {
        const cacheKey = LightUSDLoaderUtils.textureCacheKey(
            textureId, usdScene, mapProperty, manager.textureSignatureCache);
        const key = `${cacheKey}:${options.sourceFileName || ''}`;
        let task = manager.taskMap.get(key);
        if (!task) {
            task = {
                cacheKey,
                mapProperty,
                textureId,
                usdScene,
                options,
                bindings: [],
                status: 'pending'
            };
            manager.taskMap.set(key, task);
            manager.queue.push(task);
        }
        // Multiple map properties may intentionally share one packed source
        // image (for example roughness=G and metallic=B). Keep the decode task
        // deduplicated, but retain the destination property per binding.
        task.bindings.push({ material, mapProperty, options });
        manager.total = manager.queue.length;
    },
  status(manager) {
    return {
      total: manager.total, loaded: manager.loaded, failed: manager.failed,
      pending: manager.total - manager.loaded - manager.failed,
      percentage: manager.total > 0 ? (manager.loaded + manager.failed) / manager.total * 100 : 100,
      isLoading: manager.isLoading,
      isComplete: manager.loaded + manager.failed >= manager.total && !manager.isLoading
    };
  },
  initialProgress(manager) {
    return {
      loaded: 0, failed: 0, total: manager.total, pending: manager.total,
      percentage: 0, currentTexture: null, isStart: true, isComplete: manager.total === 0
    };
  },
  initialYield: () => new Promise(resolve => requestAnimationFrame(resolve)),
  yield: () => new Promise(resolve => requestAnimationFrame(resolve)),
  taskProgress(manager, task) {
    return {
      loaded: manager.loaded, failed: manager.failed, total: manager.total,
      pending: manager.total - manager.loaded - manager.failed,
      percentage: manager.total > 0 ? (manager.loaded + manager.failed) / manager.total * 100 : 100,
      currentTexture: `${task.mapProperty} (${task.textureId})`,
      isComplete: manager.loaded + manager.failed >= manager.total
    };
  },
  finalProgress(manager) {
    return {
      loaded: manager.loaded, failed: manager.failed, total: manager.total,
      pending: 0, percentage: 100, currentTexture: null, isComplete: true
    };
  },
  load(manager, task, {loadTexture}) {
    const {mapProperty, textureId, usdScene} = task;
    const cacheKey = task.cacheKey ||
        LightUSDLoaderUtils.textureCacheKey(textureId, usdScene, mapProperty, manager.textureSignatureCache);
    let promise = manager.promiseCache.get(cacheKey);
    if (!promise) {
      promise = loadTexture
        ? loadTexture(textureId, usdScene, mapProperty)
        : LightUSDLoaderUtils.getTextureFromUSD(usdScene, textureId, mapProperty);
      manager.promiseCache.set(cacheKey, promise);
    }
    return promise;
  },
  apply(manager, binding, task, texture, {onTextureLoaded}) {
    const {mapProperty, textureId, usdScene} = task;
    const bindingMapProperty = binding.mapProperty || mapProperty;
    const colorMetadata = LightUSDLoaderUtils.textureColorMetadata(textureId, usdScene);
    const authoredColorSpace = LightUSDLoaderUtils.textureSourceColorSpace(
        textureId, usdScene, colorMetadata);
    LightUSDLoaderUtils.applyTextureMapDefaults(
        texture, mapProperty, authoredColorSpace, colorMetadata);
    installTextureColorTransform(
        binding.material, bindingMapProperty,
        textureColorTransform(authoredColorSpace, 'lin_rec709_scene', colorMetadata));
    binding.material[bindingMapProperty] = texture;
    const bindingOptions = binding.options || {};
    if (bindingOptions.normalScale !== undefined && bindingMapProperty === 'normalMap' &&
        binding.material.normalScale) {
        binding.material.normalScale.set(bindingOptions.normalScale, bindingOptions.normalScale);
    }
    binding.material.needsUpdate = true;
    if (onTextureLoaded) onTextureLoaded(binding.material, bindingMapProperty, texture);
  },
  onError(manager, task, error) {
    const isUnsupportedUDIM = error?.name === 'UnsupportedUDIMTextureError';
    const isUnsupportedFormat = error?.name === 'UnsupportedTextureFormatError';
    const detail = {
        ...LightUSDLoaderUtils.textureDebugInfo(
            task.textureId, task.usdScene, task.mapProperty,
            (task.options || {}).sourceFileName || ''),
        error: LightUSDLoaderUtils.textureLoadErrorInfo(error)
    };
    console.warn(
        isUnsupportedUDIM ?
            `Unsupported UDIM texture for ${task.mapProperty}; skipping texture fetch` :
            isUnsupportedFormat ?
                `Unsupported texture format for ${task.mapProperty}; skipping texture fetch` :
                `Failed to load texture ${task.textureId} for ${task.mapProperty}`,
        JSON.stringify(detail)
    );
  }
};

// One manager implementation; this module only supplies its path hooks.
export function TextureLoadingManager() {
  return new BaseTextureLoadingManager(nativeTextureDriver);
}



