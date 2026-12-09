// SPDX-License-Identifier: Apache-2.0
// Feature factories are imported by name at runtime, including inside Workers.
// Keep complete JS/WASM distributions beside the generated application chunks.
import {createHash} from 'node:crypto';
import path from 'node:path';
import {access,copyFile,mkdir,readFile} from 'node:fs/promises';

const wasmProductNames = [
  'lightusd', 'lightusd_tydra', 'lightusd_geometry', 'lightusd_raytrace',
  'lightusd_validator', 'lightusd_exr',
];

export function annotateWasmFeatureImports(sourceDir) {
  const loaders = new Set(['lightusd.js', 'lightusd_64.js', 'lightusd_tydra.js', 'lightusd_tydra_64.js']);
  return {
    name: 'annotate-wasm-feature-imports',
    apply: 'serve',
    enforce: 'pre',
    transform(code, id) {
      const file = path.relative(sourceDir, id.split('?')[0]);
      if (!loaders.has(file)) return null;
      // Emscripten's optimizer strips the annotation in core-api.js.
      // Feature factories are resolved at runtime through locateFeature.
      const annotated = code.replace(/\bimport\(\s*url\s*\)/g, 'import(/* @vite-ignore */ url)');
      return annotated === code ? null : {code: annotated, map: null};
    },
  };
}

async function present(filename) {
  try {await access(filename);return true;}
  catch(error){if(error.code==='ENOENT')return false;throw error;}
}

export async function localWasmProductsBuildId(sourceDir) {
  const includeMemory64 = await present(path.join(sourceDir,'lightusd_64.js')) ||
    await present(path.join(sourceDir,'lightusd_64.wasm'));
  const hash = createHash('sha256');
  try {
    for (const name of wasmProductNames) {
      const product = includeMemory64 ? [`${name}_64`, name] : [name];
      for (const productName of product) {
        for (const extension of ['js','wasm']) {
          const filename = `${productName}.${extension}`;
          hash.update(filename);
          hash.update(await readFile(path.join(sourceDir,filename)));
        }
      }
    }
  } catch (error) {
    if (error.code === 'ENOENT') return 'unavailable';
    throw error;
  }
  return `sha256:${hash.digest('hex').slice(0,16)}`;
}

export function copyLocalWasmProducts(sourceDir,{includeMCP=false}={}) {
  return {name:'copy-local-wasm-products',apply:'build',async writeBundle(output) {
    const assetsDir=path.join(output.dir || 'dist','assets');
    await mkdir(assetsDir,{recursive:true});
    const copyPair=async name=>{
      for(const extension of ['js','wasm']) {
        const filename=`${name}.${extension}`;
        await copyFile(path.join(sourceDir,filename),path.join(assetsDir,filename));
      }
    };
    for(const name of wasmProductNames)await copyPair(name);
    // A built memory64 core requires its matching optional feature factories.
    // Missing halves fail the build instead of producing runtime 404s.
    if(await present(path.join(sourceDir,'lightusd_64.js')) ||
       await present(path.join(sourceDir,'lightusd_64.wasm')))
      for(const name of wasmProductNames)await copyPair(name+'_64');
    if(includeMCP) {
      await copyPair('lightusd_mcp');
      if(await present(path.join(sourceDir,'lightusd_mcp_64.js')) ||
         await present(path.join(sourceDir,'lightusd_mcp_64.wasm')))
        await copyPair('lightusd_mcp_64');
    }
  }};
}
