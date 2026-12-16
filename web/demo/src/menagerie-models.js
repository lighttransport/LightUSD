import catalog from './menagerie-catalog.json';
import { AssetBudget } from './online-usd-viewer-core.js';

export function modelLabel(model) {
  if (model.directory === 'franka_emika_panda') return 'Franka Emika Panda';
  return model.directory.split('_').map(word => word.charAt(0).toUpperCase() + word.slice(1)).join(' ');
}

export function modelURL(model, file) {
  const path = [model.directory, ...file.split('/')].map(encodeURIComponent).join('/');
  return `https://raw.githubusercontent.com/google-deepmind/mujoco_menagerie/${catalog.revision}/${path}`;
}

export async function downloadModel(model, signal, report) {
  const budget = new AssetBudget(256 * 1024 * 1024);
  const paths = model.files;
  const total = paths.reduce((sum, [, size]) => sum + size, 0);
  let next = 0, complete = 0, loaded = 0, lastReport = -Infinity;
  const update = () => {
    lastReport = performance.now();
    report(`Downloading Menagerie assets ${complete}/${paths.length}…`, loaded, total);
  };
  update();
  const files = new Array(paths.length);
  const controller = new AbortController();
  const requestSignal = AbortSignal.any([signal, controller.signal, AbortSignal.timeout(90000)]);
  try {
    await Promise.all(Array.from({ length: Math.min(8, files.length) }, async () => {
      while (next < paths.length) {
        const index = next++;
        const [name, size] = paths[index];
        budget.claim(name, size);
        const response = await fetch(modelURL(model, name), { signal: requestSignal, credentials: 'omit' });
        if (!response.ok) throw new Error(`HTTP ${response.status} downloading ${name}`);
        const bytes = new Uint8Array(size);
        const reader = response.body.getReader();
        let offset = 0;
        try {
          while (true) {
            const { done, value } = await reader.read();
            if (done) break;
            if (offset + value.length > size) throw new Error(`Unexpected file size for ${name}`);
            bytes.set(value, offset);
            offset += value.length;
            loaded += value.length;
            if (performance.now() - lastReport >= 100) update();
          }
        } finally {
          reader.releaseLock();
        }
        if (offset !== size) throw new Error(`Unexpected file size for ${name}`);
        const file = new File([bytes], name.split('/').at(-1));
        Object.defineProperty(file, 'webkitRelativePath', { value: `${model.directory}/${name}` });
        files[index] = file;
        complete++;
        if (complete === paths.length || performance.now() - lastReport >= 100) update();
      }
    }));
  } catch (error) {
    controller.abort();
    throw error;
  }
  const root = files.find(file => file.webkitRelativePath === `${model.directory}/${model.root}`);
  if (!root) throw new Error('The selected MJCF is missing.');
  return { files, root, model };
}
