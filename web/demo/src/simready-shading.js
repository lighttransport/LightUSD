import * as THREE from 'three';
import { KTX2Loader } from 'three/addons/loaders/KTX2Loader.js';
import { RoomEnvironment } from 'three/addons/environments/RoomEnvironment.js';
import basisJs from '../node_modules/three/examples/jsm/libs/basis/basis_transcoder.js?url';
import basisWasm from '../node_modules/three/examples/jsm/libs/basis/basis_transcoder.wasm?url';
import { read as readKTX } from 'three/addons/libs/ktx-parse.module.js';

export function createSimReadyShading(scene, renderer) {
  const room = new RoomEnvironment();
  const pmrem = new THREE.PMREMGenerator(renderer);
  const environment = pmrem.fromScene(room, 0.04, 0.1, 100, { size: 128 });
  scene.environment = environment.texture;
  room.dispose();
  pmrem.dispose();

  const manager = new THREE.LoadingManager().setURLModifier(url => {
    if (url.endsWith('/basis_transcoder.js')) return basisJs;
    if (url.endsWith('/basis_transcoder.wasm')) return basisWasm;
    return url;
  });
  let decoder;

  return {
    async loadTexture(task, resolver, allowed, signal) {
      const url = new URL(task.assetPath, resolver.baseUrl);
      const path = url.href.slice(resolver.baseUrl.length);
      if (!url.href.startsWith(resolver.baseUrl) || !allowed.includes(path)) {
        throw new Error('Texture is absent from the tier-one manifest');
      }
      const [, bytes] = await resolver.resolveAsync(path);
      signal.throwIfAborted();
      if (bytes.byteLength < 80) throw new Error('Invalid KTX2 header');
      const header = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
      const width = header.getUint32(20, true);
      const height = header.getUint32(24, true);
      if (!width || !height || width > renderer.capabilities.maxTextureSize ||
          height > renderer.capabilities.maxTextureSize || header.getUint32(40, true) > 16) {
        throw new Error('Unsupported KTX2 dimensions');
      }
      const buffer = bytes.slice().buffer;
      const orientation = readKTX(new Uint8Array(buffer)).keyValue.KTXorientation || 'rd';
      if (orientation !== 'rd' && orientation !== 'ru') throw new Error('Unsupported KTX2 orientation');
      decoder ??= new KTX2Loader(manager).setTranscoderPath('./').setWorkerLimit(2).detectSupport(renderer);
      const texture = await new Promise((resolve, reject) => decoder.parse(buffer, resolve, reject));
      if (signal.aborted) {
        texture.dispose();
        signal.throwIfAborted();
      }
      texture.name = path;
      texture.colorSpace = task.colorRole === 'color' ? THREE.SRGBColorSpace : THREE.NoColorSpace;
      texture.wrapS = task.wrapS;
      texture.wrapT = task.wrapT;
      if (orientation === 'rd') {
        texture.userData.flipTextureV = true;
        texture.matrix.set(1, 0, 0, 0, -1, 1, 0, 0, 1);
        texture.matrixAutoUpdate = false;
      }
      texture.needsUpdate = true;
      return texture;
    },
    dispose() {
      scene.environment = null;
      environment.dispose();
      decoder?.dispose();
    },
  };
}
