import catalog from './lightusd-assets-catalog.json';
import verified from './renderable-assets.json';
import { verifiedStages as filterVerifiedStages } from './renderable-filter.js';

const repositories = {
  lightusd: ['lighttransport', 'lightusd-assets'],
  'usd-wg': ['usd-wg', 'assets'],
};
const encodePath = path => path.split('/').map(encodeURIComponent).join('/');
export function sourceUrl(source, path, {local = false, base = globalThis.location?.origin || 'http://localhost'} = {}) {
  const revision = catalog.sources.find(item => item.id === source)?.revision;
  if (!repositories[source] || !revision || !path || path.split('/').some(part => !part || part === '.' || part === '..' || part.includes('\\'))) throw new Error('Invalid catalog asset path');
  if (local) return new URL(`/__lightusd_assets/${source}/${encodePath(path)}`, base).href;
  return `https://raw.githubusercontent.com/${repositories[source].join('/')}/${revision}/${encodePath(path)}`;
}
export function sourcePage(source, path) {
  const revision = catalog.sources.find(item => item.id === source)?.revision;
  if (!repositories[source] || !revision) throw new Error('Unknown asset source');
  return `https://github.com/${repositories[source].join('/')}/blob/${revision}/${encodePath(path)}`;
}
export function verifiedStages() { return filterVerifiedStages(catalog, verified); }
export { catalog };
