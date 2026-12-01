// SPDX-License-Identifier: Apache-2.0
export const controlEvents = {
  'rss-target-mib':'change', 'pixel-ratio':'change', 'shadow-quality':'change',
  'scene-filter':'input', 'clear-selection':'click', 'toggle-prim':'click',
  'discover-variants':'click', 'authored-camera':'change', 'fit-btn':'click', 'fit-motion-btn':'click',
  'save-image':'click', 'save-view':'click', 'sample-select':'change',
  'environment-select':'change', 'use-dome-environment':'change', 'balance-usd-dome':'change',
  'environment-rotation':'input', 'environment-intensity':'input',
  'background-intensity':'input', 'background-blur':'input',
  'background-visible':'change', 'ground-visible':'change', 'environment-shadow':'change',
  'aov-select':'change', 'tone-map-select':'change', exposure:'input',
  'play-btn':'click', 'play-all-clips':'change', 'speed-select':'change',
  'clip-select':'change', scrub:'input', 'frame-selection':'click',
};

export function createDOMViewerUI(invoke) {
  const field = id => document.getElementById(id);
  const selected = path => {
    for (const button of field('scene-tree').querySelectorAll('[data-prim-path]')) {
      button.setAttribute('aria-pressed', String(button.dataset.primPath === path));
    }
  };
  const purposes = () => new Set([...document.querySelectorAll('[data-purpose]:checked')].map(input => input.dataset.purpose));
  return {
    field, selected, purposes,
    option: (label, value) => new Option(label, value),
    download(blob, filename) {
      const url = URL.createObjectURL(blob);
      const link = document.createElement('a');
      link.href = url;
      link.download = filename;
      link.click();
      setTimeout(() => URL.revokeObjectURL(url), 1000);
    },
    tree(items, truncated, selection) {
      const fragment = document.createDocumentFragment();
      for (const {path, name, depth, expandable, expanded} of items) {
        const row = document.createElement('div');
        row.style.cssText = `display:flex;align-items:center;padding-left:${depth * 12}px`;
        if (expandable) {
          const toggle = document.createElement('button');
          toggle.type = 'button';
          toggle.textContent = expanded ? '▾' : '▸';
          toggle.setAttribute('aria-label', `Toggle ${path}`);
          toggle.onclick = () => invoke('toggleTreePath', path);
          row.append(toggle);
        }
        const button = document.createElement('button');
        button.type = 'button';
        button.textContent = name;
        button.title = path;
        button.dataset.primPath = path;
        button.setAttribute('aria-pressed', String(selection === path));
        button.onclick = () => invoke('selectPrim', {path});
        row.append(button);
        fragment.append(row);
      }
      if (truncated) {
        const message = document.createElement('p');
        message.textContent = 'Showing a subset; refine the path filter to find more prims.';
        fragment.append(message);
      }
      field('scene-tree').replaceChildren(fragment);
    },
    variants(items) {
      for (const {key, label, choices, selected} of items) {
        const row = document.createElement('label');
        row.style.display = 'block';
        row.textContent = `${label} `;
        const select = document.createElement('select');
        select.dataset.variantKey = key;
        for (const choice of choices || []) select.add(new Option(choice, choice));
        select.value = selected;
        select.onchange = () => invoke('selectVariant', key, select.value);
        row.append(select);
        field('variant-options').append(row);
      }
    },
  };
}
