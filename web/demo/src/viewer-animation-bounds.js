// SPDX-License-Identifier: Apache-2.0
import * as THREE from 'three';
import {computeViewerBounds, createViewerBoundsSampler} from './viewer-bounds.js';

// scheduler.yield() can repeatedly prioritize its continuation and starve
// timer observers. MessageChannel yields as a regular task without the 4 ms
// nested-timer clamp; fall back to a timer where MessageChannel is unavailable.
let channel, pending = [];
const yieldToUI = () => new Promise(resolve => {
  if (typeof MessageChannel === 'undefined') { setTimeout(resolve, 0); return; }
  if (!channel) {
    channel = new MessageChannel();
    channel.port1.onmessage = () => pending.shift()?.();
    channel.port1.unref?.(); channel.port2.unref?.();
  }
  pending.push(resolve); channel.port2.postMessage(0);
});

// Sample the same poses as the synchronous full-motion calculation, but
// periodically yield so input, progress and cancellation remain responsive.
export async function sampleAnimationBounds({root, mixer, actions, useCachedStaticBounds = false,
  isCancelled = () => false, onProgress = () => {}, yieldControl = yieldToUI, sliceMs = 8}) {
  const snapshots = actions.map(action => ({time:action.time, enabled:action.enabled, paused:action.paused,
    weight:action.getEffectiveWeight(), scheduled:action.isScheduled()}));
  const result = new THREE.Box3();
  const fixedBoundsCache = new WeakMap();
  let lastYield = performance.now(), lastProgress = 0;
  actions.forEach(action => action.stop());
  try {
    for (let clipIndex = 0; clipIndex < actions.length; clipIndex++) {
      const action = actions[clipIndex], duration = Math.max(action.getClip().duration, 0);
      action.reset().play(); action.enabled = true; action.paused = false; action.setEffectiveWeight(1);
      let sampleBounds = () => computeViewerBounds(root);
      if (useCachedStaticBounds) {
        const targets = new Set();
        for (const track of action.getClip().tracks) targets.add(THREE.PropertyBinding.parseTrackName(track.name).nodeName);
        sampleBounds = createViewerBoundsSampler(root, {targets, fixedBoundsCache});
      }
      const samples = Math.max(2, Math.min(24, Math.ceil(duration) + 1));
      for (let index = 0; index < samples; index++) {
        if (isCancelled()) throw new DOMException('Load cancelled', 'AbortError');
        action.time = duration * index / (samples - 1); mixer.update(0); result.union(sampleBounds());
        const now = performance.now();
        if (now - lastProgress >= 100) { onProgress(clipIndex + 1, actions.length); lastProgress = now; }
        if (now - lastYield >= sliceMs) { await yieldControl(); lastYield = performance.now(); }
      }
      action.stop();
    }
    return result;
  } finally {
    actions.forEach((action, index) => {
      const saved = snapshots[index];
      action.reset(); action.enabled = saved.enabled; action.paused = saved.paused;
      action.setEffectiveWeight(saved.weight); action.time = saved.time;
      if (saved.scheduled) action.play();
    });
    mixer.update(0);
  }
}
