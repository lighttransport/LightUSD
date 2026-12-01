// SPDX-License-Identifier: Apache-2.0
import { ImageLoader } from 'three';
import { startViewer } from './viewer-engine.js';

// Three's optional texture processing helpers need a canvas factory.
globalThis.document = { createElement(tag) {
  if (tag !== 'canvas') throw new Error(`Unsupported worker element: ${tag}`);
  return new OffscreenCanvas(1, 1);
} };

// TextureLoader delegates to ImageLoader. ImageBitmap uploads ignore WebGL's
// unpack flip setting, so apply the same flip at decode time.
ImageLoader.prototype.load = function (url, onLoad, _onProgress, onError) {
  const resolved = this.manager.resolveURL((this.path || '') + url);
  this.manager.itemStart(resolved);
  fetch(resolved)
    .then(response => {
      if (!response.ok) throw new Error(`HTTP ${response.status} loading texture`);
      return response.blob();
    })
    .then(blob => createImageBitmap(blob, {
      imageOrientation:'flipY', colorSpaceConversion:'none',
    }))
    .then(onLoad)
    .catch(error => {
      this.manager.itemError(resolved);
      onError?.(error);
    })
    .finally(() => this.manager.itemEnd(resolved));
};

let engine, input, frameGeneration, ratio = 1, viewportRect, enabledPurposes;
const send = (type, payload = {}) => self.postMessage({type, ...payload});
const update = (id, operation, ...args) => send('field', {id, operation, args});

function createWorkerUI(fields) {
  const entries = new Map();
  function field(id) {
    if (entries.has(id)) return entries.get(id);
    const values = fields[id] ||= {};
    let optionCount = 0;
    const options = entries => {
      optionCount = entries.length;
      values.value = entries[0]?.[1] ?? '';
      update(id, 'options', entries);
    };
    const model = {
      get value() { return values.value ?? ''; },
      set value(value) { values.value = value; update(id, 'set', 'value', value); },
      replaceChildren: (...entries) => options(entries),
      add(option) {
        if (!optionCount++) values.value = option[1];
        update(id, 'addOption', option);
      },
      style: new Proxy({}, {set(_, key, value) { update(id, 'style', key, value); return true; }}),
      classList: {toggle: (...args) => update(id, 'class', ...args)},
      setAttribute: (...args) => update(id, 'attribute', ...args),
      removeAttribute: (...args) => update(id, 'removeAttribute', ...args),
      showModal() { values.open = true; update(id, 'dialog', true); },
      close() { values.open = false; update(id, 'dialog', false); },
    };
    for (const key of ['textContent', 'hidden', 'inert', 'disabled', 'open']) {
      Object.defineProperty(model, key, {
        get: () => values[key],
        set(value) { values[key] = value; update(id, 'set', key, value); },
      });
    }
    Object.defineProperty(model, 'checked', {get: () => Boolean(values.checked)});
    entries.set(id, model);
    return model;
  }
  return {
    field,
    sync(values) { for (const [id, value] of Object.entries(values)) Object.assign(fields[id] ||= {}, value); },
    purposes: () => new Set(enabledPurposes),
    option: (label, value) => [label, value],
    tree: (...args) => send('ui', {operation:'tree', args}),
    variants: (...args) => send('ui', {operation:'variants', args}),
    selected: (...args) => send('ui', {operation:'selected', args}),
    download: (...args) => send('ui', {operation:'download', args}),
  };
}

function makeInput() {
  const target = new EventTarget();
  return Object.assign(target, {
    style: {}, ownerDocument: target, getRootNode: () => target,
    getBoundingClientRect: () => viewportRect,
    setPointerCapture() {}, releasePointerCapture() {},
  });
}

let ui;
self.onmessage = async ({data}) => {
  try {
    switch (data.type) {
      case 'init':
        viewportRect = data.rect;
        ratio = data.ratio;
        enabledPurposes = data.purposes;
        input = makeInput();
        input.clientWidth = data.width;
        input.clientHeight = data.height;
        ui = createWorkerUI(data.fields);
        data.canvas.addEventListener('webglcontextlost', event => {
          event.preventDefault();
          send('fatal', {message:'The WebGL context was lost.'});
        });
        engine = startViewer({
          ui, canvas:data.canvas, input, baseURI:data.baseURI, pixelRatio:() => ratio,
          nextPaint:() => new Promise(resolve => setTimeout(resolve, 0)),
          capture:() => data.canvas.convertToBlob(),
          loading: active => send('loading', {active}),
          frame(info, renderMs) {
            if (frameGeneration === engine.state.generation || !engine.world.children.length || !engine.world.visible) return;
            frameGeneration = engine.state.generation;
            send('frame', {info:{...info, renderMs}});
          },
        });
        send('ready');
        break;
      case 'resize':
        viewportRect = data.rect;
        ratio = data.ratio;
        input.clientWidth = data.width;
        input.clientHeight = data.height;
        engine.resize();
        break;
      case 'pointer': {
        const event = new Event(data.event, {cancelable:true});
        Object.assign(event, data.properties);
        input.dispatchEvent(event);
        if (data.acknowledge) send('pointerAck');
        break;
      }
      case 'controls': {
        ui.sync(data.fields);
        if (data.purposes) enabledPurposes = data.purposes;
        if (data.id) {
          const target = ui.field(data.id);
          await target[`on${data.event}`]?.({target, currentTarget:target});
        } else if (data.purposes) engine.applyPurposeFilter();
        break;
      }
      case 'call':
        await engine[data.method](...data.args);
        break;
    }
    if (data.request) send('done', {request:data.request});
  } catch (error) {
    send(data.type === 'init' ? 'fatal' : 'error', {request:data.request, message:error.message});
  }
};
