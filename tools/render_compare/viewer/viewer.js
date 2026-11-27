// SPDX-License-Identifier: Apache-2.0
"use strict";

const ui = Object.fromEntries([...document.querySelectorAll("[id]")].map(node => [node.id, node]));
const state = { captures: [], selected: { left: null, right: null }, initialized: false,
  locks: { left: false, right: false }, pinned: { left: null, right: null },
  view: "split", tab: "materials", diff: null, generation: 0, scene: "" };
const imageCache = new Map();
const initialSelection = new URLSearchParams(location.search);
const pathParts = scene => String(scene ?? "").replaceAll("\\", "/").split("/").filter(Boolean);
const sceneName = scene => pathParts(scene).pop() || "Unknown scene";
function sceneKey(capture) {
  const parts = pathParts(capture?.settings?.scene);
  const anchor = parts.lastIndexOf("test_assets");
  return anchor >= 0 ? parts.slice(anchor).join("/") : (parts.at(-1) || "Unknown scene");
}
const transformLabel = capture => ({ srgb: "sRGB", filmic: "Reinhard + sRGB", disabled: "Disabled" })[capture?.display_transform];
const operatingSystem = capture => capture?.operating_system ||
  (/^windows/i.test(capture?.profile ?? "") ? "Windows" : /^macos/i.test(capture?.source ?? "") ? "macOS" : "Linux");
const title = capture => capture?.app
  ? [capture.app, capture.requested_backend ?? capture.backend ?? "unknown",
    capture.gpu_backend && capture.gpu_backend !== capture.requested_backend ? capture.gpu_backend : null,
    operatingSystem(capture), imageSize(capture), capture.profile, capture.settings?.mode,
    transformLabel(capture), capture.settings?.complexity ? `Complexity ${capture.settings.complexity}` : null,
    capture.settings?.background ? "Custom background" : null,
    capture.settings?.ambient != null ? `Ambient ${capture.settings.ambient}` : null,
    capture.settings?.exposure_stops != null ? `Exposure ${capture.settings.exposure_stops} stops` : null,
    capture.settings?.raster_transparency ? `${capture.settings.raster_transparency} transparency` : null,
    capture.settings?.reference_camera_light ? "Camera light" : null,
    capture.settings?.distant_solid_angle ? "Distant solid angle" : null].filter(Boolean).join(" · ")
  : "Log only";
const record = side => state.captures.find(capture => capture.key === state.selected[side]);
function renderSceneTree(scenes) {
  const root = { folders: new Map(), scenes: [] };
  for (const scene of scenes) {
    let node = root;
    const parts = scene.split("/");
    for (const folder of parts.slice(0, -1)) {
      if (!node.folders.has(folder)) node.folders.set(folder, { folders: new Map(), scenes: [] });
      node = node.folders.get(folder);
    }
    node.scenes.push({ key: scene, label: parts.at(-1) });
  }
  const container = ui["scene-tree"];
  container.replaceChildren();
  const appendNode = (parent, node, depth = 0) => {
    for (const [name, folder] of [...node.folders].sort(([a], [b]) => a.localeCompare(b))) {
      const details = element("details", undefined, "scene-folder");
      details.open = depth < 1;
      const summary = element("summary", name);
      details.append(summary);
      appendNode(details, folder, depth + 1);
      parent.append(details);
    }
    for (const scene of node.scenes.sort((a, b) => a.label.localeCompare(b.label))) {
      const button = element("button", scene.label, "scene-item");
      button.type = "button";
      button.dataset.scene = scene.key;
      button.title = scene.key;
      button.setAttribute("aria-pressed", String(state.scene === scene.key));
      parent.append(button);
    }
  };
  appendNode(container, root);
}

async function loadReferences(scene) {
  const section = ui["reference-screenshots"];
  const container = ui["reference-images"];
  container.replaceChildren();
  section.hidden = true;
  if (!scene.startsWith("test_assets/")) return;
  try {
    const result = await request(`/api/references?scene=${encodeURIComponent(scene.slice("test_assets/".length))}`);
    if (state.scene !== scene || !result.images.length) return;
    for (const image of result.images) {
      const figure = element("figure", undefined, "reference-image");
      const img = document.createElement("img");
      img.src = image.src;
      img.alt = image.caption;
      img.loading = "lazy";
      figure.append(img, element("figcaption", image.caption));
      container.append(figure);
    }
    section.hidden = false;
  } catch (error) {
    console.warn("Could not load asset screenshots", error);
  }
}

function element(tag, text, className) {
  const node = document.createElement(tag);
  if (text !== undefined) node.textContent = text;
  if (className) node.className = className;
  return node;
}

async function request(url, options) {
  const response = await fetch(url, options);
  const body = await response.json();
  if (!response.ok) throw new Error(body.error || response.statusText);
  return body;
}

function selectView(view) {
  state.view = view;
  for (const button of ui.views.querySelectorAll("button")) {
    button.setAttribute("aria-pressed", String(button.dataset.view === view));
    if (button.dataset.view === "diff") button.disabled = !state.diff;
  }
  ui["wipe-control"].hidden = view !== "wipe";
  ui["gain-control"].hidden = view !== "diff";
  renderStage();
}

function cpuMaterialShading(capture) {
  return capture?.app === "lusdrender" && capture?.requested_backend === "cpu"
    ? capture.settings?.material_shading ?? "legacy"
    : null;
}

function sameSettings(a, b) {
  const aShading = cpuMaterialShading(a);
  const bShading = cpuMaterialShading(b);
  return Boolean(a?.settings && b?.settings && sceneKey(a) === sceneKey(b) &&
    ["mode", "time", "frame_label", "camera"].every(key => a.settings[key] === b.settings[key]) &&
    (aShading === null || bShading === null || aShading === bShading));
}

function resolutionDistance(a, b) {
  return Math.abs(a.settings.width - b.settings.width) + Math.abs(a.settings.height - b.settings.height);
}

function sameRendering(a, b) {
  return Boolean(a && b && ["app", "backend", "requested_backend", "gpu_backend",
    "operating_system", "machine", "profile"].every(key =>
    (a[key] ?? "") === (b[key] ?? "")));
}

function remapSelection(previous, candidates) {
  if (!previous) return null;
  const matches = candidates.filter(capture => sameRendering(previous, capture));
  matches.sort((a, b) => {
    const previousShading = cpuMaterialShading(previous);
    const aScore = resolutionDistance(a, previous) +
      (a.settings.mode === previous.settings.mode ? 0 : 100000) +
      (a.settings.time === previous.settings.time ? 0 : 10000) +
      (a.settings.camera === previous.settings.camera ? 0 : 1000) +
      (previousShading !== null && cpuMaterialShading(a) !== previousShading ? 500 : 0);
    const bScore = resolutionDistance(b, previous) +
      (b.settings.mode === previous.settings.mode ? 0 : 100000) +
      (b.settings.time === previous.settings.time ? 0 : 10000) +
      (b.settings.camera === previous.settings.camera ? 0 : 1000) +
      (previousShading !== null && cpuMaterialShading(b) !== previousShading ? 500 : 0);
    return aScore - bScore;
  });
  return matches[0]?.key ?? null;
}

const defaultRendering = { left: { app: "lusdrender", backend: "vkraster" },
  right: { app: "usdrecord", backend: "gl" } };

function preferredCapture(side, candidates, anchor) {
  const wanted = defaultRendering[side];
  let matches = candidates.filter(capture => capture.app === wanted.app &&
    String(capture.requested_backend ?? capture.backend ?? "").toLowerCase() === wanted.backend);
  if (!matches.length) return null;
  if (anchor) {
    const aligned = matches.filter(capture => sameSettings(anchor, capture));
    if (aligned.length) matches = aligned;
  }
  matches.sort((a, b) => resolutionDistance(a, anchor ?? b) - resolutionDistance(b, anchor ?? a));
  return matches[0];
}

function currentSceneCaptures() {
  return state.captures.filter(capture => capture.image && sceneKey(capture) === state.scene);
}

function setLock(side, enabled) {
  state.locks[side] = enabled;
  if (enabled) state.pinned[side] = record(side) || preferredCapture(side, currentSceneCaptures(), record(side === "left" ? "right" : "left"));
  if (!enabled) state.pinned[side] = null;
  updatePickerStatus();
}

function updatePickerStatus() {
  for (const [side, label] of [["left", "A"], ["right", "B"]]) {
    const capture = record(side);
    const node = ui[`selection-${label.toLowerCase()}`];
    node.textContent = capture
      ? `${label}${state.locks[side] ? " 🔒" : ""} · ${capture.app} / ${capture.backend}`
      : `${label}${state.locks[side] ? " 🔒" : ""} · Empty`;
    node.title = capture ? title(capture) : "No matching capture is selected";
  }
}

function renderCaptureTiles() {
  const container = ui["capture-tiles"];
  container.replaceChildren();
  const captures = state.captures.filter(capture => capture.image && sceneKey(capture) === state.scene);
  if (!captures.length) {
    container.append(element("p", "No captures are available for this scene.", "empty"));
    return;
  }
  for (const capture of captures) {
    const tile = element("article", undefined, "capture-tile");
    if (state.selected.left === capture.key) tile.classList.add("selected-a");
    if (state.selected.right === capture.key) tile.classList.add("selected-b");
    const preview = element("div", undefined, "capture-thumb");
    const image = document.createElement("img");
    if (capture.settings.mode === "shaded") image.classList.add("shaded-thumb");
    image.src = capture.image;
    image.alt = `${capture.app} ${capture.backend} render preview`;
    image.loading = "lazy";
    preview.append(image);
    const details = element("div", undefined, "capture-info");
    details.append(element("strong", `${capture.app} · ${capture.gpu_backend ?? capture.backend}`),
      element("span", [capture.settings.mode, capture.settings.material_shading, capture.settings.frame_label, capture.operating_system, imageSize(capture), capture.profile].filter(Boolean).join(" · ")),
      element("span", [capture.machine, capture.adapter].filter(Boolean).join(" · ") || capture.source));
    const actions = element("div", undefined, "capture-actions");
    for (const [side, label] of [["left", "A"], ["right", "B"]]) {
      const button = element("button", `Set ${label}`, "");
      button.type = "button";
      button.dataset.capture = capture.key;
      button.dataset.side = side;
      button.setAttribute("aria-pressed", String(state.selected[side] === capture.key));
      button.setAttribute("aria-label", `Use ${capture.app} ${capture.backend} capture as ${label}`);
      actions.append(button);
    }
    tile.append(preview, details, actions);
    container.append(tile);
  }
}

async function loadCaptures() {
  ui.refresh.disabled = true;
  try {
    const previous = { left: record("left"), right: record("right") };
    const previousScene = state.scene || initialSelection.get("scene");
    state.captures = await request("/api/captures");
    ui["capture-count"].textContent = `${state.captures.length} capture${state.captures.length === 1 ? "" : "s"}`;
    const imageCaptures = state.captures.filter(capture => capture.image);
    const scenes = [...new Set(imageCaptures.map(sceneKey))];
    state.scene = scenes.includes(previousScene) ? previousScene : (scenes[0] || "");
    renderSceneTree(scenes);
    loadReferences(state.scene);
    const sceneCaptures = imageCaptures.filter(capture => sceneKey(capture) === state.scene);
    if (!state.initialized) {
      for (const side of ["left", "right"]) {
        const requested = initialSelection.get(side);
        state.selected[side] = sceneCaptures.some(capture => capture.key === requested) ? requested : null;
      }
      // Default B to Storm/usdrecord GL, then A to LightUSD Vulkan raster with
      // matching settings. URL parameters above still take precedence.
      if (!state.selected.right) {
        const pick = preferredCapture("right", sceneCaptures, record("left"));
        if (pick) state.selected.right = pick.key;
      }
      if (!state.selected.left) {
        const pick = preferredCapture("left", sceneCaptures, record("right"));
        if (pick) state.selected.left = pick.key;
      }
      if (!state.selected.left && sceneCaptures.length) state.selected.left = sceneCaptures[0].key;
      if (!state.selected.right) {
        const anchor = record("left");
        const preferred = sceneCaptures.filter(capture => capture !== anchor && sameSettings(anchor, capture));
        preferred.sort((a, b) => resolutionDistance(a, anchor) - resolutionDistance(b, anchor));
        const candidate = preferred.find(capture => title(capture) !== title(anchor)) || preferred[0];
        if (candidate) state.selected.right = candidate.key;
      }
      state.initialized = true;
    } else {
      for (const side of ["left", "right"]) {
        const source = state.locks[side] && state.pinned[side] ? state.pinned[side] : previous[side];
        const retained = sceneCaptures.find(capture => capture.key === source?.key);
        state.selected[side] = retained?.key ?? remapSelection(source, sceneCaptures);
        if (state.locks[side] && state.selected[side]) state.pinned[side] = record(side);
      }
    }
    const left = record("left");
    imageCache.clear();
    updateSelection();
    if (sameSettings(left, record("right"))) await runCompare();
  } catch (error) {
    ui.message.textContent = error.message;
  } finally {
    ui.refresh.disabled = false;
  }
}

function updateSelection() {
  state.generation += 1;
  state.diff = null;
  ui.compare.disabled = !(record("left")?.image && record("right")?.image);
  ui.message.textContent = "";
  updatePickerStatus();
  renderCaptureTiles();
  selectView(state.view === "diff" ? "split" : state.view);
  renderMetrics();
  renderDiagnostics();
}

const srgb = new Uint8ClampedArray(Array.from({ length: 256 }, (_, byte) => {
  const value = byte / 255;
  return 255 * (value <= 0.0031308 ? 12.92 * value : 1.055 * value ** (1 / 2.4) - 0.055);
}));

function getImage(capture) {
  if (imageCache.has(capture.image)) return imageCache.get(capture.image);
  const result = (async () => {
    const source = new Image();
    source.src = capture.image;
    await source.decode();
    const display = document.createElement("canvas");
    display.width = source.naturalWidth;
    display.height = source.naturalHeight;
    const context = display.getContext("2d", { willReadFrequently: true });
    if (capture.settings?.mode === "shaded") {
      context.fillStyle = "#000";
      context.fillRect(0, 0, display.width, display.height);
    }
    context.drawImage(source, 0, 0);
    const pixels = context.getImageData(0, 0, display.width, display.height);
    if (capture.encoding === "linear-u8" || capture.encoding === "linear-f32") {
      const data = new Uint8ClampedArray(pixels.data);
      for (let i = 0; i < data.length; i += 1) {
        if (i % 4 !== 3) data[i] = srgb[data[i]];
      }
      context.putImageData(new ImageData(data, display.width, display.height), 0, 0);
    }
    return { display, pixels };
  })();
  if (imageCache.size >= 4) imageCache.delete(imageCache.keys().next().value);
  imageCache.set(capture.image, result);
  return result;
}

function labelFrame(capture, label) {
  const caption = element("figcaption");
  caption.append(element("b", label, `side ${label.toLowerCase()}`), document.createTextNode(title(capture)));
  if (capture?.adapter) caption.append(document.createTextNode(` · ${capture.adapter}`));
  return caption;
}

const wipeDirections = {
  vertical: { x: 1, y: 0, caption: "A Reference on the left · B Candidate on the right" },
  horizontal: { x: 0, y: 1, caption: "A Reference above · B Candidate below" },
  diagonal: { x: 1, y: -1, caption: "A Reference below left · B Candidate above right" },
};

function matchingImages(left, right) {
  return Boolean(left?.image && right?.image);
}

function imageSize(capture) {
  return `${capture.settings.width} × ${capture.settings.height}`;
}

function updateWipe() {
  const position = Number(ui.wipe.value);
  ui["wipe-value"].value = `${Math.round(position)}%`;
  const frame = ui.stage.querySelector(".wiping");
  if (!frame) return;

  const orientation = ui["wipe-orientation"].value;
  const { width, height } = frame.getBoundingClientRect();
  const fraction = position / 100;
  let x = width * fraction;
  let y = height / 2;
  let length = height;
  let angle = 90;
  let clip = `inset(0 ${100 - position}% 0 0)`;
  if (orientation === "horizontal") {
    x = width / 2;
    y = height * fraction;
    length = width;
    angle = 0;
    clip = `inset(0 0 ${100 - position}% 0)`;
  } else if (orientation === "diagonal") {
    // x - y is constant along a 45° line in display pixels.
    const offset = (width + height) * fraction - height;
    const start = Math.max(0, offset);
    const end = Math.min(width, height + offset);
    x = (start + end) / 2;
    y = x - offset;
    length = Math.SQRT2 * (end - start);
    angle = 45;
    clip = `polygon(0 ${-offset}px, 100% ${width - offset}px, 100% ${width + height}px, 0 ${width + height}px)`;
  }

  const marker = frame.querySelector(".wipe-marker");
  const knob = frame.querySelector(".wipe-knob");
  const knobRadius = knob.offsetWidth / 2;
  const insetX = Math.min(knobRadius, width / 2);
  const insetY = Math.min(knobRadius, height / 2);
  frame.querySelector(".overlay").style.clipPath = clip;
  marker.style.left = `${x}px`;
  marker.style.top = `${y}px`;
  marker.style.width = `${length}px`;
  marker.style.transform = `translate(-50%, -50%) rotate(${angle}deg)`;
  knob.style.left = `${Math.min(width - insetX, Math.max(insetX, x))}px`;
  knob.style.top = `${Math.min(height - insetY, Math.max(insetY, y))}px`;
  knob.setAttribute("aria-valuenow", position);
  knob.setAttribute("aria-orientation", orientation === "horizontal" ? "vertical" : "horizontal");
  if (frame.dataset.orientation !== orientation) {
    frame.dataset.orientation = orientation;
    frame.nextElementSibling.textContent = wipeDirections[orientation].caption;
  }
}

function moveWipeByKey(event) {
  const verticalMotion = ui["wipe-orientation"].value === "horizontal";
  const position = Number(ui.wipe.value);
  const byKey = {
    Home: 0, End: 100,
    ArrowLeft: position - 1, ArrowRight: position + 1,
    ArrowUp: position + (verticalMotion ? -1 : 1),
    ArrowDown: position + (verticalMotion ? 1 : -1),
  };
  if (!Object.hasOwn(byKey, event.key)) return;
  event.preventDefault();
  ui.wipe.value = byKey[event.key];
  updateWipe();
}

let wipeDrag = null;
const wipeResize = new ResizeObserver(updateWipe);

function beginWipeDrag(event) {
  const handle = event.target.closest(".wipe-knob, .wipe-marker");
  if (!handle || !event.isPrimary || event.button !== 0) return;
  event.preventDefault();
  if (handle.classList.contains("wipe-knob")) handle.focus({ preventScroll: true });
  wipeDrag = { id: event.pointerId, x: event.clientX, y: event.clientY, position: Number(ui.wipe.value) };
  ui.stage.setPointerCapture(event.pointerId);
}

function moveWipeDrag(event) {
  if (wipeDrag?.id !== event.pointerId) return;
  const frame = ui.stage.querySelector(".wiping");
  if (!frame) return;
  const { width, height } = frame.getBoundingClientRect();
  const direction = wipeDirections[ui["wipe-orientation"].value];
  const span = Math.abs(direction.x) * width + Math.abs(direction.y) * height;
  const movement = (event.clientX - wipeDrag.x) * direction.x + (event.clientY - wipeDrag.y) * direction.y;
  if (span > 0) {
    ui.wipe.value = wipeDrag.position + 100 * movement / span;
    updateWipe();
  }
}

const diffColors = [[68, 1, 84], [59, 82, 139], [33, 145, 140], [94, 201, 98], [253, 231, 37]];
let drawDifference = null;

function differencePreview(figure, frame, pixels) {
  const canvas = element("canvas");
  canvas.width = pixels.width;
  canvas.height = pixels.height;
  canvas.setAttribute("role", "img");
  canvas.setAttribute("aria-label", "Absolute difference image");
  frame.append(canvas);
  const legend = element("div", undefined, "diff-legend");
  const ramp = element("div", undefined, "diff-legend-ramp");
  ramp.style.backgroundImage = `linear-gradient(to right, ${diffColors.map(color => `rgb(${color.join(",")})`).join(", ")})`;
  ramp.setAttribute("aria-hidden", "true");
  const ticks = element("div", undefined, "diff-legend-ticks");
  const tickLabels = diffColors.map(() => element("span"));
  ticks.append(...tickLabels);
  legend.append(element("span", `Max channel error · ${state.diff.space}`), ramp, ticks);
  figure.append(frame, element("figcaption", "Absolute difference · gain changes the preview only"), legend);

  const context = canvas.getContext("2d");
  const heatmap = context.createImageData(pixels.width, pixels.height);
  const magnitudes = new Uint8Array(pixels.width * pixels.height);
  for (let pixel = 0; pixel < magnitudes.length; pixel += 1) {
    const offset = pixel * 4;
    magnitudes[pixel] = Math.max(pixels.data[offset], pixels.data[offset + 1], pixels.data[offset + 2]);
  }
  return (gain, falseColor) => {
    legend.hidden = !falseColor;
    canvas.style.filter = falseColor ? "" : `brightness(${gain})`;
    if (!falseColor) {
      context.putImageData(pixels, 0, 0);
      return;
    }
    const intervals = diffColors.length - 1;
    const palette = Array.from({ length: 256 }, (_, value) => {
      const stop = Math.min(1, gain * value / 255) * intervals;
      const index = Math.min(intervals - 1, Math.floor(stop));
      return diffColors[index].map((channel, i) => channel +
        (diffColors[index + 1][i] - channel) * (stop - index));
    });
    for (let pixel = 0; pixel < magnitudes.length; pixel += 1) {
      const offset = pixel * 4;
      heatmap.data.set(palette[magnitudes[pixel]], offset);
      heatmap.data[offset + 3] = 255;
    }
    context.putImageData(heatmap, 0, 0);
    for (let i = 0; i < tickLabels.length; i += 1) {
      const percent = Number((100 * i / (intervals * gain)).toFixed(2));
      tickLabels[i].textContent = `${i === intervals && gain > 1 ? "≥" : ""}${percent}%`;
    }
  };
}

function updateGain() {
  const gain = Number(ui.gain.value);
  if (drawDifference) drawDifference(gain, ui["diff-colors"].value === "false-color");
  ui["gain-value"].value = `${gain}×`;
}

function inspectPixel(frame, images) {
  frame.addEventListener("pointermove", event => {
    const bounds = frame.getBoundingClientRect();
    const first = images[0][1];
    const x = Math.floor((event.clientX - bounds.left) / bounds.width * first.width);
    const y = Math.floor((event.clientY - bounds.top) / bounds.height * first.height);
    if (x < 0 || y < 0 || x >= first.width || y >= first.height) return;
    const samples = images.map(([label, image]) => {
      if (x >= image.width || y >= image.height) return `${label} out of frame`;
      const offset = (y * image.width + x) * 4;
      return `${label} ${image.data[offset + 3] ? [...image.data.slice(offset, offset + 3)].join(", ") : "background"}`;
    });
    ui.pixel.value = `(${x}, ${y}) · PNG RGB · ${samples.join(" / ")}`;
  });
  frame.addEventListener("pointerleave", () => { ui.pixel.value = ""; });
}

async function addCanvas(frame, capture, label, overlay = false, targetSize = null) {
  const { display, pixels } = await getImage(capture);
  const canvas = document.createElement("canvas");
  canvas.width = targetSize?.width ?? display.width;
  canvas.height = targetSize?.height ?? display.height;
  canvas.setAttribute("role", "img");
  canvas.setAttribute("aria-label", `${label} ${title(capture)}`);
  if (overlay) canvas.className = "overlay";
  canvas.getContext("2d").drawImage(display, 0, 0, canvas.width, canvas.height);
  frame.append(canvas);
  return [label, pixels];
}

let stageGeneration = 0;
async function renderStage() {
  const left = record("left");
  const right = record("right");
  const generation = ++stageGeneration;
  const view = state.view;
  ui.stage.className = `stage ${view}`;
  drawDifference = null;
  wipeResize.disconnect();
  ui.stage.replaceChildren();
  ui.pixel.value = "";
  const settings = left?.settings || right?.settings;
  ui["scene-summary"].textContent = settings
    ? `${sceneName(settings.scene)} · ${settings.mode} · ${settings.width} × ${settings.height}` : "";
  if (!(left?.image || right?.image)) {
    ui.stage.append(element("p", "Select a completed capture to see its image.", "empty"));
    return;
  }
  try {
    if (view === "diff" && state.diff) {
      const figure = element("figure");
      const frame = element("div", undefined, "frame");
      const { pixels } = await getImage(state.diff);
      if (generation !== stageGeneration) return;
      drawDifference = differencePreview(figure, frame, pixels);
      ui.stage.append(figure);
      updateGain();
      return;
    }
    if (view === "wipe" && left?.image && right?.image) {
      const size = { width: left.settings.width, height: left.settings.height };
      const figure = element("figure");
      const frame = element("div", undefined, "frame wiping");
      const b = await addCanvas(frame, right, "B", false, size);
      const a = await addCanvas(frame, left, "A", true, size);
      const marker = element("span", undefined, "wipe-marker");
      marker.setAttribute("aria-hidden", "true");
      const knob = element("span", undefined, "wipe-knob");
      knob.tabIndex = 0;
      knob.setAttribute("role", "slider");
      knob.setAttribute("aria-label", "Wipe divider");
      knob.setAttribute("aria-valuemin", "0");
      knob.setAttribute("aria-valuemax", "100");
      knob.addEventListener("keydown", moveWipeByKey);
      frame.append(marker, knob);
      figure.append(frame, element("figcaption"));
      if (generation !== stageGeneration) return;
      ui.stage.append(figure);
      inspectPixel(frame, [a, b]);
      updateWipe();
      wipeResize.observe(frame);
      return;
    }
    for (const [capture, label] of [[left, "A"], [right, "B"]]) {
      const figure = element("figure");
      if (capture?.image) {
        const frame = element("div", undefined, "frame");
        const sample = await addCanvas(frame, capture, label);
        inspectPixel(frame, [sample]);
        figure.append(frame);
      }
      figure.append(labelFrame(capture, label));
      if (!capture?.image) figure.append(element("p", capture ? "See Logs for this capture." : "Choose a capture.", "empty"));
      if (generation !== stageGeneration) return;
      ui.stage.append(figure);
    }
  } catch (error) {
    if (generation === stageGeneration) ui.message.textContent = `Could not load capture image: ${error.message}`;
  }
}

function renderMetrics() {
  ui.metrics.replaceChildren();
  if (!state.diff) return;
  const result = state.diff;
  const format = value => value === 0 ? "0" : Number(value).toPrecision(4);
  const metrics = [
    ["Mean absolute error", format(result.mean_absolute_error)],
    ["Max absolute error", format(result.max_absolute_error)],
    ["Region", result.region],
    ["Color space", result.space],
  ];
  if (result.background) metrics.push(["Alpha background", result.background]);
  if (result.non_black) {
    const pixels = result.non_black;
    metrics.push(["Non-black mean error", format(pixels.mean_absolute_error)],
      ["Non-black overlap", `${(100 * pixels.overlap).toFixed(2)}%`]);
  }
  if (result.reference_foreground) {
    const pixels = result.reference_foreground;
    metrics.push(["Reference foreground mean error", format(pixels.mean_absolute_error)],
      ["Reference foreground coverage", `${(100 * pixels.coverage).toFixed(2)}%`]);
  }
  if (result.pixels_compared !== undefined) metrics.push(["Pixels compared", result.pixels_compared.toLocaleString()]);
  if (result.resized) metrics.push(["Resized B to A", `${result.source_resolution.join(" × ")} → ${result.resolution.join(" × ")}`]);
  if (result.encodings) metrics.push(["Input encodings", result.encodings.join(" / ")]);
  if (result.pixel_formats) metrics.push(["Input PNG channels (A / B)", result.pixel_formats.join(" / ")]);
  for (const [label, value] of metrics) {
    const box = element("div", undefined, "metric");
    box.append(element("dt", label), element("dd", value));
    ui.metrics.append(box);
  }
}

async function runCompare(event) {
  event?.preventDefault();
  const left = record("left");
  const right = record("right");
  if (!(left?.image && right?.image)) return;
  const generation = ++state.generation;
  ui.compare.disabled = true;
  ui.message.textContent = "Comparing captures…";
  try {
    const result = await request("/api/compare", {
      method: "POST", headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ left: left.key, right: right.key, match_filename: ui["match-filename"].checked,
        resize: left.settings.width !== right.settings.width || left.settings.height !== right.settings.height,
        target: [left.settings.width, left.settings.height] }),
    });
    if (generation !== state.generation) return;
    state.diff = result;
    renderMetrics();
    ui.views.querySelector('[data-view="diff"]').disabled = false;
    if (state.view === "diff") renderStage();
    ui.message.textContent = "";
  } catch (error) {
    if (generation === state.generation) ui.message.textContent = error.message;
  } finally {
    if (generation === state.generation) ui.compare.disabled = false;
  }
}

const isFallback = report => /fallback|unsupported/i.test(report?.mode ?? "");

function materialTag(value, side) {
  const mode = value?.mode ?? "No report";
  const kind = isFallback(value) ? " fallback" : mode === "executable-graph" ? " graph" : "";
  return element("span", `${side} · ${mode}`, `tag${kind}`);
}

function field(type, label, placeholder) {
  const input = element("input");
  input.type = type;
  input.setAttribute("aria-label", label);
  input.placeholder = placeholder;
  return input;
}

function showMaterials(container, left, right) {
  for (const [capture, side] of [[left, "A"], [right, "B"]]) {
    if (capture?.material_support) {
      const note = element("p", `${side} · ${capture.material_support}`, "backend-note");
      container.append(note);
    }
  }
  const a = left?.materials || {};
  const b = right?.materials || {};
  const paths = [...new Set([...Object.keys(a), ...Object.keys(b)])].sort();
  ui["diagnostic-context"].textContent = paths.length
    ? `${paths.length} material prim${paths.length === 1 ? "" : "s"}` : "";
  if (!paths.length) {
    container.append(element("p", "This selection has no material report. Check the renderer logs.", "empty"));
    return;
  }
  const filters = element("div", undefined, "filters");
  const query = field("search", "Filter material paths", "Filter material paths");
  const mode = element("select");
  mode.setAttribute("aria-label", "Filter material status");
  for (const [value, label] of [["all", "All statuses"], ["difference", "Different reports"], ["fallback", "Fallbacks"]]) {
    mode.add(new Option(label, value));
  }
  filters.append(query, mode);
  const results = element("div", undefined, "records");
  container.append(filters, results);
  const refresh = () => {
    results.replaceChildren();
    for (const path of paths) {
      if (!path.toLowerCase().includes(query.value.toLowerCase())) continue;
      if (mode.value === "difference" && JSON.stringify(a[path]) === JSON.stringify(b[path])) continue;
      if (mode.value === "fallback" && ![a[path], b[path]].some(isFallback)) continue;
      const details = element("details", undefined, "record");
      const summary = element("summary", path);
      const tags = element("div", undefined, "tags");
      tags.append(materialTag(a[path], "A"), materialTag(b[path], "B"));
      summary.append(tags);
      details.append(summary);
      for (const [label, entry] of [["Reference", a[path]], ["Candidate", b[path]]]) {
        if (entry) details.append(element("strong", label), element("pre", JSON.stringify(entry, null, 2)));
      }
      results.append(details);
    }
    if (!results.childElementCount) results.append(element("p", "No materials match these filters.", "empty"));
  };
  query.addEventListener("input", refresh);
  mode.addEventListener("change", refresh);
  refresh();
}

function showLogs(container, left, right) {
  const sources = [[left, "A"], [right, "B"]].filter(([item]) => item?.log);
  if (!sources.length) {
    container.append(element("p", "No renderer log is available for this selection.", "empty"));
    return;
  }
  const controls = element("div", undefined, "filters");
  const select = element("select");
  select.setAttribute("aria-label", "Renderer log source");
  for (const [index, [item, label]] of sources.entries()) select.add(new Option(`${label} · ${title(item)}`, index));
  const query = field("search", "Filter log lines", "Filter log lines");
  controls.append(select, query);
  const output = element("pre", "", "log");
  const link = element("a", "Open renderer log");
  link.target = "_blank";
  link.rel = "noopener";
  container.append(controls, link, output);
  let log = "";
  let revision = 0;
  function filter() {
    const needle = query.value.toLowerCase();
    output.textContent = log.split("\n").filter(line => line.toLowerCase().includes(needle)).join("\n") ||
                          "No log lines match.";
  }
  async function read() {
    const captured = ++revision;
    link.href = sources[select.value][0].log;
    output.textContent = "Loading renderer log…";
    try {
      const response = await fetch(link.href);
      if (!response.ok) throw new Error("Renderer log unavailable");
      const data = await response.text();
      if (captured !== revision) return;
      log = data;
      filter();
    } catch (error) {
      if (captured === revision) output.textContent = error.message;
    }
  }
  select.addEventListener("change", read);
  query.addEventListener("input", filter);
  read();
}

function showSettings(container, captures) {
  for (const [capture, name] of captures) {
    if (!capture) continue;
    container.append(element("strong", `${name} · ${title(capture)}`));
    const list = element("dl", undefined, "settings-list");
    const settings = capture.settings || {};
    for (const [label, value] of [
      ["Scene", settings.scene], ["Camera", settings.camera], ["Time code", settings.time],
      ["Mode", settings.mode], ["Machine", capture.machine],
      ["CPU material shading", settings.material_shading],
      ["CPU shadow rays", settings.no_shadows ? "Disabled" : null],
      ["Ambient", settings.ambient],
      ["Exposure stops", settings.exposure_stops],
      ["OpenUSD version", capture.openusd_version], ["Build profile", capture.profile],
      ["Installed build revision", capture.build_revision],
      ["Source checkout HEAD", capture.checkout_revision],
      ["Hydra delegate", capture.delegate], ["GPU backend", capture.gpu_backend],
      ["Material support", capture.material_support],
      ["Graphics interface", capture.hgi],
      ["Graphics context", capture.graphics_context],
      ["Display transform", transformLabel(capture)],
      ["Linear background", settings.background?.join(", ")],
      ["Raster transparency", settings.raster_transparency],
      ["Mesh complexity", settings.complexity],
      ["Lighting", settings.reference_camera_light ? "Reference camera light" : null],
      ["Distant lights", settings.distant_solid_angle ? "Solid-angle scaling" : null],
      ["Resolution", settings.width && settings.height ? `${settings.width} × ${settings.height}` : null],
      ["Adapter", capture.adapter],
      ["Requested backend", capture.requested_backend], ["Capture folder", capture.key],
      ["Encoding", capture.encoding],
    ]) {
      if (value != null) list.append(element("dt", label), element("dd", value));
    }
    container.append(list);
    if (capture.native_report) {
      const link = element("a", "Open native JSON report");
      link.href = capture.native_report;
      link.target = "_blank";
      link.rel = "noopener";
      container.append(link, element("hr"));
    }
  }
  if (!container.childElementCount) container.append(element("p", "Choose a capture to inspect its settings.", "empty"));
}

function renderDiagnostics() {
  const container = ui["diagnostic-content"];
  const left = record("left");
  const right = record("right");
  container.replaceChildren();
  ui["diagnostic-context"].textContent = "";
  for (const button of ui["diagnostic-tabs"].querySelectorAll("button")) {
    button.setAttribute("aria-pressed", String(button.dataset.tab === state.tab));
  }
  if (state.tab === "materials") showMaterials(container, left, right);
  if (state.tab === "log") showLogs(container, left, right);
  if (state.tab === "settings") showSettings(container, [[left, "A"], [right, "B"]]);
}

ui.refresh.addEventListener("click", loadCaptures);
ui["scene-tree"].addEventListener("click", event => {
  const button = event.target.closest("button[data-scene]");
  if (!button || button.dataset.scene === state.scene) return;
  const previous = { left: record("left"), right: record("right") };
  state.scene = button.dataset.scene;
  renderSceneTree([...new Set(state.captures.filter(capture => capture.image).map(sceneKey))]);
  loadReferences(state.scene);
  const sceneCaptures = state.captures.filter(capture => capture.image && sceneKey(capture) === state.scene);
  for (const side of ["left", "right"]) {
    const source = state.locks[side] && state.pinned[side] ? state.pinned[side] : previous[side];
    state.selected[side] = remapSelection(source, sceneCaptures);
    if (state.locks[side] && state.selected[side]) state.pinned[side] = record(side);
  }
  updateSelection();
});
ui["capture-tiles"].addEventListener("click", event => {
  const button = event.target.closest("button[data-capture][data-side]");
  if (!button) return;
  const side = button.dataset.side;
  const key = button.dataset.capture;
  state.selected[side] = state.selected[side] === key ? null : key;
  if (state.locks[side]) state.pinned[side] = record(side);
  updateSelection();
  ui["capture-tiles"].querySelector(
    `button[data-side="${side}"][data-capture="${CSS.escape(key)}"]`)?.focus({ preventScroll: true });
});
ui["match-filename"].addEventListener("change", updateSelection);
ui["lock-a"].addEventListener("change", event => setLock("left", event.target.checked));
ui["lock-b"].addEventListener("change", event => setLock("right", event.target.checked));
ui["comparison-form"].addEventListener("submit", runCompare);
ui.views.addEventListener("click", event => {
  if (event.target.dataset.view) selectView(event.target.dataset.view);
});
ui["diagnostic-tabs"].addEventListener("click", event => {
  if (!event.target.dataset.tab) return;
  state.tab = event.target.dataset.tab;
  renderDiagnostics();
});
ui.wipe.addEventListener("input", updateWipe);
ui["wipe-orientation"].addEventListener("change", updateWipe);
ui.stage.addEventListener("pointerdown", beginWipeDrag);
ui.stage.addEventListener("pointermove", moveWipeDrag);
ui.stage.addEventListener("lostpointercapture", event => {
  if (wipeDrag?.id === event.pointerId) wipeDrag = null;
});
ui.gain.addEventListener("input", updateGain);
ui["diff-colors"].addEventListener("change", updateGain);
loadCaptures();
