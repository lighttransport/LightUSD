import { execFileSync } from 'node:child_process';
import { readFileSync, writeFileSync } from 'node:fs';

const repository = 'https://github.com/google-deepmind/mujoco_menagerie';
const lock = readFileSync(new URL('../../js/tests/fixtures/mujoco-menagerie.lock', import.meta.url), 'utf8');
const revision = /^commit=([a-f0-9]{40})$/m.exec(lock)[1];
const get = url => execFileSync('curl', ['-fsSL', '--retry', '2', '--max-time', '25', url],
  { encoding: 'utf8', maxBuffer: 16 * 1024 * 1024 });
const tree = JSON.parse(get(`https://api.github.com/repos/google-deepmind/mujoco_menagerie/git/trees/${revision}?recursive=1`));
if (tree.truncated) throw new Error('Menagerie tree is incomplete');
const groups = new Map();
for (const item of tree.tree) {
  const [directory, ...parts] = item.path.split('/');
  if (item.type !== 'blob' || !parts.length || directory.startsWith('.')) continue;
  if (!groups.has(directory)) groups.set(directory, []);
  groups.get(directory).push([parts.join('/'), item.size]);
}

const raw = `https://raw.githubusercontent.com/google-deepmind/mujoco_menagerie/${revision}`;
const models = [];
for (const [directory, entries] of groups) {
  const candidates = entries.map(([name]) => name).filter(name => /^[^/]+\.xml$/i.test(name));
  const images = entries.map(([name]) => name).filter(name => /^[^/]+\.(png|jpe?g|webp)$/i.test(name));
  const assembly = /scene|keyframe|mjx|nohand|_left|left_/i;
  const rank = name => (assembly.test(name) ? 4 : 0) +
    (images.some(image => image.replace(/\.[^.]+$/, '.xml') === name) ? 0 : 1);
  candidates.sort((a, b) => rank(a) - rank(b) || a.localeCompare(b, 'en'));
  const root = directory === 'franka_emika_panda' ? 'panda.xml' :
    candidates.find(name => {
      const xml = get(`${raw}/${directory}/${encodeURIComponent(name)}`);
      return /<mujoco[\s>]/.test(xml) && (/<worldbody[\s>]/.test(xml) || /<include[\s>]/.test(xml));
    });
  if (!root) continue;
  const modelImage = images.find(image => image.replace(/\.[^.]+$/, '.xml') === root) || images[0];
  const files = entries.filter(([name]) => /\.(xml|obj|stl|png|jpe?g|webp|tga|bmp|mtl|msh|ply|skn|hfield|sdf|bin|dds|ktx2?|exr|hdr)$/i.test(name));
  models.push({ directory, root, thumbnail: modelImage || null,
    license: entries.find(([name]) => /^license(?:\.[^/]+)?$/i.test(name))?.[0] || null, files });
}
models.sort((a, b) => a.directory.localeCompare(b.directory, 'en'));
writeFileSync(new URL('../src/menagerie-catalog.json', import.meta.url),
  `{"repository":${JSON.stringify(repository)},"revision":${JSON.stringify(revision)},"models":[\n${models.map(model => JSON.stringify(model)).join(',\n')}\n]}\n`);
