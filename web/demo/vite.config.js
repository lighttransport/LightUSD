import { defineConfig } from 'vite'
import { createHash } from 'node:crypto'
import { execFileSync } from 'node:child_process'
import { readFileSync, readdirSync } from 'node:fs'
import path from 'path'
import { annotateWasmFeatureImports, copyLocalWasmProducts, localWasmProductsBuildId } from '../build-utils.mjs'
import { compression } from 'vite-plugin-compression2'
import { assetDevServer } from './asset-dev-server.mjs'

function htmlBuildId(repoRoot, demoDir) {
  const supplied = process.env.LIGHTUSD_HTML_BUILD_ID || process.env.LIGHTUSD_BUILD_HASH || process.env.GITHUB_SHA
  if (supplied) return supplied.slice(0, 12)
  try {
    const revision = execFileSync('git', ['rev-parse', '--short=12', 'HEAD'], {
      cwd: repoRoot, encoding: 'utf8', stdio: ['ignore', 'pipe', 'ignore'],
    }).trim()
    const changes = execFileSync('git', ['status', '--porcelain', '--untracked-files=no'], {
      cwd: repoRoot, encoding: 'utf8', stdio: ['ignore', 'pipe', 'ignore'],
    }).trim()
    return `${revision}${changes ? '-dirty' : ''}`
  } catch {
    const hash = createHash('sha256')
    for (const relative of [
      'src/entries/usd-viewer.js', 'src/online-usd-viewer.js',
      'src/viewer-performance-settings.js', 'vite.config.js', '../build-utils.mjs',
    ]) {
      try { hash.update(readFileSync(path.join(demoDir, relative))) }
      catch { hash.update(`${relative}:missing`) }
    }
    return `src-${hash.digest('hex').slice(0, 12)}`
  }
}

// Do not minify(we want to make demo website simple)
// base: "./" => make asset path relative(required for static hosting of lightusd demo page at github pages)
export default defineConfig(async ({ command }) => {
  const pagesBuild = process.env.LIGHTUSD_PAGES_BUILD === '1';
  const assetRoot = command === 'serve' ? process.env.LIGHTUSD_ASSETS_ROOT : '';
  const lightusdRoot = path.resolve(__dirname, '../js/src/lightusd');
  const coreUtils = path.resolve(lightusdRoot, 'RenderSceneUtils.js');
  const repoRoot = path.resolve(__dirname, '../..');
  const htmlId = htmlBuildId(repoRoot, __dirname);
  const wasmId = await localWasmProductsBuildId(lightusdRoot);

  return {
    base: "./",
    define: {
      __LIGHTUSD_ASSETS_LOCAL__: JSON.stringify(Boolean(assetRoot)),
      __LIGHTUSD_HTML_BUILD_ID__: JSON.stringify(htmlId),
      __LIGHTUSD_WASM_BUILD_ID__: JSON.stringify(wasmId),
    },
    server: {
        fs: {
            allow: [__dirname, path.resolve(__dirname, '../js')],
        },
        headers: {
            'Cross-Origin-Opener-Policy': 'same-origin',
            'Cross-Origin-Embedder-Policy': 'require-corp',
        },
    },
    resolve: {
        alias: [
            { find: 'lightusd-core-demo-utils', replacement: coreUtils },
            { find: 'lightusd', replacement: lightusdRoot },
            { find: 'fzstd', replacement: path.resolve(__dirname, 'node_modules/fzstd') },
            { find: 'urdf-loader', replacement: path.resolve(__dirname, 'node_modules/urdf-loader') },
            { find: 'three/addons', replacement: path.resolve(__dirname, 'node_modules/three/examples/jsm') },
            { find: 'three', replacement: path.resolve(__dirname, 'node_modules/three') },
            { find: 'lightusd-js', replacement: path.resolve(__dirname, '../js') },
        ],
    },
    worker: { format: 'es' },
    build: {
        rollupOptions: {
          input: pagesBuild ? {
            main: path.resolve(__dirname, 'index.html'),
            validation: path.resolve(__dirname, 'validation.html'),
            usd_assets: path.resolve(__dirname, 'usd-assets.html'),
            usd_viewer: path.resolve(__dirname, 'usd-viewer.html'),
            webgpu_viewer: path.resolve(__dirname, 'webgpu-viewer.html'),
            openchess: path.resolve(__dirname, 'openchess.html'),
            simready_physics: path.resolve(__dirname, 'simready-physics.html'),
            physics_menagerie: path.resolve(__dirname, 'physics-menagerie.html'),
          } : {
            main: path.resolve(__dirname, 'index.html'),
            validation: path.resolve(__dirname, 'validation.html'),
            hair_fur: path.resolve(__dirname, 'hair-fur.html'),
            materialx_openchess: path.resolve(__dirname, 'materialx-openchess.html'),
            materialx_node: path.resolve(__dirname, 'materialx-node.html'),
            materialx_physical: path.resolve(__dirname, 'materialx-physical.html'),
            usdlux: path.resolve(__dirname, 'usdlux.html'),
            skinning: path.resolve(__dirname, 'skinning.html'),
            metahuman: path.resolve(__dirname, 'metahuman.html'),
            xform_skinning_animation: path.resolve(__dirname, 'xform-skinning-animation.html'),
            physics: path.resolve(__dirname, 'physics.html'),
            asset_resolver: path.resolve(__dirname, 'asset-resolver.html'),
            composition: path.resolve(__dirname, 'composition.html'),
            export_demo: path.resolve(__dirname, 'export.html'),
            usd_assets: path.resolve(__dirname, 'usd-assets.html'),
            usd_physics: path.resolve(__dirname, 'usd-physics.html'),
            material_editor: path.resolve(__dirname, 'material-editor.html'),
            animation_timeline: path.resolve(__dirname, 'animation-timeline.html'),
            usd_inspector: path.resolve(__dirname, 'usd-inspector.html'),
            composition_viz: path.resolve(__dirname, 'composition-viz.html'),
            streaming_viz: path.resolve(__dirname, 'streaming-viz.html'),
            viewer_toolkit: path.resolve(__dirname, 'viewer-toolkit.html'),
            usd_viewer: path.resolve(__dirname, 'usd-viewer.html'),
            webgpu_viewer: path.resolve(__dirname, 'webgpu-viewer.html'),
            openchess: path.resolve(__dirname, 'openchess.html'),
            simready_physics: path.resolve(__dirname, 'simready-physics.html'),
            physics_menagerie: path.resolve(__dirname, 'physics-menagerie.html'),
            animation_blending: path.resolve(__dirname, 'animation-blending.html'),
            procedural_usd: path.resolve(__dirname, 'procedural-usd.html'),
            usdz_packager: path.resolve(__dirname, 'usdz-packager.html'),
            usd_diff: path.resolve(__dirname, 'usd-diff.html'),
            backend_compare: path.resolve(__dirname, 'backend-compare.html'),
          },
        },
        minify: true,
        cssMinify: true,
    },
    optimizeDeps: {
        exclude: ['lightusd', '@lighttransport/mujoco-wasm', '@meimu/mutracer', '@meimu/mutracer/materialx'],
    },
    // Use only gzip here. Vite will emit the WASM referenced by the npm package.
    plugins: [
      annotateWasmFeatureImports(lightusdRoot),
      assetDevServer(assetRoot),
      {
        name: 'mutracer-notices',
        generateBundle() {
          const root = path.resolve(__dirname, 'node_modules/@meimu/mutracer');
          const files = ['LICENSE', 'THIRD_PARTY_NOTICES.md', 'oidn/weights/LICENSE.txt',
            ...readdirSync(path.join(root, 'LICENSES')).map(name => `LICENSES/${name}`)];
          for (const name of files) this.emitFile({
            type: 'asset', fileName: `licenses/mutracer/${name}`,
            source: readFileSync(path.join(root, name)),
          });
          this.emitFile({
            type: 'asset', fileName: 'licenses/oidn-webgpu/LICENSE',
            source: readFileSync(path.resolve(__dirname, 'node_modules/oidn-webgpu/LICENSE')),
          });
        },
      },
      compression({algorithms: ['gzip']}),
      copyLocalWasmProducts(lightusdRoot),
    ],
  };
});
