// SPDX-License-Identifier: Apache-2.0
// Run against a disposable loopback review server. Replaces its latest review.
const { chromium } = require('playwright');
const assert = require('node:assert/strict');
const { execFileSync } = require('node:child_process');
const fs = require('node:fs');
const path = require('node:path');
const os = require('node:os');

(async () => {
  const alias=process.env.LUSDVIEW_STREAM_REVIEW_HOST;
  const browser = await chromium.launch({channel:'chrome', headless:true,
    args:alias?['--host-resolver-rules=MAP '+alias+' 127.0.0.1','--no-proxy-server']:[]});
  const dir = fs.mkdtempSync(path.join(os.tmpdir(),'review-'));
  try {
    const url='http://127.0.0.1:'+(process.argv[2] || 8091);
    const file=process.env.LUSDVIEW_STREAM_TOKEN_FILE;
    const token=file ? fs.readFileSync(file,'utf8').trim() : '';
    if(file){
      const guest=await browser.newPage();
      for(const route of ['/', '/comparison.png']){
        const response=await guest.request.get(url+route);
        assert.equal(response.status(),401);
        assert.match(response.headers()['www-authenticate'],/^Bearer /);
        const basic='Basic '+Buffer.from('review:'+token).toString('base64');
        const old=await guest.request.get(url+route,{headers:{Authorization:basic}});
        assert.equal(old.status(),401);
      }
      const denied=await guest.request.get(url+'/',{headers:{Authorization:'Bearer invalid'}});
      assert.equal(denied.status(),401);
      const ok=await guest.request.get(url+'/',{headers:{Authorization:'Bearer '+token}});
      assert.equal(ok.status(),200);
      await guest.route(url+'/probe', route=>route.fulfill({contentType:'text/html',body:'probe'}));
      await guest.goto(url+'/probe');
      const rejected=await guest.evaluate(()=>new Promise(resolve=>{
        const socket=new WebSocket('ws://'+location.host+'/stream');
        socket.onopen=()=>{socket.close();resolve(false)};
        socket.onerror=()=>resolve(true);
        setTimeout(()=>resolve(false),3000);
      }));
      assert(rejected);
      await guest.close();
    }
    const page = await browser.newPage({viewport:{width:1200,height:850}});
    const errors = [], sent = [];
    page.on('pageerror', e => errors.push(String(e)));
    page.on('websocket', socket => socket.on('framesent', f => sent.push(JSON.parse(f.payload))));
    await page.goto(alias ? url.replace('127.0.0.1',alias) : url);
    if(file){
      await page.fill('#token','invalid');
      await page.click('form button');
      await page.getByText('Access denied').waitFor({timeout:3000});
      await page.fill('#token',token);
      await page.click('form button');
    }
    await page.waitForFunction(()=>document.querySelector('#status').textContent.includes('1600'));
    if(file){
      await page.reload();
      await page.waitForFunction(()=>document.querySelector('#status')?.textContent.includes('1600'),null,{timeout:6000});
      // Simulate a transport break without changing the stream or its scene.
      await page.evaluate(()=>ws.close());
      await page.getByText(/Disconnected/).waitFor({timeout:2000});
      await page.waitForFunction(()=>document.querySelector('#status')?.textContent.includes('1600'),null,{timeout:6000});
    }
    if(file && await page.isVisible('#compare')){
      const tabPromise=page.waitForEvent('popup');
      await page.click('#compare');
      const tab=await tabPromise;
      await tab.waitForFunction(()=>document.images[0]?.naturalWidth>0,null,{timeout:5000});
      await tab.close();
    }
    await page.click('#plus');
    assert.match(await page.innerText('#fit'), /125%/);
    await page.mouse.click(600,400);
    assert.equal(sent.length,0);
    await page.click('#fit');
    await page.click('[data-mode=edit]');
    const box = await page.locator('#scene').boundingBox();
    const mouse = page.mouse;
    const move = (x,y)=>mouse.move(box.x+box.width*x/1600,box.y+box.height*y/960);
    await move(15,10);
    await page.waitForTimeout(400);
    await mouse.down(); await mouse.up();
    await page.waitForTimeout(700);
    const click=sent.find(m=>m.t==='d');
    assert(Math.abs(click.x-15)<2 && Math.abs(click.y-10)<2);
    await page.screenshot({path:path.join(dir,'menu.png')});
    await page.keyboard.press('Escape');
    await page.keyboard.press('v');
    await page.waitForTimeout(800);
    assert.deepEqual(sent.filter(m=>m.k==='v').map(m=>m.down),[true,false]);
    await page.click('[data-mode=annotate]');
    await page.getByText('Frame frozen').waitFor({timeout:5000});
    await page.click('#plus');
    const last=sent.length;
    for(const [i,tool] of ['rect','oval','free','line'].entries()){
      await page.click('[data-tool='+tool+']');
      await mouse.move(300+i*170,320);
      await mouse.down();
      await mouse.move(415+i*170,480,{steps:10});
      await mouse.up();
    }
    await page.fill('#note','Check selected regions');
    assert.equal(sent.length,last);
    const frozen=await page.locator('#scene').evaluate(c=>c.toDataURL());
    await page.click('#submit');
    await page.getByText(/Saved #/).waitFor({timeout:5000});
    await page.click('[data-mode=edit]');
    await page.keyboard.press('w');
    await page.waitForFunction(data=>document.querySelector('#scene').toDataURL()!==data,frozen);
    execFileSync('python3',['scripts/lusdview-annotation.py','--port',process.argv[3]||'8082',path.join(dir,'result.png')]);
    const review=JSON.parse(fs.readFileSync(path.join(dir,'result.json')));
    assert.equal(review.note,'Check selected regions');
    assert.deepEqual(review.shapes.map(s=>s.kind),['rect','oval','free','line']);
    const bytes=fs.readFileSync(review.path).toString('base64');
    const saved=await page.evaluate(async b=>{
      const img=new Image();img.src='data:image/png;base64,'+b;await img.decode();
      const c=document.createElement('canvas'); c.width=img.width;c.height=img.height;
      c.getContext('2d').drawImage(img,0,0);return c.toDataURL();
    },bytes);
    assert.equal(saved===frozen,true);
    if(file){
      await page.click('#forget');
      await page.locator('#token').waitFor({timeout:5000});
      assert.equal(await page.evaluate(()=>sessionStorage.getItem('lusdview.bearer')),null);
    }
    assert.deepEqual(errors,[]);
    console.log('PASS',dir);
  } finally { await browser.close(); }
})().catch(e=>{console.error(e);process.exitCode=1});
