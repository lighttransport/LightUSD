import { AssetBudget, HttpAssetResolver } from './online-usd-viewer.js';

const hub = 'https://huggingface.co';
const dataset = '/datasets/nvidia/simready-assets';
const tree = `/api${dataset}/tree/main`;
const media = 'https://nvidia-simready-central.hf.space/library_media/usdsearch-dev/';
const packageName = /^[\w.-]+$/;
const sourcePattern = /^\/datasets\/nvidia\/simready-assets\/blob\/([a-f0-9]{40})\/([\w.-]+)\/.+\.usd[ac]?$/i;

async function listPackages(signal) {
  let page = new URL(`${tree}?limit=1000`, hub);
  const seen = new Set();
  const packages = new Set();
  while (page) {
    if (seen.size === 32) throw new Error('Dataset catalog exceeded 32 pages');
    if (page.origin !== hub || page.pathname !== tree || seen.has(page.href)) {
      throw new Error('Invalid dataset pagination link');
    }
    seen.add(page.href);
    const response = await fetch(page, { credentials: 'omit', signal });
    if (!response.ok) throw new Error(`Dataset catalog returned HTTP ${response.status}`);
    const entries = await response.json();
    if (!Array.isArray(entries)) throw new Error('Invalid dataset catalog page');
    for (const entry of entries) {
      if (entry.type === 'directory' && packageName.test(entry.path) && !entry.path.startsWith('.')) {
        packages.add(entry.path);
      }
    }
    const next = response.headers.get('link')?.match(/<([^>]+)>\s*;\s*rel="next"/i)?.[1];
    page = next ? new URL(next, page) : null;
  }
  return packages;
}

function readPreviews(manifest) {
  if (!manifest?.assets || typeof manifest.assets !== 'object') {
    throw new Error('Invalid SimReady preview manifest');
  }
  const previews = new Map();
  for (const [source, entry] of Object.entries(manifest.assets)) {
    if (!source.startsWith(hub + dataset + '/blob/')) continue;
    const url = new URL(source);
    const match = sourcePattern.exec(url.pathname);
    const usd = entry?.usd;
    if (!match || url.origin !== hub || !/^[a-f0-9]{16}$/.test(entry?.id) ||
        usd?.profile !== 'simready-web-usd/1' || usd.files?.asset !== 'usd/asset.usdc') continue;
    const name = match[2];
    const key = `${name}/${entry.id}`;
    if (previews.has(key)) continue;
    const mediaDir = new URL(`${entry.id}/`, media);
    const tile = entry.still?.files?.tile;
    const thumbnail = typeof tile === 'string' && /^still_[a-z0-9_-]+\.(jpg|webp|png)$/i.test(tile)
      ? new URL(tile, mediaDir).href : null;
    previews.set(key, {
      name, source: url.href, base: new URL('usd/', mediaDir).href, revision: match[1], thumbnail,
      textures: Array.isArray(usd.ktx2?.tier1) ? usd.ktx2.tier1.filter(path =>
        typeof path === 'string' && /^usd\/tex\/[\w.-]+\.ktx2$/i.test(path)).map(path => path.slice(4)) : [],
      colliders: usd.files.colliders === 'usd/colliders.usdc',
      articulation: usd.files.articulation === 'usd/articulation.json',
      moving: entry.moving > 0,
      recordedMass: entry.drop?.meta?.mass_kg,
    });
  }
  return [...previews.values()];
}

export async function loadSimReadyCatalog(signal) {
  signal = AbortSignal.any([signal, AbortSignal.timeout(45000)]);
  const resolver = new HttpAssetResolver(media, new AssetBudget(32 * 1024 * 1024),
    undefined, undefined, { signal });
  const [hubResult, mediaResult] = await Promise.allSettled([
    listPackages(signal),
    resolver.resolveAsync('manifest.json').then(([, bytes]) => readPreviews(JSON.parse(new TextDecoder().decode(bytes)))),
  ]);
  const packages = hubResult.status === 'fulfilled' ? hubResult.value : null;
  const previews = mediaResult.status === 'fulfilled' ? mediaResult.value : [];
  if (!packages && mediaResult.status === 'rejected') throw mediaResult.reason;
  const rows = previews.filter(asset => !packages || packages.has(asset.name));
  const available = new Set(rows.map(asset => asset.name));
  for (const name of packages || []) {
    if (!available.has(name)) rows.push({ name, source: `${hub}${dataset}/tree/main/${name}` });
  }
  const warnings = [
    hubResult.status === 'rejected' && 'Dataset listing unavailable',
    mediaResult.status === 'rejected' && 'Optimized preview catalog unavailable',
  ].filter(Boolean);
  return { rows: rows.sort((a, b) => a.name.localeCompare(b.name)), warnings };
}

// Restrict authored dependency resolution to the single collider companion.
export function createSimReadyResolver(asset, signal, onStatus) {
  class PreviewResolver extends HttpAssetResolver {
    async resolveAsync(path) {
      const url = this.rewrite(path);
      const file = url.slice(asset.base.length);
      const sceneFiles = [
        'asset.usdc', asset.colliders && 'colliders.usdc', asset.articulation && 'articulation.json',
      ];
      if (!url.startsWith(asset.base) || !(sceneFiles.includes(file) || asset.textures.includes(file))) {
        throw new Error(`Preview dependency is unavailable: ${path}`);
      }
      return super.resolveAsync(path);
    }
  }
  const timeout = AbortSignal.any([signal, AbortSignal.timeout(45000)]);
  return new PreviewResolver(asset.base, new AssetBudget(), onStatus, undefined, { signal: timeout });
}
