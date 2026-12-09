import { DEMOS } from '../demo-configs.js';

function escapeHTML(v) {
  return String(v).replaceAll('&', '&amp;').replaceAll('<', '&lt;').replaceAll('>', '&gt;');
}

const curatedIds = ['usd-viewer', 'webgpu-viewer', 'usd-assets', 'usd-physics', 'simready-physics', 'materialx-openchess', 'validation'];
const overrides = {
  'materialx-openchess': { title: 'OpenChessSet', subtitle: 'Explore the USD Working Group chess scene. Notice: approximately 26 MB of data will be loaded.' },
  'usd-physics': { title: 'MuJoCo Menagerie', subtitle: 'Browse and simulate Menagerie models, and compare MJCF and USD side by side.' }
};
const curated = curatedIds.map(id => DEMOS.find(demo => demo.id === id)).filter(Boolean).map(demo => ({ ...demo, ...overrides[demo.id] }));
const grid = document.querySelector('[data-demo-grid]');
const searchInput = document.getElementById('demo-search');
const countsEl = document.getElementById('demo-counts');

function renderDemos(filter = '') {
  const q = filter.toLowerCase().trim();
  const filtered = q
    ? curated.filter((d) =>
        d.title.toLowerCase().includes(q) ||
        d.subtitle.toLowerCase().includes(q) ||
        d.id.toLowerCase().includes(q)
      )
    : curated;

  grid.innerHTML = filtered.map((demo) => {
    const image = demo.image
      ? `<img src="${demo.image}" alt="${escapeHTML(demo.title)}">`
      : `<div class="demo-placeholder"><span>${escapeHTML(demo.title)}</span></div>`;
    return `
      <article class="demo-card">
        <div class="demo-image">${image}</div>
        <div class="demo-content">
          <h3 class="demo-title">${escapeHTML(demo.title)}</h3>
          <p class="demo-description">${escapeHTML(demo.subtitle)}</p>
          <div class="demo-links">
            <a href="${demo.id === 'materialx-openchess' ? './openchess.html' : demo.id === 'usd-physics' ? './physics-menagerie.html' : demo.href}" class="demo-link">Open Demo</a>
          </div>
        </div>
      </article>
    `;
  }).join('');

  // Update count
  countsEl.innerHTML = curated.length === filtered.length
    ? `<span style="font-size:.82rem;color:var(--dim)">${curated.length} demos</span>`
    : `<span style="font-size:.82rem;color:var(--accent);font-weight:600">${filtered.length}</span><span style="font-size:.82rem;color:var(--dim)"> / ${curated.length} demos</span>`;
}

// Search with debounce
let timer = null;
if (searchInput) {
  searchInput.addEventListener('input', () => {
    clearTimeout(timer);
    timer = setTimeout(() => renderDemos(searchInput.value), 150);
  });
}

renderDemos();
