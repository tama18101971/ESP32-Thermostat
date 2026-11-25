import assert from 'node:assert/strict';
import { readFileSync, readdirSync } from 'node:fs';
import { gunzipSync } from 'node:zlib';
import vm from 'node:vm';

const read = path => readFileSync(new URL('../' + path, import.meta.url));
const mock = name => JSON.parse(read('docs/aura-orbit-handoff/audit/mock-data/' + name + '.json'));
const shared = { setTimeout, clearTimeout, setInterval, clearInterval, performance, TextEncoder, TextDecoder, AbortController, FormData, console };
const scope = vm.createContext(shared);
vm.runInContext(read('data32/climate.js').toString() + '\n' + read('data32/graph.js').toString(), scope);
const { createTransport, parseOTA, validateOTAFile, graphRows, graphValues, graphPath } =
  vm.runInContext('({createTransport,parseOTA,validateOTAFile,graphRows,graphValues,graphPath})', scope);
const access = '0123456789abcdef';
const calls = [];
const wait = ms => new Promise(resolve => setTimeout(resolve, ms));
const until = async (predicate, label) => {
  for (let i = 0; i < 100; i++) {
    if (predicate()) return;
    await wait(10);
  }
  assert.fail(label);
};
const response = (body, status = 200) => new Response(typeof body === 'string' ? body : JSON.stringify(body), {
  status, headers: { 'Content-Type': typeof body === 'string' ? 'text/html' : 'application/json' },
});
let handle;
const transport = options => createTransport({
  fetchImpl(path, init) {
    calls.push({ path, method: init.method, headers: init.headers, body: init.body });
    return handle(path, init);
  },
  WebSocketImpl: null, location: { hostname: 'fixture.invalid' }, timeoutMs: 75, ...options,
});

const t = transport();
assert.throws(() => t.get('/update'));
assert.throws(() => t.get('/api/wifi/scan'));
assert.throws(() => t.get('https://elsewhere.invalid/api/status'));
assert.throws(() => t.setToken('0'.repeat(16)));
await assert.rejects(t.action('/api/reboot', { confirmed: true }), { status: 401 });
await assert.rejects(t.put('/api/settings', { setpoint: 21 }), /Подтвердите/);
assert.equal(calls.length, 0);
t.setToken(access);
let accepted = false, reads = 0;
handle = (path, init) => init.method === 'PUT' ? response({ accepted: true }) : response({ setpoint: ++reads === 1 ? 20 : 21 });
const save = t.put('/api/settings', { setpoint: 21 }, {
  confirmed: true, matches: value => value.setpoint === 21, onAccepted: () => { accepted = true; },
});
await assert.rejects(t.action('/api/reboot', { confirmed: true }), /Другая команда/);
assert.equal((await save).verified, true);
assert.equal(accepted, true);
assert.equal(calls.filter(c => c.method === 'PUT').length, 1);
assert.equal(calls[0].headers['X-Auth-Token'], access);
assert.equal(calls[1].headers['X-Auth-Token'], undefined);
handle = (path, init) => init.method === 'PUT' ? response({ accepted: true }) : response({ setpoint: 18 });
assert.equal((await t.put('/api/settings', { setpoint: 22 }, { confirmed: true, matches: value => value.setpoint === 22 })).verified, false);
await assert.rejects(t.put('/api/settings', { ssid: 'я'.repeat(600) }, { confirmed: true }), { status: 413 });

for (const code of [403, 409, 413, 503, 401]) {
  handle = () => response('<h1>rejected</h1>', code);
  await assert.rejects(t.action('/api/reboot', { confirmed: true }), { status: code, uncertain: false });
}
assert.equal(t.hasToken(), false);
t.setToken(access);
handle = () => response('<h1>stream incomplete</h1>');
await assert.rejects(t.get('/api/graph'), { status: 200, uncertain: false });
await assert.rejects(t.action('/api/reboot', { confirmed: true }), { status: 200, uncertain: true });
handle = (path, init) => new Promise((resolve, reject) => init.signal.addEventListener('abort', reject, { once: true }));
const previous = calls.length;
await assert.rejects(t.put('/api/settings', { ssid: 'test' }, { confirmed: true }), { status: 0, uncertain: true });
assert.equal(calls.length, previous + 1);
handle = () => response({ supported: false });
assert.deepEqual(await t.get('/api/ble'), { supported: false });
console.log('PASS allowlist, confirmation, queue, accepted/readback, mismatch, body size, auth, status errors, HTML, Wi-Fi timeout, BLE absent');

let time = 0;
const sockets = [], sources = [], received = [];
let resets = 0, snapshots = 0;
class Socket {
  constructor(url) { assert.equal(url, 'ws://fixture.invalid:81/'); sockets.push(this); }
  message(value) { this.onmessage({ data: JSON.stringify(value) }); }
  close() { this.onclose(); }
}
handle = () => response(mock('status-normal-heating'));
const live = transport({
  WebSocketImpl: Socket, now: () => time, tickMs: 12,
  onStatus: () => { snapshots++; }, onReset: () => { resets++; },
  onFrame: frame => received.push(frame.seq), onConnection: state => sources.push(state),
});
try {
  live.start();
  await until(() => snapshots === 1, 'initial snapshot');
  sockets[0].message({ snap: 1, refetch: 1 });
  await until(() => snapshots === 2, 'refresh hint');
  const frame = mock('ws-normal');
  sockets[0].message({ ...frame, seq: 50, bt: 90 });
  sockets[0].message({ ...frame, seq: 50, bt: 90 });
  sockets[0].message({ ...frame, seq: 49, bt: 90 });
  assert.deepEqual(received, [50]);
  sockets[0].message({ ...frame, seq: 1, bt: 2 });
  await until(() => snapshots === 3, 'sequence reset refresh');
  assert.equal(resets, 1);
  assert.deepEqual(received, [50, 1]);
  assert.equal(sources.at(-1), 'ws');
  handle = () => { throw new Error('offline'); };
  time = 16001;
  await until(() => sources.at(-1) === 'offline', 'stale status');
  await wait(1050);
  assert.ok(sockets.length >= 2);
  handle = () => response(mock('status-idle'));
  sockets.at(-1).message({ refetch: 1 });
  await until(() => sources.at(-1) === 'poll', 'GET recovery');
  const count = snapshots;
  time += 31000;
  await until(() => snapshots > count, 'periodic status');
} finally { live.stop(); }
console.log('PASS status, WS hint, duplicate/out-of-order frame, restart, stale, reconnect, fallback, periodic status');

const meta = (format = 'raw') => "<form></form><script>f.dataset.platform='esp32';f.dataset.fssize='917504';f.dataset.upload='" + format + "';</script>";
assert.throws(() => parseOTA('<script>alert(1)</script>'), { uncertain: true });
const format = parseOTA(meta());
const image = (chip = 5, size = 300000) => {
  const bytes = new Uint8Array(size);
  bytes[0] = 0xe9;
  bytes[12] = chip;
  return new File([bytes], 'test.bin');
};
const fsBytes = Buffer.alloc(917504);
fsBytes.write('littlefs', 8);
const fsImage = new File([fsBytes], 'littlefs.bin');
await assert.rejects(validateOTAFile(image(0), false, format, 5), /несовместим/);
await assert.rejects(validateOTAFile(image(5, 299999), false, format, 5), /Размер/);
await assert.rejects(validateOTAFile(image(), true, format, 5), /LittleFS/);
await assert.rejects(validateOTAFile(new File([new Uint8Array(917504)], 'empty.bin'), true, format, 5), /сигнатура/);
for (const upload of ['raw', 'multipart']) {
  const ota = transport();
  ota.setToken(access);
  await assert.rejects(ota.prepareOTA({ confirmed: false }), /Подтвердите/);
  handle = (path, init) => {
    if (path === '/update') return response(meta(upload));
    if (path === '/api/update/confirm') return response({ ok: true, relayRestored: true });
    if (path === '/api/status') return response(mock('status-idle'));
    if (init.method === 'POST') return response(path.endsWith('?fs=1')
      ? '<h3>Файловая система обновлена. Перезагрузка...</h3>' : '<h3>Прошивка установлена. Перезагрузка...</h3>');
    throw new Error('unexpected request');
  };
  try {
    const config = await ota.prepareOTA({ confirmed: true });
    assert.equal(ota.inOTA(), true);
    await assert.rejects(ota.get('/api/status'), /приостановлено/);
    const fs = upload === 'multipart';
    await ota.uploadOTA(fs ? fsImage : image(), { confirmed: true, format: config, chipId: 5, fs });
    const request = calls.at(-1);
    assert.equal(request.headers['X-Auth-Token'], access);
    if (fs) {
      assert.equal(request.path, '/api/update?fs=1');
      assert.equal(request.headers['Content-Type'], undefined);
      assert.equal(request.body.get('firmware').size, 917504);
    } else {
      assert.equal(request.path, '/api/update');
      assert.equal(request.headers['Content-Type'], 'application/octet-stream');
      assert.equal(request.headers['X-File-Name'], 'test.bin');
    }
    assert.equal(ota.inOTA(), true);
    handle = path => path === '/api/update/confirm' ? response({}, 409) : response(mock('status-ota-locked'));
    await assert.rejects(ota.action('/api/update/confirm', { confirmed: true }), { status: 409 });
    assert.equal(ota.inOTA(), true);
    ota.observeOTA();
    assert.equal(ota.resumeAfterOTA(await ota.sync()), false);
    handle = path => path === '/api/update/confirm' ? response({ ok: true, relayRestored: true }) : response(mock('status-idle'));
    await ota.action('/api/update/confirm', { confirmed: true });
    assert.equal(ota.inOTA(), false);
  } finally { ota.stop(); }
}
console.log('PASS OTA confirmation, inert metadata, chip/header/size, raw and multipart, no polling during OTA, 409, explicit release');

const sample = (time, value, mode = 1) => [time, value, 2558, 2150, 0, mode];
const samples = [sample(0, 2000), sample(300, 2000), sample(600, 2200), sample(900, 2000),
  sample(1800, 2200), sample(2100, 2200), sample(2400, 2200), sample(2700, -12700, 2),
  sample(3000, -12700, 0), sample(3300, -12700, 3), sample(3600, -32768)];
const { raw, display } = graphValues(samples, false, 300);
assert.equal(raw[2], 22);
assert.equal(display[2], 20);
assert.deepEqual(Array.from(display.slice(4, 7)), [22, 22, 22]);
assert.ok(display.slice(7).every(Number.isNaN));
const path = graphPath(samples, display, row => row[0], value => value, 300);
assert.equal(path.path.match(/M/g).length, 2);
assert.match(graphPath(samples, raw, row => row[0], value => value, 300, true).path, /H\d+ V/);
assert.equal(graphRows([sample(500, 2000), sample(0, 2100)], false).length, 1);
assert.equal(graphPath([samples[0]], [20], r => r[0], v => v, 300).isolated.length, 1);
assert.equal(graphPath([], [], r => r[0], v => v, 300).path, '');
assert.deepEqual(Array.from(graphValues([[0, 2150, 2100, 2200, 900, 1], [1, 0, 0, 0, 0, 0]], true, 1).raw), [21.5, NaN]);
const archive = JSON.parse(read('docs/aura-orbit-handoff/audit/live-device-audit/snapshots/graph.json'));
const archiveRows = graphRows(archive.points, false);
const series = graphValues(archiveRows, false, archive.intervalSec);
const edits = series.display.map((x, i) => Number.isFinite(x) ? Math.abs(x - series.raw[i]) : 0);
console.log('PASS graph modes, gaps, isolated spike, multi-point shift, steps, raw preserved, rollover, singleton, empty, hourly');
console.log('Archive:', archiveRows.length, 'points;', edits.filter(x => x > .0001).length, 'adjusted for display; max Δ', Math.max(...edits).toFixed(3), '°C');

const names = readdirSync(new URL('../data32/', import.meta.url)).filter(name => /\.(?:html|css|js)$/.test(name));
for (const name of names) {
  const source = read('data32/' + name);
  assert.deepEqual(gunzipSync(read('data32/' + name + '.gz')), source, name);
  assert.doesNotMatch(source.toString(), /Mock5|FIXTURES|LIVE5|0{16}|\b(?:[0-9A-F]{2}:){5}[0-9A-F]{2}\b|https?:\/\/(?!www\.w3\.org)/);
}
console.log('PASS gzip byte equality and production fixture/secret/dependency scan');

const faviconLink = read('data32/index.html').toString().match(/id="orbit-favicon"[^>]+href="data:image\/svg\+xml,([^"]+)"/);
assert.ok(faviconLink);
assert.equal(decodeURIComponent(faviconLink[1]), read('data32/favicon.svg').toString().trimEnd());
const ico = read('data32/favicon.ico');
assert.equal(ico.readUInt32LE(0), 0x00010000);
assert.equal(ico.readUInt16LE(4), 4);
assert.deepEqual([6, 22, 38, 54].map(offset => [ico[offset], ico[offset + 1]]),
  [[16, 16], [24, 24], [32, 32], [48, 48]]);
console.log('PASS inline boot SVG matches static SVG, ICO contains 16/24/32/48 px');
