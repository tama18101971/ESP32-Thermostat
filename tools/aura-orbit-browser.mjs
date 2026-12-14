import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import { createServer } from 'node:http';
import { mkdir, mkdtemp, readFile, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { once } from 'node:events';
import { checkFocus } from './aura-orbit-focus-browser.mjs';
import { checkGraphScale } from './aura-orbit-graph-scale-browser.mjs';
import { checkGraphModes } from './aura-orbit-graph-modes-browser.mjs';
import { checkFavicon } from './aura-orbit-favicon-browser.mjs';
import { checkDetailsSchedule } from './aura-orbit-details-schedule-browser.mjs';
import { checkWinter } from './aura-orbit-winter-browser.mjs';

const root = fileURLToPath(new URL('../', import.meta.url));
const handoff = join(root, 'docs/aura-orbit-handoff');
const demo = process.argv.includes('--demo');
const graphScale = process.argv.includes('--graph-scale');
const graphModes = process.argv.includes('--graph-modes');
const favicon = process.argv.includes('--favicon');
const detailsSchedule = process.argv.includes('--details-schedule');
const winter = process.argv.includes('--winter');
const flashDiagnostics = process.argv.includes('--flash-diagnostics');
const graphWork = join(root, 'work/aura-orbit-y-scale');
const modesWork = join(root, 'work/aura-orbit-graph-modes');
const out = process.env.AURA_BROWSER_OUT || (flashDiagnostics ? join(root, 'work/flash-diagnostics') :
  favicon ? join(root, 'work/aura-orbit-favicon') :
  winter ? join(root, 'work/aura-winter') :
  detailsSchedule ? join(root, 'work/aura-orbit-details-schedule') :
  graphModes ? join(modesWork, 'screens') :
  graphScale ? join(graphWork, 'screens') : join(root, 'work/aura-orbit-focus-screens'));
const currentAssets = join(root, 'data32');
let assetDir = currentAssets;
const readJSON = async path => JSON.parse(await readFile(path, 'utf8'));
const sample = name => readJSON(join(handoff, 'audit/mock-data', name + '.json'));
const archived = name => readJSON(join(handoff, 'audit/live-device-audit/snapshots', name + '.json'));
const clean = await archived('status');
const wsArchive = (await readFile(join(handoff, 'audit/live-device-audit/websocket/telemetry.jsonl'), 'utf8'))
  .trim().split(/\r?\n/).map(line => JSON.parse(line).message).filter(message => Number.isInteger(message?.seq));
let status = structuredClone(clean);
const settings = await archived('settings'), wifi = await archived('wifi'), mqtt = await archived('mqtt');
const ds = await archived('sensors'), ble = await archived('ble');
const graphs = { '/api/graph': await archived('graph'), '/api/graph/history': await archived('graph-history') };
// The archived firmware predates the relayUsage fields.
graphs['/api/graph'].relayUsage = { onMinutes: 36, offMinutes: 79 };
if (demo || winter) {
  Object.assign(wifi, { ssid: 'Home Network', mdns: 'thermostat', ip: '192.168.1.20',
    mac: 'AA:BB:CC:00:11:22', mdnsUrl: 'thermostat.local' });
  const active = ble.devices.find(device => device.act);
  if (active) active.name = 'Гостиная';
}
const graphArchives = structuredClone(graphs);
const poison = '<img src=x onerror=window.injection=1>';
let lock = false, reject = false, down = false, blockStatus = false, blockBle = false;
const sideEffects = [];
const calls = [];
const iconRequests = [];
const key = '0123456789abcdef';
const assets = /^\/(?:index\.html|style\.css|app\.js|climate\.js|schedule\.js|graph\.js|history\.js|sensors\.js|system\.js)$/;
let wifiPolls = 0;
const fixture = {
  '/api/history': await archived('history'), '/api/schedule': await archived('schedule'),
  '/api/export': await archived('export'), '/api/sensors': ds, '/api/ble': ble,
  '/api/settings': settings, '/api/wifi': wifi, '/api/mqtt': mqtt,
};
const server = createServer(async (request, response) => {
  const path = new URL(request.url, 'http://127.0.0.1').pathname;
  const send = (body, code = 200, type = 'application/json', headers = {}) => {
    response.writeHead(code, { 'Content-Type': type + '; charset=utf-8', ...headers });
    response.end(type === 'application/json' ? JSON.stringify(body) : body);
  };
  try {
    if (path === '/favicon.ico' || path === '/favicon.svg') {
      if (!favicon && assetDir !== currentAssets) return send('', 204, 'text/plain');
      const type = path.endsWith('.ico') ? 'image/x-icon' : 'image/svg+xml';
      iconRequests.push(path);
      return send(await readFile(join(currentAssets, path)), 200, type);
    }
    if (demo && (request.method !== 'GET' || path === '/update')) return send({ error: 'read-only demo' }, 405);
    if (demo && (path === '/' || path === '/index.html')) {
      // The fixture only emulates HTTP. Never open a socket to another service on port 81.
      const html = await readFile(join(currentAssets, 'index.html'), 'utf8');
      return send(html.replace('</head>', '<script>window.WebSocket = undefined;</script></head>')
        .replace('<div class="tools">', '<div class="tools"><small>Демо</small>'), 200, 'text/html',
        { 'Content-Security-Policy': "default-src 'self'; connect-src 'self'; script-src 'self' 'unsafe-inline'; style-src 'self' 'unsafe-inline'; img-src 'self' data:; form-action 'none'" });
    }
    if (path === '/focus-demo') return send(await readFile(join(root, 'tools/aura-orbit-focus-demo.html')), 200, 'text/html');
    if (path === '/focus-preview') {
      const html = await readFile(join(root, 'data32/index.html'), 'utf8');
      return send(html.replace('</head>', '<script>window.WebSocket=undefined;parent.attachFocusDemo?.(window)</script>\n</head>'), 200, 'text/html');
    }
    if (path === '/reference') return send(await readFile(join(handoff, 'design/Aura-Orbit-5.3.html')), 200, 'text/html');
    if (favicon && path === '/favicon-fallback') {
      const html = await readFile(join(currentAssets, 'index.html'), 'utf8');
      return send(html.replace(/data:image\/svg\+xml,[^"]+/, 'data:image/svg+xml,invalid'), 200, 'text/html');
    }
    if (path === '/' || (favicon && /^\/favicon-(live|static)$/.test(path)) ||
        (graphScale && path.startsWith('/graph-scale-')) ||
        (graphModes && path.startsWith('/graph-modes-')) || assets.test(path)) {
      const asset = assets.test(path) ? path : '/index.html';
      const type = ({ html: 'text/html', js: 'application/javascript', css: 'text/css' })[asset.split('.').at(-1)];
      return send(await readFile(join(assetDir, asset + '.gz')), 200, type, { 'Content-Encoding': 'gzip' });
    }
    calls.push([request.method, path]);
    if (down) return request.socket.destroy();
    if (path === '/update' || request.method !== 'GET') {
      if (request.headers['x-auth-token'] !== key || reject) return send({ error: 'unauthorized' }, 401);
      sideEffects.push(path);
      if (path === '/update') {
        lock = true;
        return send("<form></form><script>window.injection=1;f.dataset.platform='esp32';f.dataset.fssize='917504';f.dataset.upload='raw';</script>", 200, 'text/html');
      }
      if (path === '/api/update/confirm') {
        lock = false;
        return send({ ok: true, relayRestored: true });
      }
      if (request.method === 'PUT') {
        let body = '';
        for await (const chunk of request) body += chunk;
        const payload = JSON.parse(body);
        if (path === '/api/settings') {
          if (['ssid', 'hostname', 'staChannel', 'password'].some(key => key in payload)) {
            if ('password' in payload) assert.equal(payload.password, 'test-only');
            wifi.attempt = (wifi.attempt || 0) + 1;
            if (payload.ssid === 'Offline') wifi.wifiError = 'timeout';
            else if ('ssid' in payload) wifi.ssid = payload.ssid;
            if ('hostname' in payload) wifi.mdns = payload.hostname;
          } else {
            Object.assign(settings, payload);
            if ('setpoint' in payload) {
              status.setpoint = status.schedule.manualSetpoint = payload.setpoint;
              if (status.schedule.state !== 'active') status.schedule.activeSetpoint = payload.setpoint;
            }
            if ('autoMode' in payload) status.autoMode = payload.autoMode;
          }
        } else if (path === '/api/schedule') {
          fixture[path].enabled = payload.enabled;
          fixture[path].points = payload.minutes.map((minute, i) => ({ minute, setpoint: Math.round(payload.setpoints[i] * 100) }));
        } else if (path === '/api/mqtt') {
          assert.ok(!Object.hasOwn(payload, 'password'));
          Object.assign(mqtt, payload);
        } else if (path === '/api/ble/name') {
          const item = ble.devices.find(device => device.mac === payload.mac);
          if (!item) return send({ ok: false }, 404);
          item.name = payload.name;
        } else if (path === '/api/ble/source') {
          ble.preferred = { kind: payload.source, mac: payload.mac };
        }
        return send({ ok: true, accepted: true });
      }
      if (path === '/api/reboot' || path === '/api/factory-reset') {
        status.system.uptimeSeconds = 1;
        return send({ ok: true, pending: true }, 202);
      }
      if (path === '/api/ap/enable') return send({ ok: true, apSsid: 'Test AP', apIp: '192.168.4.1', apPassword: 'mock-only-pass' });
      if (path === '/api/wifi/scan') return send(await sample('wifi-scan-started'), 202);
      return send({ accepted: true });
    }
    if (path === '/api/wifi/scan') {
      if (request.headers['x-auth-token'] !== key || request.url !== '/api/wifi/scan?status=1') return send({}, 403);
      if (++wifiPolls === 1) return send({ scanning: true }, 202);
      return send({ networks: [
        { ssid: 'Guest', secure: 0, rssi: -81 },
        { ssid: wifi.ssid, secure: 1, rssi: -41 },
        { ssid: 'Fixture LAN', secure: 1, rssi: -61, channel: 8 },
      ] });
    }
    if (path === '/api/status') return blockStatus ? send({}, 503) : send({ ...status, otaLocked: lock });
    if (path === '/api/ble' && blockBle) return send({}, 503);
    if (path in fixture) return send(fixture[path]);
    if (path in graphs) return send(graphs[path]);
    return send({}, 404);
  } catch {
    send({}, 500);
  }
});
server.listen(demo ? Number(process.env.AURA_DEMO_PORT || 8785) : 0, '127.0.0.1');
await once(server, 'listening');
const base = 'http://127.0.0.1:' + server.address().port;
if (demo) {
  console.log('Aura 6 · локальный просмотр ' + base + '/');
  console.log('Сценарии прибора ' + base + '/focus-demo');
  await once(server, 'close');
  process.exit(0);
}
const profile = await mkdtemp(join(tmpdir(), 'aura-edge-'));
const edge = process.env.AURA_EDGE || join(process.env['ProgramFiles(x86)'] || '', 'Microsoft/Edge/Application/msedge.exe');
const edgeFlags = /msedge\.exe$/i.test(edge) ? ['--edge-skip-compat-layer-relaunch'] : [];
const launchBrowser = () => spawn(edge, [
  '--headless=new', '--disable-gpu', '--no-first-run', '--no-default-browser-check', '--disable-background-networking',
  ...edgeFlags, '--remote-debugging-port=0', '--user-data-dir=' + profile, 'about:blank',
], { stdio: 'ignore', windowsHide: true });
let browser = launchBrowser();
const pause = ms => new Promise(resolve => setTimeout(resolve, ms));
const poll = async (action, label, rounds = 160) => {
  let last;
  for (let i = 0; i < rounds; i++) {
    try { if (await action()) return; } catch (error) { last = error; }
    await pause(50);
  }
  throw new Error('Timed out: ' + label + (last ? ' · ' + last.message : ''));
};

let ws;
try {
  let debug;
  async function findDebugger() {
    await poll(async () => {
      const port = (await readFile(join(profile, 'DevToolsActivePort'), 'utf8')).split(/\s+/)[0];
      const endpoint = 'http://127.0.0.1:' + port;
      if (!(await fetch(endpoint + '/json/version')).ok) return false;
      debug = endpoint;
      return true;
    }, 'browser DevTools endpoint');
  }
  await findDebugger();
  const pending = new Map(), errors = [];
  let lastId = 0;
  function onMessage(event) {
    const message = JSON.parse(event.data);
    if (message.method === 'Runtime.exceptionThrown') errors.push(message.params.exceptionDetails.exception?.description || message.params.exceptionDetails.text);
    const command = pending.get(message.id);
    if (command) {
      pending.delete(message.id);
      if (message.error) command.reject(new Error(message.error.message));
      else command.resolve(message.result);
    }
  }
  async function connectTab(id) {
    const targets = await (await fetch(debug + '/json/list')).json();
    ws = new WebSocket(targets.find(target => id ? target.id === id : target.type === 'page').webSocketDebuggerUrl);
    await once(ws, 'open');
    ws.addEventListener('message', onMessage);
  }
  await connectTab();
  function cdp(method, params = {}) {
    return new Promise((resolve, reject) => {
      const id = ++lastId;
      pending.set(id, { resolve, reject });
      ws.send(JSON.stringify({ id, method, params }));
    });
  }
  async function js(expression) {
    const reply = await cdp('Runtime.evaluate', { expression, returnByValue: true, awaitPromise: true });
    if (reply.exceptionDetails) throw new Error(reply.exceptionDetails.exception?.description || reply.exceptionDetails.text);
    return reply.result.value;
  }
  const click = selector => js(`document.querySelector(${JSON.stringify(selector)}).click()`);
  const waitFor = (expr, note = expr, rounds) => poll(() => js(expr), note, rounds);
  const enter = (selector, value) => js(`(() => {
    const element = document.querySelector(${JSON.stringify(selector)});
    element.value = ${JSON.stringify(value)};
    element.dispatchEvent(new Event('input', { bubbles: true }));
  })()`);
  const confirmedSave = () => waitFor('document.querySelector("#pageNotice").textContent.includes("значения сверены")');
  const viewport = (width, height) => cdp('Emulation.setDeviceMetricsOverride', { width, height, deviceScaleFactor: 1, mobile: width < 681 });
  const shot = async (name, selector) => {
    const clip = selector && await js(`(() => {
      const { x, y, width, height } = document.querySelector(${JSON.stringify(selector)}).getBoundingClientRect();
      return { x: x + scrollX - 12, y: y + scrollY, width: width + 24, height, scale: 1 };
    })()`);
    const png = await cdp('Page.captureScreenshot', { format: 'png', fromSurface: true,
      ...(clip && { clip, captureBeyondViewport: true }) });
    await writeFile(join(out, name + '.png'), Buffer.from(png.data, 'base64'));
  };
  async function visit(path) {
    await cdp('Page.navigate', { url: base + path });
    await waitFor(`document.readyState === 'complete' && location.pathname === ${JSON.stringify(path)}`);
  }
  async function openPage(page, small) {
    if (!small && ['wifi', 'ota'].includes(page)) {
      await click('#nav5 [data-page5=system]');
      await click('#page5 [data-page5=' + page + ']');
    } else if (small && ['history', 'sensors', 'system', 'wifi', 'ota'].includes(page)) {
      await click('#morebtn5');
      await click('#more5 [data-page5=' + page + ']');
    } else await click('#nav5 [data-page5=' + page + ']');
  }
  const pageChecks = {
    home: '#reading .unit', climate: '#climateForm', graph: '#chartcursor5', schedule: '#scheduleForm',
    history: '.cycle5', sensors: '[id^=wired_]', system: '#clockForm',
  };
  const layouts = [[1440, 900], [715, 1253], [390, 844], [320, 844]];
  await mkdir(out, { recursive: true });
  async function instrumentTab() {
    await cdp('Runtime.enable');
    await cdp('Page.enable');
    await cdp('Page.addScriptToEvaluateOnNewDocument', {
      source: `window.mockSockets = [];
      const focusRequests = window.focusRequests = { active: new Set(), peak: 0, frames: 0 };
      const requestFrame = window.requestAnimationFrame.bind(window), cancelFrame = window.cancelAnimationFrame.bind(window);
      window.requestAnimationFrame = callback => {
        const id = requestFrame(time => {
          focusRequests.active.delete(id);
          focusRequests.frames++;
          callback(time);
        });
        focusRequests.active.add(id);
        focusRequests.peak = Math.max(focusRequests.peak, focusRequests.active.size);
        return id;
      };
      window.cancelAnimationFrame = id => {
        focusRequests.active.delete(id);
        cancelFrame(id);
      };
      window.WebSocket = class {
        constructor(url) { this.url = url; window.mockSockets.push(this); }
        emit(data) { this.onmessage?.({data:JSON.stringify(data)}); }
        close() { this.onclose?.(); }
      };`,
    });
  }
  await instrumentTab();

  async function reopenTab() {
    const { targetInfos } = await cdp('Target.getTargets');
    const old = targetInfos.find(target => target.type === 'page').targetId;
    const next = await cdp('Target.createTarget', { url: 'about:blank' });
    await cdp('Target.closeTarget', { targetId: old });
    ws.close();
    await connectTab(next.targetId);
    await instrumentTab();
    await visit('/');
  }

  async function closeBrowser() {
    const { webSocketDebuggerUrl } = await (await fetch(debug + '/json/version')).json();
    const browserSocket = new WebSocket(webSocketDebuggerUrl);
    await once(browserSocket, 'open');
    const exited = once(browser, 'exit');
    browserSocket.send(JSON.stringify({ id: 1, method: 'Browser.close' }));
    const result = await Promise.race([exited, pause(4000)]);
    browserSocket.close();
    assert.ok(result, 'browser should close and flush the profile');
  }

  async function restartBrowser() {
    await closeBrowser();
    browser = launchBrowser();
    await findDebugger();
    await connectTab();
    await instrumentTab();
    await visit('/');
  }

  if (process.argv.includes('--wifi')) {
    Object.assign(wifi, { attempt: 0, ssid: 'ASUS', hasPassword: true });
    await viewport(390, 844);
    await visit('/');
    await waitFor('fresh()');
    await js(`transport.setToken('${key}')`);
    await openPage('wifi', true);
    await waitFor('!!$("scanBtn") && writeAllowed()');
    await click('#scanBtn');
    await waitFor('document.querySelectorAll(".wifiNetwork").length === 3');
    assert.equal(wifiPolls, 2);
    assert.ok(await js('document.querySelector(".wifiNetwork").textContent.includes("Подключено")'));
    await shot('wifi-mobile');
    await click('.wifiNetwork:first-child');
    assert.deepEqual(await js(`(() => {
      const dialog = $("modal53");
      return {
        open: dialog.open,
        title: $("modalTitle53").textContent,
        network: dialog.querySelector('p').textContent,
        passwordField: Boolean($("wifiPass")),
        buttons: Array.from(dialog.querySelectorAll('button'), button => button.textContent),
      };
    })()`), {
      open: true, title: 'Вы уже подключены', network: 'ASUS', passwordField: false, buttons: ['Закрыть'],
    });
    await click('#modal53 button[type=submit]');
    await waitFor('!$("modal53").open');
    assert.deepEqual(sideEffects, ['/api/wifi/scan']);
    await click('.wifiNetwork:last-child');
    assert.equal(await js('$("wifiPass").disabled && !$("wifiWarning").hidden'), true);
    await click('#modal53 [data-cancel]');
    await click('#otherWifi');
    assert.equal(await js('$("wifiSSID").required && $("wifiPass").required'), true);
    await click('#wifiOpen');
    assert.equal(await js('$("wifiPass").disabled'), true);
    await click('#modal53 [data-cancel]');
    await click('.wifiNetwork:nth-child(2)');
    await shot('wifi-password');
    await enter('#wifiPass', 'short');
    await click('#modal53 button[type=submit]');
    assert.equal(await js('$("modal53").open'), true);
    await enter('#wifiPass', 'test-only');
    await click('#modal53 button[type=submit]');
    await waitFor('!wifiConnecting && $("wifiStatus").textContent.includes("Fixture LAN")');
    assert.equal(wifi.ssid, 'Fixture LAN');
    await click('#otherWifi');
    await enter('#wifiSSID', 'Offline');
    await enter('#wifiPass', 'test-only');
    await click('#modal53 button[type=submit]');
    await waitFor('!wifiConnecting && $("wifiStatus").textContent.includes("Восстановлены параметры")');
    assert.equal(wifi.ssid, 'Fixture LAN');
    assert.deepEqual(sideEffects, ['/api/wifi/scan', '/api/settings', '/api/settings']);
    assert.deepEqual(errors, []);
    console.log('PASS Wi-Fi scan, selection, open, hidden, protected, validation, connection');
  } else if (flashDiagnostics) {
    const wear = { total: 34359738360, max: 4294967295, statsErases: 4294967295,
      sectors: Array(8).fill(4294967295) };
    Object.assign(status.system, { nvsHealthy: true, nvsErases: 6, uptimeSeconds: 43200,
      flash: { writeError: 4, writeErrors: 1, deferred: 61, duplicates: 4294967295,
        retryMs: 30000, wearError: false, wearIncomplete: true, wear },
    });
    for (const [width, height] of [[1440, 900], [320, 844]]) {
      await viewport(width, height);
      await visit('/');
      await openPage('system', width < 681);
      await waitFor('$("flashRows")?.textContent.includes("34359738360")');
      assert.deepEqual(await js('Array.from(document.querySelectorAll("#page5 > details"), details => details.id)'),
        ['deviceDetails', 'clockDetails', 'mqttDetails', 'flashDetails', 'maintenanceDetails', 'authDetails']);
      assert.ok(await js('$("flashRows").closest("details").id === "flashDetails" && !$("deviceDetails").contains($("flashRows"))'));
      if (!await js('$("flashDetails").open')) await click('#flashDetails > summary');
      await js('$("flashRows").scrollIntoView({ block: "start", behavior: "instant" })');
      for (const light of [false, true]) {
        if (light !== await js('document.body.classList.contains("light")')) await click('#theme');
        assert.ok(await js('document.documentElement.scrollWidth <= innerWidth'));
        const rows = await js('$("flashRows").textContent');
        for (const value of ['повтор через 0 мин 30 с', 'Статистика неполная',
          '12,00 · менее суток наблюдения', 'Сектор 7', '4294967295']) assert.ok(rows.includes(value), value);
        await shot('flash-' + width + (light ? '-light' : '-dark'));
      }
    }

    status.system.flash.wearError = true;
    status.system.nvsHealthy = false;
    await js('transport.sync()');
    await waitFor('$("flashRows").textContent.includes("Ошибка статистики") && $("flashRows").textContent.includes("Журнал недоступен")');
    delete status.system.flash;
    await js('transport.sync()');
    await waitFor('$("flashRows").textContent.includes("Нет данных") && !$("flashRows").textContent.includes("Сектор 7")');
    assert.deepEqual(errors, []);
    assert.deepEqual(sideEffects, []);
    console.log('PASS Flash diagnostics on desktop and mobile, both themes, large values and older firmware');
  } else if (process.argv.includes('--readings')) {
    await viewport(360, 800);
    await visit('/');
    await waitFor('fresh() && !$("environment").hidden && !!$("homeRange")');
    const normal = await sample('ws-normal');
    const emit = (seq, sa) => js(`mockSockets.at(-1).emit(${JSON.stringify({
      ...normal, seq, sa, sb: 1, tv: true, bt: clean.system.uptimeSeconds,
    })})`);
    await emit(2000, 0);
    assert.ok(await js('$("environment").hidden'));
    const active = ble.devices.find(d => d.act);
    Object.assign(active, { h: 4300, b: 81 });
    const reads = () => calls.filter(([, path]) => path === '/api/ble').length;
    const before = reads();
    await emit(2001, 1);
    await waitFor('!$("environment").hidden && $("humidity").textContent === "43 %" && $("battery").textContent === "81 %"');
    await emit(2002, 1);
    assert.equal(reads(), before + 1);
    status.source.active = 'ds18b20';
    await js('transport.sync()');
    assert.ok(await js('$("environment").hidden'));
    active.b = 80;
    status.source.active = 'ble';
    await js('transport.sync()');
    await waitFor('!$("environment").hidden && $("battery").textContent === "80 %"');
    await js(`(() => {
      const now = performance.now.bind(performance);
      window.clockOffset = 0;
      performance.now = () => now() + window.clockOffset;
    })()`);
    blockBle = true;
    const beforeFailure = reads();
    await js('clockOffset += 31000');
    await emit(2003, 1);
    await js('transport.sync()');
    await poll(() => reads() >= beforeFailure + 2, 'BLE poll and HTTP 503 retry');
    await js('transport.get("/api/ble").catch(() => {})');
    assert.ok(await js('fresh() && !$("environment").hidden'),
      'A failed BLE poll must preserve recent readings while the active BLE temperature is valid');
    blockBle = false;
    blockStatus = true;
    active.b = 79;
    await js('clockOffset += 6000');
    await emit(2004, 1);
    await waitFor('!$("environment").hidden && $("battery").textContent === "79 %"', 'BLE refresh without an HTTP status response');
    blockBle = true;
    await js('clockOffset += 46000');
    await emit(2005, 1);
    assert.ok(await js('fresh() && $("environment").hidden'), 'Expired BLE readings must be hidden');
    await js('transport.get("/api/ble").catch(() => {})');
    blockBle = false;
    active.act = false;
    const beforeInactive = reads();
    await js('clockOffset += 6000');
    await emit(2006, 1);
    await poll(() => reads() > beforeInactive, 'BLE poll while the device list catches up');
    await js('transport.get("/api/ble")');
    assert.ok(await js('$("environment").hidden'), 'A device without active BLE confirmation must stay hidden');
    active.act = true;
    await js('clockOffset += 6000');
    await emit(2007, 1);
    await waitFor('!$("environment").hidden', 'BLE refresh after the device list catches up');
    blockStatus = false;
    console.log('PASS BLE source changes, transient HTTP errors, expiry and recovery');
    await cdp('Emulation.setTouchEmulationEnabled', { enabled: true });
    const touchGraph = async (selector, name, atTop = false) => {
      await waitFor(`!!document.querySelector("${selector}")`);
      const {x,y} = await js(`(() => {
        const svg = document.querySelector("${selector}");
        svg.scrollIntoView({block:"${atTop ? 'start' : 'center'}",behavior:"instant"});
        const r = svg.getBoundingClientRect();
        return {x:r.left+r.width/2,y:r.top+r.height/2};
      })()`);
      await cdp('Input.dispatchTouchEvent', {type:'touchStart',touchPoints:[{x,y}]});
      await cdp('Input.dispatchTouchEvent', {type:'touchEnd',touchPoints:[]});
      await waitFor(`!document.querySelector("${selector}").parentElement.querySelector(".graph-point").hidden`);
      await shot(name);
      assert.ok(await js(`(() => {
        const svg = document.querySelector("${selector}"), r = svg.getBoundingClientRect();
        const box = svg.parentElement.querySelector(".graph-point").getBoundingClientRect();
        return box.left >= 0 && box.right <= innerWidth && box.top >= 0 && box.bottom <= innerHeight &&
          (${atTop} ? box.top >= r.bottom : box.bottom <= r.top);
      })()`));
    };
    await touchGraph('#graphDetail svg', 'point-home');
    await openPage('graph', true);
    await touchGraph('#plot5', 'point-day');
    await viewport(320, 480);
    await touchGraph('#plot5', 'point-day-below', true);
    await viewport(360, 800);
    await click('[data-range=long]');
    await touchGraph('#plot5', 'point-history');
    await waitFor('$("pointinfo5").hidden', 'dismiss touch tooltip', 240);
    assert.deepEqual(errors, []);
    assert.deepEqual(sideEffects, []);
    console.log('PASS touch readings outside all three plots');
  } else if (winter) {
    await checkWinter({ js, cdp, click, waitFor, visit, viewport, shot, openPage, status,
      setLock(value) { lock = value; }, frame: { ...await sample('ws-normal'), bt: clean.system.uptimeSeconds },
    });
    assert.deepEqual(errors, []);
    assert.deepEqual(sideEffects, []);
  } else if (detailsSchedule) {
    await checkDetailsSchedule({ js, cdp, click, waitFor, visit, viewport, shot, openPage, calls, enter,
      reopenTab, restartBrowser, confirmedSave, ds, ble, schedule: fixture['/api/schedule'], key,
      frame: { ...await sample('ws-normal'), bt: clean.system.uptimeSeconds },
    });
    assert.deepEqual(errors, []);
    assert.deepEqual(sideEffects, ['/api/schedule']);
  } else if (favicon) {
    const selectedIcons = await checkFavicon({
      js, cdp, click, waitFor, poll, visit, viewport, shot, openPage, calls, iconRequests, clean,
      frame: { ...await sample('ws-normal'), bt: clean.system.uptimeSeconds },
      setDown(value) { down = value; },
      setBlockStatus(value) { blockStatus = value; },
      setStatus(value) { status = value; },
    });
    assert.deepEqual(errors, []);
    assert.deepEqual(sideEffects, []);
    await closeBrowser();
    const { DatabaseSync } = await import('node:sqlite');
    await poll(() => {
      const db = new DatabaseSync(join(profile, 'Default', 'Favicons'), { readOnly: true });
      try {
        const selectedIcon = db.prepare('SELECT url FROM icon_mapping JOIN favicons ON icon_id = favicons.id WHERE page_url = ?');
        for (const [path, url] of selectedIcons) assert.equal(selectedIcon.get(base + path)?.url, url, path);
        return true;
      } finally {
        db.close();
      }
    }, 'browser tab favicon database');
    console.log('PASS browser tab selected the dynamic SVG, static boot SVG and ICO fallback');
  } else if (graphModes) {
    await checkGraphModes({ js, cdp, click, waitFor, visit, viewport, shot, openPage, calls, graphs,
      useBaseline(value) { assetDir = value ? join(modesWork, 'before-assets') : currentAssets; },
      setDown(value) { down = value; },
      frame: { ...await sample('ws-normal'), bt: clean.system.uptimeSeconds },
    });
    assert.deepEqual(errors, []);
    assert.deepEqual(sideEffects, []);
  } else if (graphScale) {
    await checkGraphScale({ js, cdp, click, waitFor, visit, viewport, shot, openPage, calls, graphs,
      useBaseline(value) { assetDir = value ? join(graphWork, 'before-assets') : currentAssets; },
      setDown(value) { down = value; },
      frame: { ...await sample('ws-normal'), bt: clean.system.uptimeSeconds },
    });
    assert.deepEqual(errors, []);
  } else {

  for (const [width, height] of layouts) {
    await js("if (location.origin !== 'null') localStorage.removeItem('aura.details.v1')");
    await viewport(width, height);
    await visit('/');
    for (const [name, selector] of Object.entries(pageChecks)) {
      if (name !== 'home') await openPage(name, width < 681);
      await waitFor(`!!document.querySelector(${JSON.stringify(selector)})`, name + ' at ' + width);
      assert.ok(await js('document.documentElement.scrollWidth <= innerWidth'), name + ' overflow at ' + width);
      if (width <= 390 && ['schedule', 'graph'].includes(name)) {
        const gap = await js(`(() => {
          const label = key => {
            const range = document.createRange();
            range.selectNodeContents(document.querySelector('#nav5 [data-page5=' + key + ']').lastChild);
            return range.getBoundingClientRect();
          };
          return label('graph').left - label('schedule').right;
        })()`);
        assert.ok(gap >= 6, 'Mobile navigation label gap at ' + width + ': ' + gap);
      }
      if (name === 'home' && width === 715) {
        assert.ok(await js('document.querySelector(".dial").getBoundingClientRect().width >= 300'));
        assert.ok(await js('document.querySelector(".room").getBoundingClientRect().left >= document.querySelector(".dial").getBoundingClientRect().right'));
      }
      if (name === 'sensors') assert.equal(await js('document.querySelector("#busDiagnostics").open'), false);
      if (width !== 320 || name === 'home') await shot(name + '-' + width);
    }
    await openPage('wifi', width < 681);
    await waitFor('!!document.querySelector("#wifiForm")');
    await click('#wifiDetails > summary');
    assert.equal(await js('document.querySelector("#wifiEdit").open'), true);
    assert.ok(await js('document.documentElement.scrollWidth <= innerWidth'));
    await shot('wifi-' + width);
    await openPage('ota', width < 681);
    assert.ok(await js('document.documentElement.scrollWidth <= innerWidth && $("otaBtn").disabled'));
    await shot('ota-' + width);
    assert.ok(!calls.some(([, path]) => path === '/update'), 'viewing OTA must not activate OTA');
    await openPage('system', width < 681);
    await waitFor('!!document.querySelector("#mqttEdit")');
    await click('#mqttDetails > summary');
    assert.equal(await js('document.querySelector("#mqttEdit").open'), false);
    await click('#clockDetails > summary');
    assert.equal(await js('document.querySelector("#clockEdit").open'), false);
    assert.ok(await js('document.querySelector("#deviceDetails").innerText.includes("ESP32-C3")'));
    assert.ok(await js('document.documentElement.scrollWidth <= innerWidth'));
    if (width !== 320) await shot('system-info-' + width);
    assert.ok(await js('document.querySelector("#clockForm").closest("fieldset").disabled'));
    await click('#authDetails > summary');
    await click('#authButton');
    assert.equal(await js('document.querySelectorAll("#accessInput input").length'), 16);
    assert.ok(await js('document.querySelector("#modal53").scrollWidth <= document.querySelector("#modal53").clientWidth'));
    await shot('access-' + width);
    await click('#modal53 [data-cancel]');
    await click('#theme');
    assert.equal(await js('document.body.classList.contains("light")'), true);
    assert.ok(await js('document.documentElement.scrollWidth <= innerWidth'));
    if (width === 390 || width === 1440) {
      await openPage('home', width < 681);
      await shot('home-light-' + width);
      await click('#theme');
      await visit('/reference');
      for (const name of Object.keys(pageChecks)) {
        if (name !== 'home') await openPage(name, width < 681);
        await shot('reference-' + name + '-' + width);
      }
    } else {
      await click('#theme');
    }
    console.log('PASS all nine views, responsive width, first-level system disclosure, theme at', width + '×' + height);
  }

  assert.equal(await js('document.querySelectorAll("[data-app-settings]").length'), 0);
  const bridge = await cdp('Page.addScriptToEvaluateOnNewDocument', {
    source: 'window.settingsCalls = 0; window.ThermostatApp = { openAppSettings() { window.settingsCalls++; } };'
  });
  status.system.chipTemp = 42.75;
  await viewport(390, 844);
  await visit('/');
  await waitFor('!!document.querySelector("#reading .unit")');
  assert.deepEqual(await js('Array.from($("details").children).slice(-2).map(row => row.firstElementChild.textContent)'), ['Wi-Fi', 'Температура процессора']);
  assert.equal(await js('$("details").lastElementChild.lastElementChild.textContent'), '42,75 °C');
  await js('delete snapshot.system.chipTemp; renderHome()');
  assert.equal(await js('$("details").textContent.includes("Температура процессора")'), false);
  await js('snapshot.system.chipTemp = 42.75');
  await click('#morebtn5');
  await click('#more5 [data-app-settings]');
  assert.equal(await js('settingsCalls === 1 && $("more5").hidden'), true);
  await viewport(768, 720);
  await click('#nav5 [data-app-settings]');
  assert.equal(await js('settingsCalls === 2 && document.documentElement.scrollWidth <= innerWidth'), true);
  await openPage('system', false);
  await waitFor('$("chipTempLive")?.textContent === "42,75 °C" && !$("chipTempLive").parentElement.hidden');
  await js('delete snapshot.system.chipTemp; updateLivePage()');
  assert.equal(await js('$("chipTempLive").parentElement.hidden'), true);
  status = structuredClone(clean);
  await cdp('Page.removeScriptToEvaluateOnNewDocument', bridge);
  console.log('PASS ThermAPP menu, wide navigation and optional CPU temperature');
  await viewport(390, 844);
  await js("localStorage.removeItem('aura.details.v1')");
  await visit('/');
  await waitFor('!!document.querySelector("#reading .unit")');
  await click('#morebtn5');
  assert.equal(await js('document.activeElement.dataset.page5'), 'history');
  await cdp('Input.dispatchKeyEvent', { type: 'keyDown', key: 'Escape', code: 'Escape', windowsVirtualKeyCode: 27 });
  assert.equal(await js('document.activeElement.id'), 'morebtn5');
  await openPage('system', true);
  await waitFor('!!document.querySelector("#clockForm")');
  await click('#authDetails > summary');
  await click('#authButton');
  assert.equal(await js('document.activeElement.getAttribute("aria-label")'), 'Знак 1 из 16');
  await cdp('Input.dispatchKeyEvent', { type: 'keyDown', key: '1', code: 'Digit1', text: '1' });
  await cdp('Input.dispatchKeyEvent', { type: 'keyDown', key: 'ф', code: 'KeyA', text: 'ф' });
  assert.deepEqual(await js('[...document.querySelectorAll("#accessInput input")].slice(0,2).map(input => input.value)'), ['1', 'a']);
  assert.equal(await js('document.activeElement.getAttribute("aria-label")'), 'Знак 3 из 16');
  assert.equal(await js('document.querySelector("#accessCount").textContent'), '2 / 16');
  await js(`const field = document.querySelector('#accessInput input'); field.value = '${key.slice(0, 8)}–${key.slice(8)}'; field.dispatchEvent(new Event('input'))`);
  await click('#accessReveal');
  assert.equal(await js('document.querySelector("#accessInput input").type'), 'text');
  await click('#accessReveal');
  assert.equal(await js('document.querySelector("#accessInput input").type'), 'password');
  await click('#modal53 button[type=submit]');
  assert.equal(await js('localStorage.getItem("th.auth.token")'), key);
  assert.equal(await js('document.documentElement.outerHTML.includes(' + JSON.stringify(key) + ')'), false);
  assert.equal(sideEffects.length, 0);
  await openPage('home', true);
  await waitFor("fresh() && $('manualPanel').hidden && $('plus').disabled && !!$('homeRange')");
  assert.match(await js("$('graphDetail').innerText"), /Включено\s+36 мин.*Выключено\s+1 ч 19 мин/s);
  status.schedule = { ...status.schedule, state: 'off', enabled: false, activeSetpoint: status.setpoint };
  await cdp('Page.reload', { ignoreCache: true });
  await waitFor('document.readyState === "complete" && transport.hasToken() && !document.querySelector("#plus").disabled');
  assert.equal(await js('localStorage.getItem("th.auth.token")'), key);
  assert.deepEqual(await js('[...document.querySelectorAll("#nav5 [data-page5]")].slice(2,4).map(b => b.dataset.page5)'), ['schedule', 'graph']);
  await openPage('home', true);
  await click('#plus');
  await click('#apply');
  await waitFor('document.querySelector("#hint").textContent.includes("значения сверены")');
  await waitFor('!$("hint").textContent', 'verified notice clears automatically');
  assert.equal(sideEffects.filter(route => route === '/api/settings').length, 1);

  const heatingFrame = await sample('ws-normal');
  let seq = 2000;
  const emit = value => js(`window.mockSockets.at(-1).emit(${JSON.stringify({ ...heatingFrame, seq: seq++, bt: clean.system.uptimeSeconds, ...value })})`);
  const modeTests = [
    [{ m: 'BOOT', tv: false, r: false }, 'Инициализация'],
    [{ m: 'FREEZE', tv: false, r: true }, 'Антизаморозка · FREEZE'],
    [{ m: 'NORMAL', tv: true, am: true, r: true }, 'Нагрев активен'],
    [{ m: 'NORMAL', tv: true, am: true, r: false }, 'Ожидание нагрева'],
    [{ m: 'NORMAL', tv: true, am: false, r: false }, 'Регулирование отключено'],
    [{ m: 'SENSOR BACKUP', tv: false, r: true, pr: 720, ph: 'H' }, 'Резервное регулирование'],
    [{ m: 'SAFE MODE', fo: true, r: false, tv: false }, 'Защитный режим'],
    [{ ol: true, r: false }, 'Блокировка OTA'],
  ];
  for (const [frame, label] of modeTests) {
    await emit({ fo: false, ol: false, sv: 0, ...frame });
    assert.equal(await js('document.querySelector("#status").textContent'), label);
    if (frame.m === 'SENSOR BACKUP' || frame.m === 'SAFE MODE' || frame.ol) {
      await shot((frame.ol ? 'ota' : frame.m === 'SAFE MODE' ? 'safe' : 'backup') + '-390');
    }
  }
  await emit({ fo: false, ol: false, am: true, r: false });
  await openPage('climate', true);
  await waitFor('!!document.querySelector("#climateForm")');
  await js(`const slider = document.querySelector('#climate_k'); slider.value = '.91'; slider.dispatchEvent(new Event('input', {bubbles:true}));`);
  settings.k = .14;
  await poll(() => js('refreshPage({force:true}).then(() => document.querySelector("#pageLink").textContent.includes("Устройство изменило данные. Проверьте изменения перед сохранением."))'),
    'remote configuration change arrives without replacing draft');
  assert.equal(await js('document.querySelector("#climate_k").value'), '0.91');
  assert.match(await js('document.querySelector("#pageLink").textContent'), /Устройство изменило данные\. Проверьте изменения перед сохранением\./);
  await openPage('home', true);
  await openPage('climate', true);
  assert.equal(await js('document.querySelector("#climate_k").value'), '0.91');
  await click('#discardDraft');
  await click('#modal53 button[type=submit]');
  assert.equal(await js('document.querySelector("#climate_k").value'), '0.14');

  await openPage('schedule', true);
  await waitFor('!!document.querySelector("#addPoint")');
  const pointsBefore = fixture['/api/schedule'].points.length;
  await click('#addPoint');
  await enter('#pointRows .schedrow5:last-child input[type=number]', '20.31');
  await click('#scheduleForm button[type=submit]');
  await confirmedSave();
  assert.equal(fixture['/api/schedule'].points.length, pointsBefore + 1);
  assert.ok(fixture['/api/schedule'].points.some(p => p.setpoint === 2031));

  // Navigation may render the cached plot while its first GET is still in flight.
  graphs['/api/graph'] = { ...graphs['/api/graph'], count: 1, points: [[0, 2353, 2353, 2350, 0, 0]] };
  await openPage('graph', true);
  await waitFor('$("chartcursor5")?.max === "0"');
  const firstTime = await js(`(() => {
    const s = liveStatus();
    return at(s.clock.epochUtc - s.system.uptimeSeconds, s.clock.utcOffsetMin).slice(11, 16);
  })()`);
  assert.match(firstTime, /^\d{2}:\d{2}$/);
  assert.equal(await js('document.querySelector("#page5 .time-axis").textContent.trim()'), firstTime);
  await openPage('home', true);
  await waitFor('$("homeRange")?.max === "0"');
  assert.equal(await js('document.querySelector("#graphDetail .time-axis").textContent.trim()'), firstTime);
  graphs['/api/graph'] = graphArchives['/api/graph'];
  await openPage('graph', true);
  await waitFor('Number($("chartcursor5")?.max) > 0');
  console.log('PASS single reading timestamp on home and daily graph');
  await click('[data-range=long]');
  await waitFor('!!document.querySelector("#chartcursor5")');
  assert.equal(await js('document.querySelectorAll("#page5 .legend5 span").length'), 2);
  assert.match(await js("$('page5').innerText"), /С запуска · 1 ч 55 мин/);
  graphs['/api/graph/history'] = { count: 0, capacity: 144, hours: [] };
  await js('refreshPage({force:true}).then(() => true)');
  assert.match(await js('document.querySelector("#page5").innerText'), /Нет данных для графика/);
  await click('[data-range=short]');
  await waitFor('!!document.querySelector("#chartcursor5")');
  graphs['/api/graph/history'] = graphArchives['/api/graph/history'];

  await openPage('sensors', true);
  await waitFor('!!document.querySelector("#sourceForm")');
  await click('[data-sensor-filter=ble]');
  assert.equal(await js('!!document.querySelector("#busDiagnostics")'), false);
  await click('[data-sensor-filter=all]');
  assert.equal(await js('document.querySelector("#busDiagnostics").open'), false);
  await enter('#sourceChoice', 'ds18b20');
  await click('#sourceForm button[type=submit]');
  await confirmedSave();
  assert.equal(ble.preferred.kind, 'ds18b20');
  assert.equal(ble.active.kind, 'ble');
  await enter('[data-sensor-name] input', 'Гостиная');
  await click('[data-sensor-name] button[type=submit]');
  await confirmedSave();
  assert.equal(ble.devices[0].name, 'Гостиная');

  wifi.ssid = poison;
  mqtt.host = poison;
  ble.devices[0].name = poison;
  await openPage('sensors', true);
  await waitFor('document.querySelector("#page5").textContent.includes("<img src=x")');
  await openPage('wifi', true);
  await waitFor('document.querySelector("#wifiDetails")?.textContent.includes("<img src=x")');
  await click('#scanBtn');
  await waitFor('document.querySelectorAll(".wifiNetwork").length === 3');
  assert.equal(await js('typeof window.injection'), 'undefined');
  assert.equal(await js('document.querySelectorAll("img[src=x]").length'), 0);
  await click('.wifiNetwork:nth-child(2)');
  await enter('#wifiPass', 'test-only');
  await click('#modal53 button[type=submit]');
  await waitFor('!wifiConnecting && $("wifiStatus").textContent.includes("Fixture LAN")');
  assert.equal(wifi.ssid, 'Fixture LAN');
  await openPage('system', true);
  await waitFor('!!document.querySelector("#mqttEdit")');
  await click('#mqttDetails > summary');
  await click('#mqttEdit > summary');
  await enter('#mqttHost', 'fixture-broker.invalid');
  await click('#mqttForm button[type=submit]');
  await confirmedSave();
  assert.equal(mqtt.host, 'fixture-broker.invalid');
  await click('#clockDetails > summary');
  await click('#clockEdit > summary');
  await enter('#offset', '210');
  await click('#clockForm button[type=submit]');
  await confirmedSave();
  assert.equal(settings.utcOffsetMin, 210);

  await click('#maintenanceDetails > summary');
  await click('#exportBtn');
  await poll(() => calls.some(([method, path]) => method === 'GET' && path === '/api/export'), 'export GET');
  await openPage('wifi', true);
  reject = true;
  await click('#apBtn');
  await click('#modal53 button[type=submit]');
  await waitFor('document.querySelector("#modal53 .error5").textContent.includes("401")');
  assert.equal(await js('transport.hasToken()'), false);
  await click('#modal53 [data-cancel]');
  reject = false;
  await js(`transport.setToken('${key}')`);
  await click('#apBtn');
  await click('#modal53 button[type=submit]');
  await waitFor('document.querySelector("#modal53").textContent.includes("mock-only-pass")');
  await click('#modal53 button[type=submit]');
  await waitFor('!document.querySelector("#modal53").textContent.includes("mock-only-pass")');
  await openPage('ota', true);
  assert.ok(!sideEffects.includes('/update'));
  await click('#otaBtn');
  assert.ok(!sideEffects.includes('/update'));
  await click('#modal53 button[type=submit]');
  await waitFor('!!document.querySelector("#imageFile")');
  assert.equal(await js('typeof window.injection'), 'undefined');
  const count = calls.length;
  await click('#modal53 [data-cancel]');
  await pause(1100);
  assert.equal(calls.length, count);
  assert.equal(lock, true);
  await click('#releaseBtn');
  await click('#modal53 button[type=submit]');
  await waitFor('!transport.inOTA() && !otaLocked()');
  assert.equal(lock, false);
  await openPage('system', true);
  await click('#factoryBtn');
  await click('#modal53 button[type=submit]');
  assert.ok(!sideEffects.includes('/api/factory-reset'));
  await js("document.querySelector('#factoryWord').value = 'СБРОС'");
  await click('#modal53 button[type=submit]');
  await waitFor('!transport.hasToken() && document.querySelector("#pageNotice").textContent.includes("ожидается перезапуск")');
  assert.equal(sideEffects.filter(route => route === '/api/factory-reset').length, 1);
  assert.ok(sideEffects.every(path => path !== '/api/update'));
  await openPage('home', true);
  await waitFor('fresh()');
  down = true;
  await poll(() => js('connection === "offline" && document.querySelector("#reading").textContent === "—"'),
    'stale telemetry after HTTP and WS loss', 420);
  assert.ok(await js(`$('focus-scale').hasAttribute('hidden') && $('focus-fill').hasAttribute('hidden') &&
    $('relay').textContent === 'Неизвестно' && focusRequests.active.size === 0`));
  await shot('offline-390');
  down = false;
  await js('transport.sync().then(() => true)');
  await waitFor('fresh() && !!document.querySelector("#reading .unit")', 'HTTP reconnection');
  console.log('PASS keyboard, dialogs, climate, schedule, BLE name/preferred, Wi-Fi, MQTT, UTC, export, 401, XSS, AP, OTA pause/release, factory, draft/multi-client, WS modes, empty graph');
  await checkFocus({
    js, cdp, click, waitFor, visit, viewport, shot, openPage, pause, calls, key, clean, wsArchive,
    setStatus(value) { status = structuredClone(value); settings.setpoint = value.setpoint; },
    setReject(value) { reject = value; },
  });
  status = structuredClone(clean);
  await js('transport.setToken()');
  await visit('/focus-demo');
  const inPreview = id => `document.getElementById('preview').contentDocument.getElementById('${id}')`;
  await waitFor(`${inPreview('reading')}?.firstChild?.textContent === '23,39'`, 'local demo uses production app');
  await click('#step');
  await waitFor(`${inPreview('focus-min')}?.textContent === '14,98°'`, 'local demo expands via WebSocket');
  await click('#step');
  await waitFor(`${inPreview('focus-min')}?.textContent === '22,30°'`, 'local demo contracts via WebSocket');
  await enter('#scene', 'backup-pause');
  await waitFor(`${inPreview('reading')}?.textContent === '00:12:00'`, 'local demo backup');
  await enter('#phase', '900');
  await waitFor(`${inPreview('reading')}?.textContent === '00:15:00'`, 'local demo phase slider');
  await enter('#scene', 'idle');
  await click('#sweep');
  await waitFor("document.getElementById('sweep').getAttribute('aria-pressed') === 'true'");
  await click('#sweep');
  console.log('PASS local demo iframe, sudden temperature changes, reserve progress and slow sweep controls');
  assert.deepEqual(errors, []);
  console.log('Browser requests:', calls.length, 'API calls across screenshots, reloads and interaction suites');
  }
} finally {
  ws?.close();
  browser.kill();
  server.close();
}
