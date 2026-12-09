// Prepare a physics-only copy. The catalog and conversion modes use the
// original files, including when the source already contains terrain.
export async function preparePhysicsScene(source, groundEnabled, preferScene = true) {
  const documents = new Map();
  const parser = new DOMParser();
  const serializer = new XMLSerializer();
  const xmlFiles = new Map(source.files.filter(file => /\.xml$/i.test(file.name))
    .map(file => [file.webkitRelativePath, file]));
  const originalPath = source.root.webkitRelativePath;
  const scenePath = originalPath.replace(/[^/]+$/, 'scene.xml');

  async function visit(path, seen = new Set()) {
    if (seen.has(path) || !xmlFiles.has(path)) return seen;
    seen.add(path);
    if (!documents.has(path)) {
      const doc = parser.parseFromString(await xmlFiles.get(path).text(), 'application/xml');
      if (doc.querySelector('parsererror')) throw new Error(`Invalid MJCF in ${path}.`);
      documents.set(path, doc);
    }
    const base = new URL(path.replace(/[^/]+$/, ''), 'https://menagerie.invalid/');
    for (const include of documents.get(path).querySelectorAll('include[file]')) {
      const target = new URL(include.getAttribute('file'), base);
      if (target.origin === base.origin) await visit(decodeURIComponent(target.pathname.slice(1)), seen);
    }
    return seen;
  }

  function floors(paths) {
    return [...paths].flatMap(path => [...documents.get(path).querySelectorAll('worldbody > geom')])
      .filter(geom => {
        const type = geom.getAttribute('type');
        const name = geom.getAttribute('name') || '';
        return type === 'plane' || type === 'hfield' ||
          /^(floor|ground|terrain)(?:$|[_-])/i.test(name);
      });
  }

  const collides = geom => geom.getAttribute('contype') !== '0' ||
    geom.getAttribute('conaffinity') !== '0';

  let rootPath = originalPath;
  let paths = await visit(rootPath);
  if (preferScene && xmlFiles.has(scenePath) && scenePath !== originalPath) {
    const scenePaths = await visit(scenePath).catch(() => new Set());
    if (scenePaths.has(originalPath) && floors(scenePaths).some(collides)) {
      paths = scenePaths;
      rootPath = scenePath;
    }
  }
  const ground = floors(paths);
  const authored = ground.some(collides);
  const modified = new Set();
  if (!groundEnabled) {
    const names = new Set(ground.map(geom => geom.getAttribute('name')).filter(Boolean));
    for (const geom of ground) {
      modified.add(geom.ownerDocument);
      geom.remove();
    }
    for (const path of paths) {
      const doc = documents.get(path);
      for (const pair of doc.querySelectorAll('contact > pair')) {
        if (names.has(pair.getAttribute('geom1')) || names.has(pair.getAttribute('geom2'))) {
          modified.add(doc);
          pair.remove();
        }
      }
    }
  } else if (!authored) {
    const doc = documents.get(rootPath);
    let world = doc.querySelector('mujoco > worldbody');
    if (!world) world = doc.documentElement.appendChild(doc.createElement('worldbody'));
    const floor = world.appendChild(doc.createElement('geom'));
    for (const [name, value] of Object.entries({
      name: 'lightusd_menagerie_ground', type: 'plane', size: '0 0 0.05',
      rgba: '0.2 0.27 0.32 1', contype: '1', conaffinity: '1', group: '0',
    })) floor.setAttribute(name, value);
    modified.add(doc);
  }

  const files = source.files.map(file => {
    const doc = documents.get(file.webkitRelativePath);
    if (!modified.has(doc)) return file;
    // MuJoCo and the web preview both accept self-closing include elements.
    const copy = new File([serializer.serializeToString(doc)], file.name, { type: 'text/xml' });
    Object.defineProperty(copy, 'webkitRelativePath', { value: file.webkitRelativePath });
    return copy;
  });
  return {
    ...source,
    files,
    root: files.find(file => file.webkitRelativePath === rootPath),
    ground: groundEnabled ? (authored ? 'authored' : 'fallback') : 'off',
  };
}
