// SPDX-License-Identifier: Apache-2.0
#include "stream/stream_server.hh"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>

#include "external/civetweb/civetweb.h"
#include "external/jsonhpp/nlohmann/json.hpp"
#include "log.hh"

namespace lusdview {

namespace {
using json = nlohmann::json;

// Browser viewer: a header bar + left/right HTML control panes around a center
// canvas. The canvas draws streamed binary image frames (the full lusdview
// window, including ImGui) preserving aspect (object-fit:contain) and forwards
// raw mouse/keyboard events (in image-pixel space) so ImGui widgets are
// clickable and the camera navigates when ImGui isn't capturing the mouse.
const char* kViewerHtml = R"HTML(<!doctype html><html><head><meta charset="utf-8">
<title>lusdview stream</title>
<style>
*{box-sizing:border-box}
html,body{margin:0;height:100%;background:#15171c;color:#cdd3df;font:13px system-ui,sans-serif}
body{display:grid;grid-template-rows:42px 1fr;grid-template-columns:210px 1fr 210px;
 grid-template-areas:"head head head" "left center right";height:100vh}
#head{grid-area:head;display:flex;align-items:center;gap:10px;padding:0 12px;background:#1d2026;border-bottom:1px solid #2c313b}
#head b{color:#7fb0ff;font-size:14px}
#head input{flex:0 1 360px;background:#0f1115;border:1px solid #2c313b;color:#cdd3df;padding:4px 6px;border-radius:4px}
#stat{margin-left:auto;color:#7d8595;font:12px monospace}
.pane{background:#1a1d23;overflow:auto;padding:10px}
#left{grid-area:left;border-right:1px solid #2c313b}
#right{grid-area:right;border-left:1px solid #2c313b}
.pane h3{margin:4px 0 8px;font-size:11px;text-transform:uppercase;letter-spacing:.5px;color:#7d8595}
button,select{width:100%;margin:3px 0;background:#262b34;border:1px solid #353c48;color:#cdd3df;padding:6px;border-radius:4px;cursor:pointer}
button:hover{background:#2f3540}
.row{display:flex;gap:6px}.row button{width:auto;flex:1}
#drop{border:1px dashed #3a4150;border-radius:6px;padding:14px;text-align:center;color:#7d8595;margin:6px 0}
#drop.hot{border-color:#7fb0ff;color:#7fb0ff}
#center{grid-area:center;position:relative;background:#0c0d10;overflow:hidden}
#c{position:absolute;inset:0;width:100%;height:100%;object-fit:contain;cursor:crosshair;background:#0c0d10}
small{color:#6b7280}
</style></head><body>
<div id="head"><b>lusdview</b>
 <input id="path" placeholder="server-side USD path, then Enter (e.g. /data/scene.usda)">
 <span id="stat">connecting…</span></div>

<div id="left" class="pane">
 <h3>Scene</h3>
 <button id="openbtn">Open path</button>
 <div id="drop">Drop .usd/.usdz here<br><small>or click to upload</small>
  <input id="file" type="file" accept=".usd,.usda,.usdc,.usdz" style="display:none"></div>
 <h3>Render</h3>
 <label><small>Idle refinement</small></label>
 <select id="codec"><option value="png">PNG (lossless)</option>
  <option value="qoi">QOI (lossless)</option></select>
 <small>Moving: fast low-res JPEG. Stable: one crisp lossless frame.</small>
</div>

<div id="center"><canvas id="c"></canvas></div>

<div id="right" class="pane">
 <h3>View</h3>
 <button data-k="f">Fit to scene (F)</button>
 <div class="row"><button data-k="w">Forward (W)</button><button data-k="s">Back (S)</button></div>
 <button data-k="v">Wireframe (V)</button>
 <h3>Presets</h3>
 <div class="row"><button data-k="1">Front</button><button data-k="3">Right</button></div>
 <div class="row"><button data-k="7">Top</button><button data-k="0">Iso</button></div>
 <h3>Help</h3>
 <small>Left-drag orbit · Shift+drag or middle-drag pan · right-drag / wheel dolly · W/S or Up/Down move forward/back. ImGui widgets in the view are clickable.</small>
</div>

<script>
const cv=document.getElementById('c'),cx=cv.getContext('2d'),stat=document.getElementById('stat');
const access=window.streamAccess;
delete window.streamAccess;
const auth=access?{Authorization:'Bearer '+access}:{};
const protocols=access?['lusdview','bearer.'+Array.from(access,c=>c.charCodeAt(0).toString(16).padStart(2,'0')).join('')]:[];
const ws=new WebSocket((location.protocol==='https:'?'wss://':'ws://')+location.host+'/stream',protocols);
ws.binaryType='blob';
let frames=0,last=performance.now();
function send(o){ if(ws.readyState===1) ws.send(JSON.stringify(o)); }
// Ask the server to render at the center pane's pixel size so the headless
// composite matches the canvas (no letterbox bars, crisp text).
function sendSize(){const r=document.getElementById('center').getBoundingClientRect();
 send({t:'resize',w:Math.round(r.width),h:Math.round(r.height)});}
ws.onopen=()=>{stat.textContent='connected';sendSize();};
ws.onclose=()=>stat.textContent='disconnected';
ws.onerror=()=>stat.textContent='error';
ws.onmessage=ev=>{createImageBitmap(ev.data).then(b=>{
  if(cv.width!==b.width||cv.height!==b.height){cv.width=b.width;cv.height=b.height;}
  cx.drawImage(b,0,0); b.close(); frames++;
  const now=performance.now(); if(now-last>1000){stat.textContent=frames+' fps · '+cv.width+'×'+cv.height;frames=0;last=now;}
});};
let rsz; window.addEventListener('resize',()=>{clearTimeout(rsz);rsz=setTimeout(sendSize,200);});

// Map a DOM event to image-pixel coords inside the contain-fitted canvas.
function coords(e){
  const r=cv.getBoundingClientRect(), iw=cv.width||1, ih=cv.height||1;
  const s=Math.min(r.width/iw, r.height/ih), dw=iw*s, dh=ih*s;
  const ox=r.left+(r.width-dw)/2, oy=r.top+(r.height-dh)/2;
  let x=(e.clientX-ox)/s, y=(e.clientY-oy)/s;
  x=Math.max(0,Math.min(iw,x)); y=Math.max(0,Math.min(ih,y));
  return {x,y};
}
const mods=e=>({shift:e.shiftKey,ctrl:e.ctrlKey,alt:e.altKey});
let pendMove=null;
function flushMove(){ if(pendMove){send(pendMove);pendMove=null;} requestAnimationFrame(flushMove); }
requestAnimationFrame(flushMove);
cv.addEventListener('contextmenu',e=>e.preventDefault());
cv.addEventListener('mousemove',e=>{const p=coords(e);pendMove={t:'m',x:p.x,y:p.y,...mods(e)};});
cv.addEventListener('mousedown',e=>{const p=coords(e);send({t:'d',b:e.button,x:p.x,y:p.y,...mods(e)});});
window.addEventListener('mouseup',e=>{const p=coords(e);send({t:'u',b:e.button,x:p.x,y:p.y});});
cv.addEventListener('wheel',e=>{e.preventDefault();const p=coords(e);send({t:'w',wheel:(e.deltaY>0?-1:1),x:p.x,y:p.y});},{passive:false});
// Forward keyboard (press + release, with modifiers) so ImGui widgets/text and
// the viewport hotkeys work. Skip when typing in the page's own input fields.
const navKeys=['Tab','Backspace','Delete','ArrowLeft','ArrowRight','ArrowUp','ArrowDown','Home','End','PageUp','PageDown',' '];
function keyEv(e,down){ if(e.target.tagName==='INPUT')return;
  send({t:'k',k:e.key,down:down,shift:e.shiftKey,ctrl:e.ctrlKey,alt:e.altKey});
  if(navKeys.includes(e.key)) e.preventDefault(); }  // stop page scroll/back-nav
window.addEventListener('keydown',e=>keyEv(e,true));
window.addEventListener('keyup',e=>keyEv(e,false));

// Controls (buttons synthesize a key press).
document.querySelectorAll('[data-k]').forEach(b=>b.onclick=()=>send({t:'k',k:b.dataset.k,down:true}));
document.getElementById('codec').onchange=e=>send({t:'codec',v:e.target.value});
const path=document.getElementById('path');
function openPath(){ if(path.value.trim()) send({t:'load',path:path.value.trim()}); }
document.getElementById('openbtn').onclick=openPath;
path.addEventListener('keydown',e=>{ if(e.key==='Enter') openPath(); });

// Upload (drag-drop or click).
const drop=document.getElementById('drop'),file=document.getElementById('file');
drop.onclick=()=>file.click();
file.onchange=()=>{ if(file.files[0]) upload(file.files[0]); };
['dragenter','dragover'].forEach(ev=>drop.addEventListener(ev,e=>{e.preventDefault();drop.classList.add('hot');}));
['dragleave','drop'].forEach(ev=>drop.addEventListener(ev,e=>{e.preventDefault();drop.classList.remove('hot');}));
drop.addEventListener('drop',e=>{ if(e.dataTransfer.files[0]) upload(e.dataTransfer.files[0]); });
async function upload(f){
  stat.textContent='uploading '+f.name+'…';
  try{ const r=await fetch('/upload?name='+encodeURIComponent(f.name),{method:'POST',headers:auth,body:f});
       const j=await r.json(); stat.textContent=j.ok?('loaded '+j.path):('upload failed: '+(j.error||'')); }
  catch(err){ stat.textContent='upload error'; }
}
</script></body></html>)HTML";

StreamServer* Self(void* u) { return static_cast<StreamServer*>(u); }

// Sanitize an uploaded filename to a bare basename (no path traversal).
std::string SafeBasename(const std::string& name) {
  size_t slash = name.find_last_of("/\\");
  std::string base = (slash == std::string::npos) ? name : name.substr(slash + 1);
  if (base.empty() || base == "." || base == "..") base = "upload.usdz";
  return base;
}
}  // namespace

StreamServer::~StreamServer() { stop(); }

bool StreamServer::allowed(const mg_connection* conn) const {
  return peer_.empty() || peer_ == mg_get_request_info(conn)->remote_addr;
}

bool StreamServer::authorized(const mg_connection* conn) const {
  if (bearerAuth_.empty()) return true;
  const char* header = mg_get_header(conn, "Authorization");
  // Browser clients offer the token as a separate protocol. Commas may
  // have optional whitespace. Ignore stale Basic credentials on upgrades.
  const char* offered = mg_get_request_info(conn)->acceptedWebSocketSubprotocol
                            ? mg_get_header(conn, "Sec-WebSocket-Protocol")
                            : nullptr;
  const bool socket = offered && std::strchr(offered, ',');
  if (socket) {
    header = std::strchr(offered, ',') + 1;
    header += std::strspn(header, " \t");
  }
  if (!header) return false;
  const auto& expected = socket ? socketAuth_ : bearerAuth_;
  if (std::strlen(header) != expected.size()) return false;
  volatile unsigned diff = 0;
  for (size_t i = 0; i < expected.size(); ++i)
    diff = diff | static_cast<unsigned>(header[i] ^ expected[i]);
  return diff == 0;
}

int StreamServer::wsConnect(const mg_connection* conn, void* u) {
  auto* server = Self(u);
  if (!server->allowed(conn) || !server->authorized(conn)) {
    LOGW("stream: WebSocket rejected (peer or token)");
    return 1;
  }
  if (server->review_) {
    const char* origin = mg_get_header(conn, "Origin");
    if (origin && server->origin_ == origin) return 0;
    // A private DNS alias is opt-in. Never trust an arbitrary Host header.
    const char* alias = std::getenv("LUSDVIEW_STREAM_REVIEW_HOST");
    if (origin && alias && *alias &&
        std::strspn(alias, "abcdefghijklmnopqrstuvwxyz0123456789.-") == std::strlen(alias)) {
      const auto port = std::to_string(mg_get_request_info(conn)->server_port);
      const std::string host = std::string(alias) + ":" + port;
      const char* requested = mg_get_header(conn, "Host");
      if (requested && host == requested && "http://" + host == origin) return 0;
    }
    LOGW("stream: WebSocket rejected (unexpected origin)");
    return 1;
  }
  if (!server->viewOnly_ && server->bearerAuth_.empty()) return 0;
  const char* origin = mg_get_header(conn, "Origin");
  const char* host = mg_get_header(conn, "Host");
  if (!origin) return 0;  // Non-browser clients.
  return host && (std::string("http://") + host == origin ||
                  std::string("https://") + host == origin) ? 0 : 1;
}

void StreamServer::wsReady(mg_connection* c, void* u) {
  StreamServer* s = Self(u);
  std::lock_guard<std::mutex> lk(s->connMu_);
  s->conns_.push_back(c);
}

void StreamServer::wsClose(const mg_connection* c, void* u) {
  StreamServer* s = Self(u);
  std::lock_guard<std::mutex> lk(s->connMu_);
  std::lock_guard<std::mutex> reviewLock(s->reviewMu_);
  s->frozen_.erase(c);
  s->conns_.erase(std::remove(s->conns_.begin(), s->conns_.end(),
                              const_cast<mg_connection*>(c)),
                  s->conns_.end());
}

int StreamServer::wsData(mg_connection* conn, int bits, char* data, size_t len,
                         void* u) {
  const int opcode = bits & 0xf;
  if (opcode == MG_WEBSOCKET_OPCODE_CONNECTION_CLOSE) return 0;
  if (opcode != MG_WEBSOCKET_OPCODE_TEXT || !data || len == 0) return 1;
  if (Self(u)->viewOnly_ || len > 512 * 1024) return 1;
  StreamServer* s = Self(u);
  json j = json::parse(std::string(data, len), nullptr, /*exceptions=*/false);
  if (!j.is_object() || !j.contains("t") || !j["t"].is_string()) return 1;
  const std::string t = j["t"].get<std::string>();
  auto num = [&](const char* k) -> float {
    return (j.contains(k) && j[k].is_number()) ? j[k].get<float>() : 0.f;
  };
  auto boolean = [&](const char* k) -> bool {
    return j.contains(k) && j[k].is_boolean() && j[k].get<bool>();
  };
  auto str = [&](const char* k) -> std::string {
    return (j.contains(k) && j[k].is_string()) ? j[k].get<std::string>() : "";
  };
  if (s->review_) {
    // The review endpoint never accepts path loads, uploads or resizes.
    if (t == "freeze" || t == "submit" || t == "resume") {
      auto reply = [conn](const json& value) {
        const std::string msg = value.dump();
        mg_websocket_write(conn, MG_WEBSOCKET_OPCODE_TEXT, msg.data(), msg.size());
        return 1;
      };
      std::unique_lock<std::mutex> lock(s->reviewMu_);
      if (t == "resume") {
        s->frozen_.erase(conn);
        return 1;
      }
      if (t == "freeze") {
        for (const auto& frame : s->recent_) {
          if (j["id"] != frame->id) continue;
          s->frozen_[conn] = frame;
          lock.unlock();
          return reply({{"frozen", frame->id}});
        }
        lock.unlock();
        return reply({{"error", "Frame expired. Return to View and retry."}});
      }
      auto frozen = s->frozen_.find(conn);
      const auto& shapes = j["shapes"];
      const auto note = str("note");
      bool valid = frozen != s->frozen_.end() && frozen->second->id == j["id"] &&
                   shapes.is_array() && !shapes.empty() && shapes.size() <= 128 &&
                   note.size() <= 4096;
      size_t count = 0;
      for (const auto& shape : shapes) {
        if (!valid || !shape.is_object() || shape.size() != 2 ||
            !shape.contains("kind") || !shape.contains("points")) {
          valid = false;
          break;
        }
        const auto& kind = shape["kind"];
        const auto& pts = shape["points"];
        valid = pts.is_array() && pts.size() >= 2 &&
                (kind == "free" || (pts.size() == 2 &&
                 (kind == "rect" || kind == "oval" || kind == "line")));
        for (const auto& pt : pts) {
          if (!valid || ++count > 8192 || !pt.is_array() || pt.size() != 2 ||
              !pt[0].is_number() || !pt[1].is_number() ||
              pt[0] < 0 || pt[0] > 1 || pt[1] < 0 || pt[1] > 1) {
            valid = false;
            break;
          }
        }
      }
      if (!valid) {
        lock.unlock();
        return reply({{"error", "Invalid review or too many strokes."}});
      }
      auto f = s->submitted_ = frozen->second;
      const auto revision = ++s->revision_;
      s->report_ = json{{"available", true}, {"revision", revision}, {"frame", f->id},
                        {"time", f->time}, {"window_width", f->width},
                        {"window_height", f->height}, {"note", note}, {"shapes", shapes},
                        {"format", f->bytes.front() == 137 ? "png" : "jpeg"}}.dump();
      lock.unlock();
      return reply({{"submitted", revision}});
    }
    if (t != "m" && t != "d" && t != "u" && t != "w" && t != "k") return 1;
    if (len > 1024 || !std::isfinite(num("x")) || !std::isfinite(num("y")) ||
        std::abs(num("x")) > 65536 || std::abs(num("y")) > 65536 ||
        !(num("b") >= 0 && num("b") <= 2) || !(std::abs(num("wheel")) <= 10)) return 1;
  }
  StreamNav cmd;
  if (t == "m") {
    cmd.type = StreamNav::MouseMove; cmd.x = num("x"); cmd.y = num("y");
    cmd.shift = boolean("shift"); cmd.ctrl = boolean("ctrl"); cmd.alt = boolean("alt");
  } else if (t == "d" || t == "u") {
    cmd.type = StreamNav::MouseButton; cmd.down = (t == "d");
    cmd.button = static_cast<int>(num("b"));
    cmd.x = num("x"); cmd.y = num("y");
    cmd.shift = boolean("shift"); cmd.ctrl = boolean("ctrl"); cmd.alt = boolean("alt");
  } else if (t == "w") {
    cmd.type = StreamNav::Wheel; cmd.wheel = num("wheel");
    cmd.x = num("x"); cmd.y = num("y");
  } else if (t == "k") {
    cmd.type = StreamNav::Key; cmd.str = str("k");
    cmd.down = !j.contains("down") || (j["down"].is_boolean() && j["down"].get<bool>());
    cmd.shift = boolean("shift"); cmd.ctrl = boolean("ctrl"); cmd.alt = boolean("alt");
  } else if (t == "load") {
    cmd.type = StreamNav::Load; cmd.str = str("path");
    if (cmd.str.empty()) return 1;
  } else if (t == "codec") {
    cmd.type = StreamNav::Codec; cmd.str = str("v");
  } else if (t == "resize") {
    cmd.type = StreamNav::Resize;
    cmd.w = static_cast<int>(num("w")); cmd.h = static_cast<int>(num("h"));
  } else {
    return 1;
  }
  s->enqueue(cmd);
  return 1;
}

int StreamServer::httpHandler(mg_connection* conn, void* u) {
  auto* server = Self(u);
  if (!server->allowed(conn)) {
    mg_send_http_error(conn, 403, "Forbidden");
    return 403;
  }
  if (!server->authorized(conn)) {
    static const char login[] = R"HTML(<!doctype html><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>lusdview · Access token</title><link rel="icon" href="data:,">
<style>body{background:#101217;color:#eee;font:16px system-ui;margin:12vh auto;width:min(90%,420px)}
input,button{box-sizing:border-box;font:inherit;padding:12px;border-radius:6px;border:0;width:100%;margin-top:12px}
button{background:#9bd1ff;cursor:pointer}</style>
<h2>lusdview</h2><form autocomplete="off"><label>Bearer token
<input id="token" type="password" autocomplete="off" required autofocus></label>
<button>Connect</button><p role="alert"></p></form>
<script>
const cacheKey='lusdview.bearer';
async function connectToken(value){
  const button=document.querySelector('button');
  if(button.disabled)return;
  button.disabled=true;
  const message=document.querySelector('p');
  try{
    const response=await fetch(location.pathname,{headers:{Authorization:'Bearer '+value},
        cache:'no-store',credentials:'omit',redirect:'error'});
    if(!response.ok){
      if(response.status===401){
        try{sessionStorage.removeItem(cacheKey)}catch{}
      }
      message.textContent='Access denied';return;
    }
    try{sessionStorage.setItem(cacheKey,value)}catch{}
    if(response.headers.get('content-type')?.startsWith('image/')){
      location.replace(URL.createObjectURL(await response.blob()));return;
    }
    const html=await response.text();
    document.open();
    window.streamAccess=value;
    document.write(html);
    document.close();
  }catch{message.textContent='Failed to connect'}
  finally{button.disabled=false}
}
document.querySelector('form').onsubmit=e=>{
  e.preventDefault();
  connectToken(document.querySelector('#token').value.trim().replace(/^Bearer +/i,''));
};
try{
  const cached=sessionStorage.getItem(cacheKey);
  if(cached)connectToken(cached);
}catch{}
</script>)HTML";
    // Only a top-level navigation receives the public login shell.
    // API calls and failed token submissions still get a Bearer challenge.
    const auto* info = mg_get_request_info(conn);
    const char* mode = mg_get_header(conn, "Sec-Fetch-Mode");
    const char* accept = mg_get_header(conn, "Accept");
    const bool navigation = !mg_get_header(conn, "Authorization") &&
        !std::strcmp(info->request_method, "GET") && info->local_uri &&
        !std::strcmp(info->local_uri, "/") &&
        (mode ? !std::strcmp(mode, "navigate") : accept && std::strstr(accept, "text/html"));
    mg_printf(conn, "%s"
                    "Content-Type: text/html; charset=utf-8\r\n"
                    "Content-Security-Policy: frame-ancestors 'none'\r\n"
                    "Cache-Control: no-store\r\nContent-Length: %zu\r\n\r\n%s",
                    navigation ? "HTTP/1.1 200 OK\r\n" :
                        "HTTP/1.1 401 Unauthorized\r\nWWW-Authenticate: Bearer realm=\"lusdview\"\r\n",
                    sizeof(login) - 1, login);
    return navigation ? 200 : 401;
  }
  if (server->review_ || server->viewOnly_) {
    const char* comparison = std::getenv("LUSDVIEW_STREAM_COMPARISON_PNG");
    const char* uri = mg_get_request_info(conn)->local_uri;
    if (comparison && *comparison && uri && !std::strcmp(uri, "/comparison.png")) {
      mg_send_file(conn, comparison);
      return 200;
    }
    if (!uri || std::strcmp(uri, "/")) {
      mg_send_http_error(conn, 404, "Not found");
      return 404;
    }
    std::string html =
#include "stream/review_page.inc"
        ;
    if (server->review_) html.replace(html.find("data-edit=0"), std::strlen("data-edit=0"), "data-edit=1");
    if (comparison && *comparison)
      html.replace(html.find("hidden id=compare"), std::strlen("hidden id=compare"), "id=compare");
    mg_printf(conn, "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
                    "Content-Length: %zu\r\n\r\n%s", html.size(), html.c_str());
    return 200;
  }
  mg_printf(conn,
            "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
            "Access-Control-Allow-Origin: *\r\nContent-Length: %d\r\n\r\n%s",
            static_cast<int>(std::strlen(kViewerHtml)), kViewerHtml);
  return 200;
}

// POST /upload?name=foo.usdz  — body is the raw file. Saves it under the system
// temp dir and queues a Load so the main thread opens it.
int StreamServer::uploadHandler(mg_connection* conn, void* u) {
  StreamServer* s = Self(u);
  if (!s->authorized(conn)) {
    mg_send_http_error(conn, 401, "Unauthorized");
    return 401;
  }
  const mg_request_info* ri = mg_get_request_info(conn);
  auto reply = [&](bool ok, const std::string& msg) {
    json r = ok ? json{{"ok", true}, {"path", msg}}
                : json{{"ok", false}, {"error", msg}};
    const std::string body = r.dump();
    mg_printf(conn,
              "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
              "Access-Control-Allow-Origin: *\r\nContent-Length: %d\r\n\r\n%s",
              static_cast<int>(body.size()), body.c_str());
    return 200;
  };
  if (!ri || std::strcmp(ri->request_method, "POST") != 0)
    return reply(false, "POST required");

  char nameBuf[512] = "upload.usdz";
  if (ri->query_string)
    mg_get_var(ri->query_string, std::strlen(ri->query_string), "name", nameBuf,
               sizeof(nameBuf));

  std::error_code ec;
  std::filesystem::path dir =
      std::filesystem::temp_directory_path(ec) / "lusdview_uploads";
  std::filesystem::create_directories(dir, ec);
  std::filesystem::path out = dir / SafeBasename(nameBuf);

  std::ofstream ofs(out, std::ios::binary | std::ios::trunc);
  if (!ofs) return reply(false, "cannot write temp file");
  char buf[65536];
  int n;
  long long total = 0;
  while ((n = mg_read(conn, buf, sizeof(buf))) > 0) {
    ofs.write(buf, n);
    total += n;
  }
  ofs.close();
  if (total <= 0) return reply(false, "empty upload");

  LOGI("stream: received upload %s (%lld bytes)", out.string().c_str(), total);
  StreamNav cmd;
  cmd.type = StreamNav::Load;
  cmd.str = out.string();
  s->enqueue(cmd);
  return reply(true, out.string());
}

bool StreamServer::start(int port) {
  std::string ports = std::to_string(port);
  viewOnly_ = review_ = false;
  peer_.clear();
  origin_.clear();
  socketAuth_.clear();
  bearerAuth_.clear();
  // Read once at startup. A configured but invalid file must never silently
  // enable an unauthenticated listener.
  if (const char* path = std::getenv("LUSDVIEW_STREAM_TOKEN_FILE")) {
    std::ifstream input(path, std::ios::binary);
    char buffer[260];
    input.read(buffer, sizeof(buffer));
    std::string token(buffer, static_cast<size_t>(input.gcount()));
    if (!token.empty() && token.back() == '\n') token.pop_back();
    if (!token.empty() && token.back() == '\r') token.pop_back();
    if (!input.eof() || input.bad() || token.size() < 32 || token.size() > 256 ||
        !std::all_of(token.begin(), token.end(), [](unsigned char c) {
          return c >= 33 && c <= 126;
        })) {
      LOGE("stream: invalid token file (expected 32-256 printable non-space ASCII characters)");
      return false;
    }
    bearerAuth_ = "Bearer " + token;
    // Browser WebSocket cannot set Authorization. Offer a second protocol
    // carrying the token in hex, but only negotiate the public protocol name.
    socketAuth_ = "bearer.";
    constexpr char digits[] = "0123456789abcdef";
    for (unsigned char c : token) {
      socketAuth_ += digits[c >> 4];
      socketAuth_ += digits[c & 15];
    }
  }
  if (const char* ip = std::getenv("LUSDVIEW_STREAM_VIEW_ONLY_IPV4")) {
    if (!*ip || std::strspn(ip, "0123456789.") != std::strlen(ip)) return false;
    ports = std::string(ip) + ":" + ports;
    viewOnly_ = true;
  } else if (const char* bind = std::getenv("LUSDVIEW_STREAM_REVIEW_IPV4")) {
    const char* peer = std::getenv("LUSDVIEW_STREAM_REVIEW_PEER");
    if (!peer) peer = "127.0.0.1";
    if (!*bind || !*peer || std::strspn(bind, "0123456789.") != std::strlen(bind) ||
        std::strspn(peer, "0123456789.") != std::strlen(peer)) return false;
    peer_ = peer;
    ports = std::string(bind) + ":" + ports;
    origin_ = "http://" + ports;
    review_ = true;
  }
  const char* options[] = {"listening_ports", ports.c_str(), "num_threads", "6",
                           "enable_websocket_ping_pong", "yes", "websocket_timeout_ms", "15000",
                           nullptr};
  ctx_ = mg_start(nullptr, this, options);
  if (!ctx_) {
    LOGE("stream: failed to start HTTP server on port %d", port);
    return false;
  }
  static const char* names[] = {"lusdview"};
  static mg_websocket_subprotocols protocols{1, names};
  mg_set_websocket_handler_with_subprotocols(ctx_, "/stream", &protocols,
                                            wsConnect, wsReady, wsData, wsClose, this);
  if (!review_ && !viewOnly_) mg_set_request_handler(ctx_, "/upload", uploadHandler, this);
  mg_set_request_handler(ctx_, "/", httpHandler, this);
  LOGI("stream server listening on %s (WebSocket /stream)", ports.c_str());
  return true;
}

void StreamServer::stop() {
  if (ctx_) {
    mg_stop(ctx_);
    ctx_ = nullptr;
  }
  std::lock_guard<std::mutex> lk(connMu_);
  conns_.clear();
}

int StreamServer::clientCount() {
  std::lock_guard<std::mutex> lk(connMu_);
  return static_cast<int>(conns_.size());
}

std::string StreamServer::annotation(std::vector<uint8_t>* pixels) {
  std::lock_guard<std::mutex> lock(reviewMu_);
  if (pixels && submitted_) *pixels = submitted_->bytes;
  return report_;
}

void StreamServer::pushFrame(const uint8_t* data, size_t len, int width, int height,
                             double time) {
  if (!data || len == 0) return;
  std::lock_guard<std::mutex> lk(connMu_);
  std::string meta;
  if (review_) {
    std::lock_guard<std::mutex> reviewLock(reviewMu_);
    auto frame = std::make_shared<Frame>(Frame{++serial_, width, height, time,
                                              {data, data + len}});
    recent_.push_back(frame);
    // Keep enough motion previews for a round trip without retaining eight
    // potentially large lossless captures.
    size_t total = 0;
    for (const auto& item : recent_) total += item->bytes.size();
    while (recent_.size() > 1 && (recent_.size() > 8 || total > 32 * 1024 * 1024)) {
      total -= recent_.front()->bytes.size();
      recent_.pop_front();
    }
    meta = json{{"id", serial_}, {"width", width}, {"height", height}, {"time", time}}.dump();
  }
  for (mg_connection* c : conns_) {
    if (review_) mg_websocket_write(c, MG_WEBSOCKET_OPCODE_TEXT, meta.data(), meta.size());
    mg_websocket_write(c, MG_WEBSOCKET_OPCODE_BINARY,
                       reinterpret_cast<const char*>(data), len);
  }
}

void StreamServer::enqueue(const StreamNav& cmd) {
  std::lock_guard<std::mutex> lk(inMu_);
  if (input_.size() < 8192) input_.push_back(cmd);  // cap backlog
}

std::vector<StreamNav> StreamServer::takeInput() {
  std::lock_guard<std::mutex> lk(inMu_);
  std::vector<StreamNav> out;
  out.swap(input_);
  return out;
}

}  // namespace lusdview
