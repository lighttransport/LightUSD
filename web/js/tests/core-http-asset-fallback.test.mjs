import assert from 'node:assert/strict';
import { flattenOverHttp } from '../http-asset-resolver.js';
import { parseUSDZEntries } from '../src/usdzconvert.js';

const encode = (value) => new TextEncoder().encode(value);
const requested = [];
let provided = false;

class FlattenSession {
  setRebaseAssetPaths(enabled) { assert.equal(enabled,true); }
  setAssetPathRemap(remap) { this.remap=remap; }
  begin() { return { success: true }; }
  step() {
    return provided
      ? { success: true, status: 'done', data: encode('PXR-USDC'), assetPaths: [] }
      : { success: true, status: 'need-layer', key: 'assets/dep.usda' };
  }
  provideLayer(key, bytes) {
    assert.equal(key, 'assets/dep.usda');
    assert.match(new TextDecoder().decode(bytes), /^#usda 1\.0/);
    provided = true;
    return { success: true };
  }
  end() {}
  delete() {}
}

const resolver = {
  async resolveAsync(path) {
    requested.push(path);
    if (path === 'assets/dep.usda') return [path, encode('<!doctype html><html>fallback</html>'), path];
    if (path === 'dep.usda') return [path, encode('#usda 1.0\n'), path];
    throw new Error(`Unexpected asset request: ${path}`);
  },
  setAsset() {},
};

const result = await flattenOverHttp({
  renderer: { native: { FlattenSession: FlattenSession } },
  rootBytes: encode('#usda 1.0\n'),
  filename: 'root.usda',
  resolver,
});
assert.deepEqual(requested, ['assets/dep.usda', 'dep.usda']);
assert.equal(provided, true);
assert.equal(parseUSDZEntries(result.usdz)[0].name, 'root.usdc');
const batches = [];
class AssetSession extends FlattenSession {
  step() { return {success:true, status:'done', data:encode('PXR-USDC'), assetPaths:['first.png','missing.png','second.png']}; }
}
await flattenOverHttp({
  renderer:{native:{FlattenSession:AssetSession}}, rootBytes:encode('#usda 1.0\n'), filename:'root.usda',
  resolver:{setAsset() {}, async resolveAsync(path) {
    if (path.includes('missing')) throw Error('missing');
    return [path, encode('image'), path];
  }},
  onProgress: info => batches.push([info.completedFiles, info.totalFiles]),
});
assert.deepEqual(batches, [[0,3],[1,3],[2,3],[3,3]]);
console.log('ok - core HTTP flatten rejects an HTML fallback and resolves a prefixed dependency');
