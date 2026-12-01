import assert from 'node:assert/strict';
import {formatLoadTimings, formatConversionTimings, createFrameDiagnostics} from '../src/viewer-diagnostics.js';
assert.equal(formatLoadTimings({download:100, composition:200, conversion:300, build:400, total:1000}),
  'Download 0.10 s · Compose 0.20 s · Convert 0.30 s · Build 0.40 s · Interactive 1.00 s');
assert.equal(formatConversionTimings({nativeBeginMs:12, meshCopyMs:20}), 'native 0.01 s · meshes 0.02 s');
const diagnostics = createFrameDiagnostics();
const renderer = {info:{render:{calls:3, triangles:42}, memory:{geometries:2,textures:1}}};
const result = diagnostics.sample({frame:5,mixer:1,render:3,now:1000,renderer,clip:'walk',tracks:4,multiDraw:true});
assert.match(result, /CPU\/frame 5\.0 ms.*draws 3.*triangles 42.*walk \(4 tracks\)/);
assert.equal(diagnostics.sample({frame:5,mixer:1,render:3,now:1010,renderer,tracks:0,multiDraw:false}), null);
console.log('PASS: shared timing formatting and sampled frame diagnostics');
