// SPDX-License-Identifier: Apache-2.0
"use strict";

const ui = Object.fromEntries([...document.querySelectorAll("[id]")].map(node => [node.id, node]));
const state = { captures: [], view: "split", tab: "materials", diff: null, generation: 0 };
const imageCache = new Map();
const sceneName = scene => String(scene ?? "").split(/[/\\]/).pop() || "Unknown scene";
const title = capture => capture?.app ? `${capture.app} · ${capture.backend ?? "unknown"}` : "Log only";
const record = side => state.captures.find(capture => capture.key === ui[side].value);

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

function captureLabel(capture) {
  return capture.app
    ? `${title(capture)} / ${sceneName(capture.settings.scene)} / ${capture.settings.mode} / ${capture.source}`
    : `Log only / ${capture.source} / ${capture.key.slice(0, 12)}`;
}

function sameSettings(a, b) {
  return Boolean(a?.settings && b?.settings &&
    ["scene", "mode", "width", "height", "time", "camera"].every(key => a.settings[key] === b.settings[key]));
}

async function loadCaptures() {
  ui.refresh.disabled = true;
  try {
    state.captures = await request("/api/captures");
    ui["capture-count"].textContent = `${state.captures.length} capture${state.captures.length === 1 ? "" : "s"}`;
    for (const side of ["left", "right"]) {
      const old = ui[side].value;
      ui[side].replaceChildren(new Option("Choose a capture", ""));
      for (const capture of state.captures) ui[side].add(new Option(captureLabel(capture), capture.key));
      if (state.captures.some(capture => capture.key === old)) ui[side].value = old;
    }
    const captures = state.captures.filter(capture => capture.image);
    if (!ui.left.value && captures.length) ui.left.value = captures[0].key;
    const left = record("left");
    const matches = captures.filter(capture => capture !== left && sameSettings(left, capture));
    const candidate = matches.find(capture => capture.backend !== left.backend) || matches[0];
    if (!ui.right.value && candidate) ui.right.value = candidate.key;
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

function updateWipe() {
  const position = Number(ui.wipe.value);
  const overlay = ui.stage.querySelector(".overlay");
  const marker = ui.stage.querySelector(".marker");
  if (overlay) overlay.style.clipPath = `inset(0 ${100 - position}% 0 0)`;
  if (marker) marker.style.left = `${position}%`;
  ui["wipe-value"].value = `${position}%`;
}

function updateGain() {
  const gain = Number(ui.gain.value);
  const diff = ui.stage.querySelector("img");
  if (state.view === "diff" && diff) diff.style.filter = `brightness(${gain})`;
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

async function addCanvas(frame, capture, label, overlay = false) {
  const { display, pixels } = await getImage(capture);
  const canvas = document.createElement("canvas");
  canvas.width = display.width;
  canvas.height = display.height;
  canvas.setAttribute("role", "img");
  canvas.setAttribute("aria-label", `${label} ${title(capture)}`);
  if (overlay) canvas.className = "overlay";
  canvas.getContext("2d").drawImage(display, 0, 0);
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
      const image = new Image();
      image.src = state.diff.image;
      image.alt = "Absolute difference image";
      frame.append(image);
      figure.append(frame, element("figcaption", "Absolute difference · gain changes the preview only"));
      ui.stage.append(figure);
      updateGain();
      return;
    }
    if (view === "wipe" && left?.image && right?.image) {
      if (left.settings.width !== right.settings.width || left.settings.height !== right.settings.height) {
        ui.stage.append(element("p", "Wipe requires matching image dimensions.", "empty"));
        return;
      }
      const figure = element("figure");
      const frame = element("div", undefined, "frame wiping");
      const a = await addCanvas(frame, left, "A");
      const b = await addCanvas(frame, right, "B", true);
      frame.append(element("span", undefined, "marker"));
      figure.append(frame, element("figcaption", "Candidate on the left of the divider · Reference on the right"));
      if (generation !== stageGeneration) return;
      ui.stage.append(figure);
      inspectPixel(frame, [a, b]);
      updateWipe();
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
  if (result.pixels_compared !== undefined) metrics.push(["Pixels compared", result.pixels_compared.toLocaleString()]);
  if (result.encodings) metrics.push(["Input encodings", result.encodings.join(" / ")]);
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
      body: JSON.stringify({ left: left.key, right: right.key, match_filename: ui["match-filename"].checked }),
    });
    if (generation !== state.generation) return;
    state.diff = result;
    renderMetrics();
    selectView(state.view);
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
      ["Mode", settings.mode], ["Adapter", capture.adapter],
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
ui.left.addEventListener("change", updateSelection);
ui.right.addEventListener("change", updateSelection);
ui["match-filename"].addEventListener("change", updateSelection);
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
ui.gain.addEventListener("input", updateGain);
loadCaptures();
