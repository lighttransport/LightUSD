// Local asset serving is opt-in and confined to the selected checkout.
import fs from 'node:fs';
import path from 'node:path';

export function assetDevServer(root) {
  const roots = root ? {
    lightusd: fs.realpathSync(root),
    'usd-wg': fs.realpathSync(path.join(root, 'usd-wg/assets')),
  } : null;
  return {
    name: 'lightusd-local-assets',
    configureServer(server) {
      server.middlewares.use('/__lightusd_assets', (req, res, next) => {
        if (!roots) { res.writeHead(404).end('Set LIGHTUSD_ASSETS_ROOT to enable local assets'); return; }
        if (req.method !== 'GET' && req.method !== 'HEAD') { res.writeHead(405).end(); return; }
        try {
          const segments = (req.url || '').split('?')[0].split('/').filter(Boolean).map(decodeURIComponent);
          const base = roots[segments.shift()];
          if (!base || segments.some(s => s.startsWith('.') || s.includes('/') || s.includes('\\') || s.includes('\0'))) throw new Error('Invalid path');
          const file = fs.realpathSync(path.join(base, ...segments));
          const stat = fs.statSync(file);
          if (!file.startsWith(base + path.sep) || !stat.isFile()) throw new Error('Outside checkout');
          res.setHeader('Content-Length', stat.size);
          res.setHeader('Content-Type', 'application/octet-stream');
          res.setHeader('Cache-Control', 'no-store');
          if (req.method === 'HEAD') { res.end(); return; }
          fs.createReadStream(file).on('error', () => res.destroy()).pipe(res);
        } catch { res.writeHead(404).end('Asset not found'); }
      });
    },
  };
}
