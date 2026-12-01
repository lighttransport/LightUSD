// SPDX-License-Identifier: Apache-2.0
import { formatBytes } from './online-usd-viewer-core.js';

// The page owns the clock even while its renderer is busy inside WASM or WebGL.
export function createViewerProgress(field) {
  let progress = null, timer = null;
  const render = () => {
    const box = field('fetch-progress');
    if (!progress) { box.style.display = 'none'; return; }
    const fill = field('fetch-progress-fill');
    const {stage, detail, loaded, total, percentage, started} = progress;
    const elapsed = Math.max(0, Math.floor((Date.now() - started) / 1000));
    const ratio = percentage ?? (total > 0 ? loaded / total * 100 : null);
    const percent = ratio === null ? null : Math.max(0, Math.min(100, ratio));
    box.style.display = 'block';
    fill.style.width = percent === null ? '35%' : `${percent}%`;
    fill.style.opacity = percent === null ? '.65' : '1';
    fill.classList.toggle('indeterminate', percent === null);
    if (percent === null) fill.removeAttribute('aria-valuenow');
    else fill.setAttribute('aria-valuenow', String(Math.round(percent)));
    const amount = total > 0 && (stage === 'Downloading' || stage === 'Reading file' || stage === 'Reading USD root layer')
      ? ` — ${formatBytes(loaded)} / ${formatBytes(total)}` : '';
    field('fetch-progress-label').textContent = `${stage}${detail ? `: ${detail}` : ''}${amount}${percent === null ? '' : ` · ${Math.round(percent)}%`} · ${elapsed}s`;
  };
  return next => {
    progress = next;
    if (progress && timer === null) timer = setInterval(render, 1000);
    if (!progress && timer !== null) {
      clearInterval(timer);
      timer = null;
    }
    render();
  };
}
