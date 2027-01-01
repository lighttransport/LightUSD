// SPDX-License-Identifier: Apache-2.0
R"HTML(<!doctype html>
<html lang="en" data-edit=0>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>lusdview · Review</title><link rel="icon" href="data:,">
<style>
*{box-sizing:border-box}
body{margin:0;height:100dvh;display:flex;flex-direction:column;background:#101217;color:#e5eaf3;font:14px system-ui,sans-serif}
header,section,footer{display:flex;flex-wrap:wrap;align-items:center;gap:6px;padding:8px 12px;background:#1c2029}
header{border-bottom:1px solid #343944}b{color:#98c9ff;margin-right:10px}
button,input,a{font:inherit;color:inherit;border:1px solid #414858;background:#292f3b;border-radius:6px;padding:6px 10px}
button,a{cursor:pointer;touch-action:manipulation}button:hover,a:hover{background:#3c465a}
button[aria-pressed=true],#submit{background:#9bd1ff;color:#101824;border-color:transparent}
button:disabled{opacity:.45;cursor:default}input{flex:1;min-width:140px;background:#11151c}
[hidden],html[data-edit="0"] [data-mode]:not([data-mode=view]){display:none}
#minus{margin-left:auto}#fit{min-width:86px}#stage{position:relative;min-height:0;flex:1;overflow:hidden;touch-action:none;user-select:none;outline:none}
canvas{position:absolute;pointer-events:none}footer{color:#b9c5d8;font-size:13px}#status{margin-left:auto;color:#9bd1ff}
</style>
<header><b>lusdview</b>
<button data-mode=view>View</button><button data-mode=edit>Edit</button><button data-mode=annotate>Annotate</button>
<button id=minus aria-label="Zoom out">−</button><button id=fit title="Reset zoom and pan">Fit</button>
<button id=plus aria-label="Zoom in">+</button><a hidden id=compare href="/comparison.png" target="_blank" rel="noopener">Comparison PNG</a>
<button id=forget hidden>Forget token</button>
</header>
<section id=tools hidden>
<button data-tool=rect>Rect</button><button data-tool=oval>Oval</button><button data-tool=free>Free draw</button><button data-tool=line>Line</button>
<button id=undo>Undo</button><button id=clear>Clear</button>
<input id=note maxlength=1000 placeholder="What should the agent inspect?" aria-label="Review note">
<button id=submit disabled>Send to MCP</button>
</section>
<div id=stage tabindex=0 aria-label="Streamed viewer"><canvas id=scene></canvas><canvas id=marks></canvas></div>
<footer><span id=hint></span><span id=status role=status>Connecting…</span></footer>
<script>
const $=id=>document.getElementById(id);
const stage=$('stage'), scene=$('scene'), marks=$('marks'), ctx=marks.getContext('2d');
const editable=document.documentElement.dataset.edit==='1';
const access=window.streamAccess;
delete window.streamAccess;
const auth=access?{Authorization:'Bearer '+access}:{};
const protocols=access?['lusdview','bearer.'+Array.from(access,c=>c.charCodeAt(0).toString(16).padStart(2,'0')).join('')]:[];
let ws, retry=0, timer;
const endpoint=(location.protocol==='https:'?'wss://':'ws://')+location.host+'/stream';
if(access){
  $('forget').hidden=false;
  $('forget').onclick=()=>{
    if(dirty && !confirm('Discard unsent annotations and forget token?'))return;
    try{sessionStorage.removeItem('lusdview.bearer')}catch{}
    location.reload();
  };
}
if(access) $('compare').onclick=async e=>{
  e.preventDefault();
  const tab=window.open('about:blank','_blank');
  if(!tab)return;
  tab.opener=null;
  try{
    const r=await fetch('/comparison.png',{headers:auth,cache:'no-store'});
    if(!r.ok)throw Error();
    const url=URL.createObjectURL(await r.blob());
    tab.location.replace(url);
    setTimeout(()=>URL.revokeObjectURL(url),60000);
  }catch{tab.close();status('Comparison unavailable')}
};
let mode='view', tool='rect', zoom=1, dx=0, dy=0, drag=null, shapes=[], dirty=false;
let metadata={}, live=null, shown=null, pinned=false, sequence=0, decoded=0;
const held=new Map();
const status=text=>$('status').textContent=text;
const send=m=>{if(editable && ws.readyState===1) ws.send(JSON.stringify(m))};
const clamp=(x,a,b)=>Math.min(b,Math.max(a,x));
function layout(){
  const w=stage.clientWidth,h=stage.clientHeight;
  const scale=zoom*Math.min(w/scene.width,h/scene.height);
  const sw=scene.width*scale,sh=scene.height*scale;
  const mx=Math.max(0,(sw-w)/2),my=Math.max(0,(sh-h)/2);
  dx=clamp(dx,-mx,mx); dy=clamp(dy,-my,my);
  for(const c of [scene,marks]) Object.assign(c.style,{
    width:sw+'px',height:sh+'px',left:((w-sw)/2+dx)+'px',top:((h-sh)/2+dy)+'px'});
  $('fit').textContent=zoom===1?'Fit':'Fit · '+Math.round(100*zoom)+'%';
}
function magnify(factor,e){
  const r=stage.getBoundingClientRect(), next=clamp(zoom*factor,1,12);
  const x=e?e.clientX-r.left-r.width/2:0,y=e?e.clientY-r.top-r.height/2:0;
  dx=x+(dx-x)*next/zoom; dy=y+(dy-y)*next/zoom; zoom=next; layout();
}
$('plus').onclick=()=>magnify(1.25);
$('minus').onclick=()=>magnify(.8);
$('fit').onclick=()=>{zoom=1;dx=dy=0;layout()};
new ResizeObserver(layout).observe(stage);
function show(){
  if(!live || mode==='annotate') return;
  shown=live.meta;
  const b=live.bitmap;
  if(scene.width!==b.width || scene.height!==b.height){
    marks.width=scene.width=b.width; marks.height=scene.height=b.height; layout();
  }
  scene.getContext('2d').drawImage(b,0,0);
  status(b.width+' × '+b.height+(shown.time!=null?' · frame '+shown.time:''));
}
async function receive(e){
  if(e.target!==ws)return;
  retry=0;
  if(typeof e.data==='string'){
    const m=JSON.parse(e.data);
    if(m.id) metadata=m;
    if(m.frozen && mode==='annotate' && m.frozen===shown.id){
      pinned=true; status('Frame frozen'); paint();
    }
    if(m.error) status(m.error);
    if(m.submitted){dirty=false;status('Saved #'+m.submitted+' · Ask the agent to inspect it in chat.')}
    return;
  }
  const meta=metadata, n=++sequence;
  const bitmap=await createImageBitmap(e.data);
  if(e.target!==ws || n<decoded){bitmap.close();return}
  decoded=n;
  if(live) live.bitmap.close();
  live={meta,bitmap}; show();
};
function reconnect(){
  clearTimeout(timer);
  const socket=ws=new WebSocket(endpoint,protocols);
  socket.onmessage=receive;
  socket.onopen=()=>{
    if(mode==='annotate')status('Reconnected · return to View to freeze a new frame');
    else status('Connected · waiting for frame');
  };
  socket.onclose=()=>{
    if(ws!==socket)return;
    pinned=false;$('submit').disabled=true;release();
    const seconds=Math.min(15,2**Math.min(retry++,4));
    status('Disconnected · retrying in '+seconds+'s');
    timer=setTimeout(reconnect,seconds*1000);
  };
}
window.addEventListener('online',()=>{if(ws.readyState===WebSocket.CLOSED)reconnect()});
function paint(){
  const w=marks.width,h=marks.height;
  ctx.clearRect(0,0,w,h);
  ctx.lineJoin=ctx.lineCap='round';
  for(const s of shapes){
    const [[x,y],[u,v]]=s.points.map(([a,b])=>[a*w,b*h]);
    ctx.beginPath();
    if(s.kind==='rect') ctx.rect(x,y,u-x,v-y);
    else if(s.kind==='oval') ctx.ellipse((x+u)/2,(y+v)/2,Math.abs(u-x)/2,Math.abs(v-y)/2,0,0,2*Math.PI);
    else {ctx.moveTo(x,y); for(const [a,b] of s.points) ctx.lineTo(a*w,b*h)}
    for(const [color,width] of [['#240b15',5],['#ff5265',3]]){
      ctx.lineWidth=width*Math.max(.6,w/1600);ctx.strokeStyle=color;ctx.stroke();
    }
  }
  $('submit').disabled=!pinned || !shapes.length;
}
function choose(kind){
  tool=kind;
  document.querySelectorAll('[data-tool]').forEach(b=>b.setAttribute('aria-pressed',b.dataset.tool===tool));
}
document.querySelectorAll('[data-tool]').forEach(b=>b.onclick=()=>choose(b.dataset.tool));
choose(tool);
$('undo').onclick=()=>{shapes.pop();dirty=true;paint()};
$('clear').onclick=()=>{shapes=[];dirty=true;paint()};
$('note').oninput=()=>dirty=true;
$('submit').onclick=()=>{
  if(shapes.reduce((n,s)=>n+s.points.length,0)>8192){status('Too many points · undo a stroke');return}
  send({t:'submit',id:shown.id,note:$('note').value,shapes});
};
function release(){
  if(drag?.type==='edit') send({t:'u',b:drag.button,...drag.last});
  drag=null;
  for(const k of held.values()) send({t:'k',k,down:false});
  held.clear();
}
function switchMode(next){
  if(!editable && next!=='view') return;
  if(next==='annotate' && !shown?.id){status('Wait for the first frame');return}
  if(mode===next && next==='annotate') return;
  if(mode==='annotate'){
    if(dirty && (shapes.length || $('note').value) && !confirm('Discard unsent annotations?')) return;
    send({t:'resume'});shapes=[];dirty=pinned=false;$('note').value='';paint();
  }
  release(); mode=next;
  document.querySelectorAll('[data-mode]').forEach(b=>b.setAttribute('aria-pressed',b.dataset.mode===mode));
  $('tools').hidden=mode!=='annotate';
  stage.style.cursor=mode==='view'?'grab':mode==='edit'?'default':'crosshair';
  $('hint').textContent={view:'Wheel to zoom · Drag to pan',edit:'Click menus · Drag to orbit · Shift-drag to pan · Wheel to dolly · Ctrl-wheel to zoom',annotate:'Draw on the frozen image · Wheel to zoom · Middle-drag to pan'}[mode];
  if(mode==='annotate'){status('Freezing…');send({t:'freeze',id:shown.id})}
  else show();
  stage.focus();
}
document.querySelectorAll('[data-mode]').forEach(b=>b.onclick=()=>switchMode(b.dataset.mode));
switchMode('view');
function point(e){
  const r=scene.getBoundingClientRect();
  return [(e.clientX-r.left)/r.width,(e.clientY-r.top)/r.height];
}
const inside=p=>p.every(v=>v>=0&&v<=1);
const native=p=>({x:clamp(p[0],0,1)*shown.width,y:clamp(p[1],0,1)*shown.height});
const mods=e=>({alt:e.altKey,shift:e.shiftKey,ctrl:e.ctrlKey});
for(const id of ['plus','minus','fit']){
  $(id).addEventListener('click',()=>stage.focus());
}
stage.oncontextmenu=e=>e.preventDefault();
stage.onpointerdown=e=>{
  if(!shown || drag || !e.isPrimary) return;
  const p=point(e);
  if(!inside(p)) return;
  stage.focus(); stage.setPointerCapture(e.pointerId);
  if(mode==='view'||(mode==='annotate' && e.button===1)){
    drag={type:'pan',x:e.clientX-dx,y:e.clientY-dy};
  }else if(mode==='edit'){
    drag={type:'edit',button:e.button,last:native(p)};
    send({t:'d',b:e.button,...drag.last,...mods(e)});
  }else if(pinned && e.button===0 && shapes.length<128){
    const shape={kind:tool,points:[p,p]};
    shapes.push(shape);drag={type:'draw',shape}; dirty=true;paint();
  }
};
stage.onpointermove=e=>{
  if(!shown || !e.isPrimary) return;
  const p=point(e);
  if(drag?.type==='pan'){dx=e.clientX-drag.x;dy=e.clientY-drag.y;layout()}
  else if(mode==='edit' && (drag || inside(p))){
    const pos=native(p); if(drag) drag.last=pos;
    send({t:'m',...pos,...mods(e)});
  }else if(drag?.type==='draw'){
    const s=drag.shape,q=p.map(v=>clamp(v,0,1));
    if(s.kind==='free'){
      if(s.points.length>=8192){status('Stroke limit reached');return}
      s.points.push(q);
    }else s.points[1]=q;
    paint();
  }
};
stage.onpointerup=e=>{
  if(!drag || !e.isPrimary) return;
  if(drag.type==='edit') send({t:'u',b:drag.button,...native(point(e)),...mods(e)});
  if(drag.type==='draw'){
    stage.onpointermove(e);
    if(drag.shape.points.every(([x,y])=>x===drag.shape.points[0][0] && y===drag.shape.points[0][1])){
      shapes.pop();paint();
    }
  }
  drag=null;
};
stage.onpointercancel=release;
window.addEventListener('blur',release);
stage.onwheel=e=>{
  e.preventDefault();
  const p=point(e);
  if(mode==='edit' && !e.ctrlKey && shown && inside(p))
    send({t:'w',wheel:-Math.sign(e.deltaY),...native(p)});
  else magnify(e.deltaY > 0 ? .8 : 1.25,e);
};
window.onkeydown=e=>{
  if(mode!=='edit'||e.target!==stage||e.metaKey) return;
  e.preventDefault();held.set(e.code,e.key);
  send({t:'k',k:e.key,down:true,...mods(e)});
};
window.onkeyup=e=>{
  if(!held.has(e.code))return;
  send({t:'k',k:held.get(e.code),down:false,...mods(e)});held.delete(e.code);
};
reconnect();
</script></html>)HTML"
