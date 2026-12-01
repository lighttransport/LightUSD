// SPDX-License-Identifier: Apache-2.0
import { packScene } from './scene.js';
self.onmessage = async ({ data }) => {
  try {
    const topology = data.options?.lightRT
      ? await (await import('./lightrt-scene.js')).buildLightRTTopology(data.scene)
      : undefined;
    const packed = packScene(data.scene, { ...data.options, topology });
    self.postMessage({ packed }, [packed.nodeData.buffer, packed.triangleData.buffer]);
  } catch (e) { self.postMessage({ error: e.message }); }
};
