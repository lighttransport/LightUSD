import assert from 'node:assert/strict';
import { mkdtemp, readFile, readdir, rm, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { resolve, sep } from 'node:path';
import { fileURLToPath } from 'node:url';
import puppeteer from 'puppeteer';
import { createServer } from 'vite';

const demo = fileURLToPath(new URL('../../demo/', import.meta.url));
const fixtures = process.env.MENAGERIE_MOCK_ROOT;
const productionURL = process.env.MENAGERIE_TEST_URL;
const server = productionURL ? null : await createServer({
  root: demo, configFile: resolve(demo, 'vite.config.js'),
  server: { host: '127.0.0.1', port: 0, hmr: false },
});
await server?.listen();
const base = productionURL || `http://127.0.0.1:${server.httpServer.address().port}/`;
const downloads = await mkdtemp(resolve(tmpdir(), 'menagerie-downloads-'));
let browser;
try {
  browser = await puppeteer.launch({ executablePath: process.env.CHROME_PATH, headless: true,
    args: ['--no-sandbox', '--enable-unsafe-swiftshader'] });
  const page = await browser.newPage();
  const cdp = await page.createCDPSession();
  await cdp.send('Page.setDownloadBehavior', { behavior: 'allow', downloadPath: downloads });
  const errors = [];
  const remoteModelRequests = [];
  page.on('pageerror', error => errors.push(error.message));
  page.on('request', request => {
    if (request.url().startsWith('https://raw.githubusercontent.com/google-deepmind/mujoco_menagerie/') &&
        request.resourceType() !== 'image') remoteModelRequests.push(request.url());
  });
  if (fixtures) {
    await page.setRequestInterception(true);
    page.on('request', async request => {
      const url = new URL(request.url());
      const prefix = '/google-deepmind/mujoco_menagerie/';
      if (url.hostname !== 'raw.githubusercontent.com' || !url.pathname.startsWith(prefix))
        return request.continue();
      const path = resolve(fixtures, decodeURIComponent(url.pathname.slice(prefix.length).split('/').slice(1).join('/')));
      const headers = { 'access-control-allow-origin': '*' };
      try {
        assert.ok(path.startsWith(resolve(fixtures) + sep));
        await request.respond({ status: 200, headers, body: await readFile(path) });
      } catch {
        // The focused fixture set need not include thumbnails for other models.
        await request.respond({ status: request.resourceType() === 'image' ? 204 : 404, headers });
      }
    });
  }
  await page.evaluateOnNewDocument(() => {
    window.sawDownloadProgress = false;
    new MutationObserver(() => {
      const progress = document.querySelector('#model-progress');
      if (progress && !progress.hidden && progress.hasAttribute('value') && progress.value > 0) {
        window.sawDownloadProgress = true;
      }
    }).observe(document, { subtree: true, childList: true, attributes: true,
      attributeFilter: ['value', 'hidden'] });
  });
  await page.goto(new URL('physics-menagerie.html', base).href);
  const status = () => page.$eval('#status', element => element.textContent);
  const until = async (pattern) => {
    await page.waitForFunction(source => new RegExp(source).test(document.querySelector('#status')?.textContent),
      { timeout: 120000 }, pattern + '|^Menagerie load failed|^Conversion failed')
      .catch(async error => { throw new Error(await status(), { cause: error }); });
    assert.match(await status(), new RegExp(pattern));
    console.log(await status());
  };
  await until('^Simulating simple-arm.xml');
  assert.deepEqual(remoteModelRequests, []);
  const playbackButton = () => page.$eval('#menagerie-play', button => ({
    label: button.textContent,
    playing: button.dataset.playing,
    icon: getComputedStyle(button.querySelector('.playback-icon')).clipPath,
  }));
  const pauseButton = await playbackButton();
  assert.equal(pauseButton.label, 'Pause simulation');
  assert.equal(pauseButton.playing, 'true');
  await page.click('#menagerie-play');
  const playButton = await playbackButton();
  assert.equal(playButton.label, 'Play simulation');
  assert.equal(playButton.playing, 'false');
  assert.notEqual(playButton.icon, pauseButton.icon);
  await page.click('#menagerie-play');
  assert.equal(await page.$eval('#model-name', element => element.textContent), 'Simple Arm');
  assert.equal(await page.$eval('#conversion-mode', element => element.disabled), false);
  assert.equal(await page.evaluate(() => window.__viewerStats().visibleRigidCollisions), 0);
  await page.click('#menagerie-collisions');
  assert.ok(await page.evaluate(() => window.__viewerStats().visibleRigidCollisions >= 5));
  await page.click('#menagerie-collisions');
  await page.select('#menagerie-mode', 'ik');
  assert.ok(await page.evaluate(() => {
    const arm = window.__menagerieControls;
    const before = arm.qpos();
    arm.moveBy([0.04, 0, 0]);
    const error = Math.hypot(...arm.target().map((value, i) => value - arm.hand()[i]));
    return error < 0.04 && arm.qpos().some((value, i) => Math.abs(value - before[i]) > 1e-5);
  }));
  const chooseModel = name => page.$eval('#model-search', (input, name) => {
    input.value = name;
    input.dispatchEvent(new Event('input'));
    document.querySelector('#model-list button').click();
  }, name);
  await chooseModel('muscle arm');
  await until('^Simulating muscle-arm.xml');
  const checkMuscleBinding = () => page.evaluate(() => {
    const stats = window.__viewerStats();
    const anchors = ['flexor_origin_marker', 'flexor_insertion_marker'].map(window.__menagerieControls.sourcePoint);
    return !stats.restTendonOverlay && stats.firstTendonEndpoints.length === 2 &&
      stats.firstTendonEndpoints.every((point, i) => point.every((v, axis) => Math.abs(v - anchors[i][axis]) < 1e-6));
  });
  assert.equal(await checkMuscleBinding(), true);
  assert.equal(await page.$eval('#muscle-demo', panel => panel.hidden), false);
  assert.equal(await page.$eval('#muscle-auto', button => button.getAttribute('aria-pressed')), 'true');
  await page.waitForFunction(() => {
    const [flexor, extensor] = window.__viewerStats().muscleBellyRadii;
    return window.__menagerieControls.qpos()[0] < -0.3 && flexor > 1.25 * extensor;
  }, { timeout: 25000 });
  assert.equal(await checkMuscleBinding(), true);
  await page.waitForFunction(() => {
    const [flexor, extensor] = window.__viewerStats().muscleBellyRadii;
    return window.__menagerieControls.qpos()[0] > 0.3 && extensor > 1.25 * flexor;
  }, { timeout: 40000 });
  await page.click('#muscle-flex');
  assert.equal(await page.$eval('#muscle-auto', button => button.getAttribute('aria-pressed')), 'false');
  await page.waitForFunction(() => window.__menagerieControls.qpos()[0] < -1.03, { timeout: 25000 });
  await page.click('#muscle-extend');
  await page.waitForFunction(() => window.__menagerieControls.qpos()[0] > 1.03, { timeout: 25000 });
  await page.click('#muscle-relax');
  await page.waitForFunction(() => document.querySelector('#muscle-flex-activation').value < 0.05 &&
    document.querySelector('#muscle-extend-activation').value < 0.05, { timeout: 25000 });
  assert.equal(await checkMuscleBinding(), true);
  await chooseModel('franka emika panda');
  await until('^Simulating panda.xml');
  if (process.argv.includes('--sensors')) {
    for (const [name, pattern] of [
      ['agility cassie', '^Simulating cassie\\.xml'],
      ['berkeley humanoid', '^Simulating berkeley_humanoid\\.xml'],
    ]) {
      await chooseModel(name);
      await until(pattern);
      await page.waitForFunction(() => {
        const context = document.querySelector('#sensor-preview')?.getContext('2d');
        return context?.getImageData(0, 0, 1, 1).data[3] === 255;
      });
      for (const fit of [false, true]) {
        const stats = await page.evaluate(fit => {
          if (fit) window.__fitView();
          return window.__viewerStats();
        }, fit);
        assert.ok(stats.sensorPreviewCameras > 0, name);
        assert.ok(stats.sensorGuideDepth > 0 && stats.sensorGuideDepth <= 0.26, name);
        assert.equal(stats.sensorPreviewFar, 50, name);
        assert.ok(stats.viewDistance < 20, `${name} fit distance ${stats.viewDistance}`);
      }
      await page.click('#menagerie-play');
      const pose = () => page.evaluate(() => window.__menagerieControls.sensorPose());
      for (const label of ['imu (site)', 'track (camera)']) {
        const value = await page.$eval('#menagerie-sensor', (picker, label) =>
          Array.from(picker.options).find(option => option.textContent === label)?.value, label);
        assert.ok(value, `${name} should expose ${label}`);
        await page.select('#menagerie-sensor', value);
        await page.click('#menagerie-reset');
        const before = await pose();
        const joints = await page.evaluate(() => window.__menagerieControls.qpos());
        await page.select('#menagerie-mode', 'sensor-translate');
        await page.evaluate(() => window.__menagerieControls.moveBy([0.06, 0.02, -0.03]));
        const translated = await pose();
        assert.ok(translated.position.every((v, i) => Math.abs(v - before.position[i] - [0.06, 0.02, -0.03][i]) < 1e-7));
        await page.select('#menagerie-mode', 'sensor-rotate');
        await page.evaluate(() => window.__menagerieControls.rotateSensorBy(0.4));
        const rotated = await pose();
        assert.ok(Math.abs(rotated.rotation.reduce((dot, v, i) => dot + v * translated.rotation[i], 0)) < 0.99);
        assert.ok(rotated.position.every((v, i) => Math.abs(v - translated.position[i]) < 1e-7));
        assert.deepEqual(await page.evaluate(() => window.__menagerieControls.qpos()), joints);
        await page.click('#menagerie-reset');
        const reset = await pose();
        assert.ok(reset.position.every((v, i) => Math.abs(v - before.position[i]) < 1e-7));
        assert.ok(Math.abs(reset.rotation.reduce((dot, v, i) => dot + v * before.rotation[i], 0)) > 0.9999);
      }
      if (name === 'agility cassie') {
        // The tracking camera is already selected. Drag one of the visible
        // axis handles through the normal pointer event path.
        await page.select('#menagerie-mode', 'sensor-translate');
        const before = await pose();
        const { pivot } = await page.evaluate(() => window.__menagerieControls.sensorGizmoScreen());
        let handle;
        for (let i = 0; i < 16 && !handle; i++) {
          const angle = i * Math.PI / 8;
          const offset = [Math.cos(angle), Math.sin(angle)];
          const start = pivot.map((v, axis) => v + 40 * offset[axis]);
          await page.mouse.move(...start);
          const { axis } = await page.evaluate(() => window.__menagerieControls.sensorGizmoScreen());
          if (['X', 'Y', 'Z'].includes(axis)) handle = { start, offset };
        }
        assert.ok(handle, 'the translated camera must have a pickable gizmo axis');
        await page.mouse.down();
        await page.mouse.move(...handle.start.map((v, axis) => v + 25 * handle.offset[axis]), { steps: 5 });
        await page.mouse.up();
        const moved = await pose();
        assert.ok(Math.hypot(...moved.position.map((v, i) => v - before.position[i])) > 0.01);
      }
    }
    assert.deepEqual(errors, []);
    console.log('PASS Agility Cassie and Berkeley Humanoid sensor framing and manipulation');
  } else if (process.argv.includes('--advanced')) {
    await page.click('#menagerie-actuation summary');
    const pandaActuator = await page.$eval('#tendon-actuator', select => select.options[1].value);
    await page.select('#tendon-actuator', pandaActuator);
    assert.deepEqual(await page.$eval('#actuator-slider', input => [input.min, input.max]), ['0', '255']);
    assert.equal(await page.$eval('#actuator-control-label', element => element.textContent), 'Control');
    assert.equal(await page.evaluate(() => window.__viewerStats().highlightedTendonSegments), 0);
    const select = async (model, status) => {
      await page.evaluate(name => {
        const search = document.querySelector('#model-search');
        search.value = name;
        search.dispatchEvent(new Event('input'));
        document.querySelector('#model-list button').click();
      }, model);
      await until(status);
    };
    await select('shadow dexee', '^Simulating shadow_dexee.xml');
    await page.waitForFunction(() => parseFloat(document.querySelector('#simulation-time').textContent) > 0.1);
    await select('ms human 700', '^Simulating MS-Human-700-Locomotion.xml');
    const initial = await page.evaluate(() => window.__viewerStats());
    assert.ok(initial.liveTendonSegments > 0, 'MS Human 700 must display live tendon segments');
    assert.equal(initial.restTendonOverlay, false, 'Physics should display only the live muscle overlay');
    assert.ok(initial.liveTendonSample.length > 0);
    await page.waitForFunction(before => window.__viewerStats().liveTendonSample
      .some((value, index) => Math.abs(value - before[index]) > 0.001),
    { timeout: 30000 }, initial.liveTendonSample);
    await page.click('#menagerie-play');
    await page.click('#menagerie-reset');
    await page.click('#menagerie-actuation summary');
    const actuator = await page.$eval('#tendon-actuator', select => ({
      id: select.options[1].value, label: select.options[1].textContent,
    }));
    await page.$eval('#actuator-search', (input, label) => {
      input.value = label;
      input.dispatchEvent(new Event('input'));
    }, actuator.label);
    assert.equal(await page.$eval('#tendon-actuator', select => select.options.length), 2);
    await page.select('#tendon-actuator', actuator.id);
    assert.ok(await page.evaluate(() => window.__viewerStats().highlightedTendonSegments > 0));
    assert.equal(await page.$eval('#actuator-control-label', element => element.textContent), 'Excitation');
    const initialForce = await page.$eval('#actuator-force', element => Number(element.textContent));
    const initialLength = await page.$eval('#tendon-length', element => Number(element.textContent));
    const initialControl = await page.$eval('#actuator-slider', input => {
      const initial = input.value;
      input.value = input.max;
      input.dispatchEvent(new Event('input'));
      return initial;
    });
    assert.ok(initialLength > 0 && Number.isFinite(initialForce));
    await page.click('#menagerie-play');
    await page.waitForFunction(force => Math.abs(Number(document.querySelector('#actuator-force').textContent) - force) > 0.01,
      { timeout: 30000 }, initialForce);
    await page.click('#menagerie-play');
    await page.click('#menagerie-reset');
    assert.equal(await page.$eval('#actuator-slider', input => input.value), initialControl);
    assert.equal(await page.$eval('#actuator-force', element => Number(element.textContent)), initialForce);
    await page.select('#tendon-actuator', '');
    assert.equal(await page.evaluate(() => window.__viewerStats().highlightedTendonSegments), 0);
    await page.click('#conversion-mode');
    await page.waitForFunction(() => !document.querySelector('#convertToUSD').disabled);
    await page.click('#convertToUSD');
    await until('^Converted MJCF to');
    const diagnostics = await page.$eval('#diagnostics-content', element => element.textContent);
    assert.doesNotMatch(diagnostics, /wrap geom .*was not exported|transmission target was not exported/);
    assert.deepEqual(errors, []);
    console.log('PASS Shadow Dexee PID and MS Human 700 tendon actuation');
  } else {
    assert.equal(await page.evaluate(() => window.sawDownloadProgress), true);
    assert.equal(await page.$eval('#model-progress', element => element.hidden), true);
    assert.match(await page.$eval('#base-info', element => element.textContent), /Fixed base/);
    assert.equal(await page.$eval('#menagerie-ground', input => input.dataset.source), 'authored');
    assert.equal(await page.$eval('#menagerie-gravity', input => input.checked), true);
    await page.waitForFunction(() => parseFloat(document.querySelector('#simulation-time').textContent) > 0);
    await page.click('#menagerie-play');
    await page.click('#menagerie-reset');
    await page.select('#menagerie-mode', 'ik');
    assert.ok(await page.evaluate(() => {
      const c = window.__menagerieControls;
      const before = c.qpos();
      c.moveBy([0.04, 0, 0]);
      return c.qpos().some((v, i) => Math.abs(v - before[i]) > 1e-5);
    }));
    await page.select('#menagerie-mode', 'base');
    assert.ok(await page.evaluate(() => {
      const c = window.__menagerieControls;
      const before = c.base();
      c.moveBy([0.1, 0.2, 0]);
      return Math.abs(c.base()[0] - before[0] - 0.1) < 1e-5 &&
        Math.abs(c.base()[2] - before[2] - 0.2) < 1e-5;
    }));
    const liftedHeight = await page.evaluate(() => window.__menagerieControls.base()[2]);
    await page.click('#menagerie-play');
    await page.waitForFunction(() => parseFloat(document.querySelector('#simulation-time').textContent) > 0.1);
    assert.ok(await page.evaluate(height => Math.abs(window.__menagerieControls.base()[2] - height) < 1e-5, liftedHeight));
    await page.click('#conversion-mode');
    await page.waitForFunction(() => !document.querySelector('#convertToUSD').disabled);
    await page.click('#convertToUSD');
    await until('^Converted MJCF to');
    assert.ok(await page.evaluate(() => window.__viewerStats().usdVisibleMeshes > 0));
    const downloaded = async extension => {
      for (let attempt = 0; attempt < 120; attempt++) {
        const file = (await readdir(downloads)).find(name => name.endsWith(extension));
        if (file) return resolve(downloads, file);
        await new Promise(resolve => setTimeout(resolve, 250));
      }
      throw new Error(`No ${extension} download`);
    };
    await page.click('#exportUSDC');
    const usdc = await downloaded('.usdc');
    assert.equal((await readFile(usdc)).subarray(0, 8).toString(), 'PXR-USDC');
    await (await page.$('#usdInput')).uploadFile(usdc);
    await page.waitForFunction(() => !document.querySelector('#convertToSource').disabled);
    await page.click('#convertToSource');
    await until('^Converted USD to');
    await page.click('#exportSource');
    assert.match(await readFile(await downloaded('.xml'), 'utf8'), /<mujoco[\s>]/);
    const stackedJoints = resolve(downloads, 'stacked-joints.xml');
    await writeFile(stackedJoints, '<mujoco><worldbody><body name="base"><body name="child" pos="0 0 1">' +
      '<joint name="twist"/><joint name="slide" type="slide" axis="1 0 0"/>' +
      '<geom type="sphere" size="0.1"/></body></body></worldbody></mujoco>');
    await (await page.$('#urdfInput')).uploadFile(stackedJoints);
    await until('^Loaded MJCF stacked-joints.xml');
    await page.click('#convertToUSD');
    await until('^Converted MJCF to');
    assert.equal(await page.$eval('#menagerie-diagnostics', element => element.hidden), false);
    assert.match(await page.$eval('#diagnostics-content', element => element.textContent), /keeps only the first/);
    await page.click('#physics-mode');
    await until('^Paused panda.xml');
    await page.evaluate(() => {
      const search = document.querySelector('#model-search');
      for (const name of ['unitree go1', 'franka emika panda', 'unitree go1']) {
        search.value = name;
        search.dispatchEvent(new Event('input'));
        document.querySelector('#model-list button').click();
      }
    });
    await until('^Simulating go1.xml');
    assert.equal(await page.$eval('#base-info', element => element.hidden), true);
    await page.select('#menagerie-mode', 'base');
    assert.match(await page.$eval('#base-info', element => element.textContent), /Press Play/);
    await page.click('#menagerie-play');
    assert.equal(await page.$eval('#menagerie-mode option[value="ik"]', option => option.disabled), true);
    assert.ok(await page.evaluate(() => window.__viewerStats().sourceVisibleMeshes > 0));
    assert.equal(await page.$eval('#menagerie-ground', input => input.dataset.source), 'authored');
    await page.waitForFunction(() => {
      const sim = window.__menagerieControls;
      return parseFloat(document.querySelector('#simulation-time').textContent) > 0.3 &&
        sim.contacts() > 0 && sim.base()[2] > -0.1;
    }, { timeout: 20000 });
    await page.click('#menagerie-ground');
    await page.waitForFunction(() => {
      const input = document.querySelector('#menagerie-ground');
      return !input.disabled && input.dataset.source === 'off';
    });
    await page.waitForFunction(() => window.__menagerieControls.base()[2] < -0.3, { timeout: 15000 });
    await page.click('#menagerie-gravity');
    await page.click('#menagerie-reset');
    await page.waitForFunction(() => parseFloat(document.querySelector('#simulation-time').textContent) > 0.3);
    assert.ok(await page.evaluate(() => window.__menagerieControls.base()[2] > -0.3));
    if (!productionURL) {
      const fallback = await page.evaluate(async () => {
        const { preparePhysicsScene } = await import('/src/menagerie-ground.js');
        const file = new File(['<mujoco><worldbody><body name="robot"/></worldbody></mujoco>'], 'robot.xml');
        Object.defineProperty(file, 'webkitRelativePath', { value: 'fixture/robot.xml' });
        const scene = await preparePhysicsScene({ root: file, files: [file] }, true);
        return [scene.ground, await scene.root.text(), await file.text()];
      });
      assert.equal(fallback[0], 'fallback');
      assert.match(fallback[1], /<geom[^>]+type="plane"/);
      assert.doesNotMatch(fallback[2], /type="plane"/);
    }
    await page.click('#menagerie-play');
    await page.click('#menagerie-ground');
    await page.waitForFunction(() => document.querySelector('#menagerie-ground').dataset.source === 'authored');
    await page.click('#menagerie-gravity');
    const choosePreset = name => page.$eval('#model-search', (input, name) => {
      input.value = name;
      input.dispatchEvent(new Event('input'));
      document.querySelector('#model-list button').click();
    }, name);
    await choosePreset('pinned cloth');
    await until('^Paused pinned-cloth.xml');
    assert.equal(await page.$eval('#conversion-mode', button => button.disabled), true);
    const cloth = await page.evaluate(() => window.__viewerStats().flexSurfaces);
    assert.equal(cloth.length, 1);
    assert.equal(cloth[0].positions.length, 49 * 3);
    assert.equal(cloth[0].triangles, 72);
    const initial = cloth[0].positions;
    await page.click('#menagerie-play');
    await page.waitForFunction(z => window.__viewerStats().flexSurfaces[0].positions.at(-1) < z - 0.08,
      { timeout: 20000 }, initial.at(-1));
    await page.click('#menagerie-play');
    const sagged = await page.evaluate(() => window.__viewerStats().flexSurfaces[0].positions);
    assert.deepEqual(sagged.slice(0, 7 * 3), initial.slice(0, 7 * 3));
    await page.click('#menagerie-reset');
    assert.deepEqual(await page.evaluate(() => window.__viewerStats().flexSurfaces[0].positions), initial);
    await page.click('#menagerie-gravity');
    await page.$eval('#menagerie-wind', input => {
      input.value = '-6';
      input.dispatchEvent(new Event('input'));
    });
    assert.equal(await page.$eval('#menagerie-wind-speed', element => element.textContent), '-6 m/s');
    await page.click('#menagerie-play');
    await page.waitForFunction(x => window.__viewerStats().flexSurfaces[0].positions.at(-3) < x - 0.004,
      { timeout: 25000 }, initial.at(-3));
    await page.click('#menagerie-play');
    await page.$eval('#menagerie-wind', input => {
      input.value = '0';
      input.dispatchEvent(new Event('input'));
    });
    await page.click('#menagerie-reset');

    const grabPoint = await page.evaluate(() => {
      const points = [38, 45, 46].map(window.__menagerieControls.flexVertexScreen);
      return [0, 1].map(axis => points.reduce((sum, point) => sum + point[axis], 0) / points.length);
    });
    await page.mouse.move(...grabPoint);
    await page.mouse.down();
    assert.equal(await page.$eval('#menagerie-viewport canvas', canvas => canvas.style.cursor), 'grabbing');
    await page.mouse.move(grabPoint[0] + 35, grabPoint[1] - 45, { steps: 5 });
    await page.waitForFunction(before => window.__viewerStats().flexSurfaces[0].positions
      .some((value, index) => index >= 21 && Math.abs(value - before[index]) > 0.025),
      { timeout: 25000 }, initial);
    await page.mouse.up();
    assert.equal(await page.$eval('#menagerie-viewport canvas', canvas => canvas.style.cursor), '');
    const dragged = await page.evaluate(() => window.__viewerStats().flexSurfaces[0].positions);
    assert.deepEqual(dragged.slice(0, 7 * 3), initial.slice(0, 7 * 3));

    await page.click('#menagerie-gravity');
    await choosePreset('soft block');
    await until('^Paused soft-block.xml');
    const [block] = await page.evaluate(() => window.__viewerStats().flexSurfaces);
    assert.equal(block.positions.length, 27 * 3);
    assert.equal(block.triangles, 48);
    assert.equal(block.normals.length, 54 * 3);
    const directions = new Set();
    for (let i = 0; i < block.normals.length; i += 3) {
      directions.add(block.normals.slice(i, i + 3).map(value => Math.round(1000 * value)).join(','));
    }
    assert.equal(directions.size, 6, 'the block should have distinct normals for each face at rest');
    assert.equal(block.visibleCollisionEdges, 0);
    await page.click('#menagerie-collisions');
    assert.ok(await page.evaluate(() => window.__viewerStats().flexSurfaces[0].visibleCollisionEdges > 0));
    await page.click('#menagerie-collisions');
    assert.equal(await page.evaluate(() => window.__viewerStats().flexSurfaces[0].visibleCollisionEdges), 0);
    await page.click('#menagerie-play');
    await page.waitForFunction(rest => {
      const pos = window.__viewerStats().flexSurfaces[0].positions;
      const length = (p, a, b) => Math.hypot(
        p[3 * a] - p[3 * b], p[3 * a + 1] - p[3 * b + 1], p[3 * a + 2] - p[3 * b + 2],
      );
      return window.__menagerieControls.contacts() > 0 &&
        [[0, 2], [6, 8], [18, 20], [24, 26]].some(([a, b]) => Math.abs(length(pos, a, b) - length(rest, a, b)) > 0.012);
    }, { timeout: 25000 }, block.positions);
    await page.click('#menagerie-play');
    await page.click('#menagerie-reset');
    assert.deepEqual(await page.evaluate(() => window.__viewerStats().flexSurfaces[0].positions), block.positions);

    await page.click('#menagerie-gravity');
    const blockGrab = await page.evaluate(() => window.__menagerieControls.flexVertexScreen(14));
    await page.mouse.move(...blockGrab);
    await page.mouse.down();
    assert.equal(await page.$eval('#menagerie-viewport canvas', canvas => canvas.style.cursor), 'grabbing');
    await page.mouse.move(blockGrab[0] + 35, blockGrab[1] - 45, { steps: 5 });
    await page.waitForFunction(rest => window.__viewerStats().flexSurfaces[0].positions
      .some((value, index) => Math.abs(value - rest[index]) > 0.025),
      { timeout: 25000 }, block.positions);
    await page.mouse.up();
    assert.equal(await page.$eval('#menagerie-viewport canvas', canvas => canvas.style.cursor), '');
    assert.deepEqual(errors, []);
    console.log('PASS Menagerie physics, conversion, pinned cloth, and soft block');
  }
} finally {
  await browser?.close();
  await server?.close();
  await rm(downloads, { recursive: true, force: true });
}
