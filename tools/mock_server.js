// Локальный мок API термостата для проверки Web UI без железа.
// Отдаёт те же JSON, что и src/web/web.cpp, чтобы app.js работал без правок.
//
// Запуск:  node tools/mock_server.js     затем  http://127.0.0.1:8099
const http = require('http');
const fs = require('fs');
const path = require('path');

// Каталог UI выбирается переменной окружения: по умолчанию эталонный data/
// (ESP8266), для проверки UI 3.x — UI_DIR=data32 node tools/mock_server.js
// (или launcher tools/run_mock_ui32.bat, где её не задать иначе).
const ROOT = path.join(__dirname, '..', process.env.UI_DIR || 'data');

const STATUS = {
  mode: 'NORMAL', modeCode: 1, lastReason: 0, stuckVerifying: false,
  temperature: 23.47, temperatureValid: true, filteredTemperature: 23.46,
  setpoint: 25.0, hysteresis: 0.5, k: 0.5,
  relay: true, relayForcedOff: false, autoMode: true,
  sensor0: true, sensor1: true,
  currentCycleSeconds: 4997, lastHeatingSeconds: 2220, lastCoolingSeconds: 3240,
  currentCycle: '01:23:17', lastHeating: '00:37:00', lastCooling: '00:54:00',
  interruptedCycleSeconds: 0, interruptedCycle: '00:00:00',
  sensors: {
    rom0: '28-FF0000000001', online0: true, valid0: true, raw0: 23.45,
    filtered0: 23.45, failures0: 0,
    rom1: '28-FF0000000002', online1: true, valid1: true, raw1: 23.49,
    filtered1: 23.49, failures1: 0,
    onlineCount: 2, recoverySamples: 0, recovering: false, skipFilters: false,
    outOfRangeErrors: 0, lossEvents: 0, oor0: 0, loss0: 0, oor1: 0, loss1: 0,
    slot0: 0, slot1: 1, absentScans0: 0, absentScans1: 0,
  },
  backup: {
    available: true, phase: 'HEATING', phaseDuration: '00:37:28',
    phaseElapsed: '00:12:05', phaseRemaining: '00:25:23',
    estimatedHeating: '00:37:28', estimatedCooling: '00:54:08',
    estimatedHeatingSeconds: 2248, estimatedCoolingSeconds: 3248,
  },
  system: {
    firmware: '1.0.0', device: 'ESP8266 Wi-Fi Thermostat', mdns: 'thermostat',
    uptimeSeconds: 86400, freeHeap: 41230, relayChanges: 812,
    nvsHealthy: true, nvsWrites: 137, nvsErases: 3, nvsRotations: 3,
    settingsDirty: false, settingsSaves: 12, cycleSaves: 41,
  },
  wifi: {
    connected: true, rssi: -58, ip: '192.168.1.50', mac: '02:00:00:01:02:03',
    ssid: 'MyNet', apActive: true, apSsid: 'Thermostat-010203', apIp: '192.168.4.1',
    wlStatus: 'подключено', fails: 0,
  },
};

// [BUG-063] Тест: «питание отключено» — кадры WS не уходят, а сокет жив
// (в реальном отключении FIN тоже не приходит). Включается роутом
// POST /api/debug/mode {"wsSilent": true}; REST при этом работает,
// как у устройства, до которого дотянулся Wi-Fi, но не веб.
let wsSilent = false;

// 288 точек по 5 минут из ОЗУ: [ts, raw*100, filt*100, setp*100, relay, mode]
const points = [];
for (let i = 287; i >= 0; i--) {
  const ts = 86400 - i * 300;
  const base = 23.0 + Math.sin(i / 14) * 0.8;
  points.push([ts, Math.round(base * 100), Math.round((base + 0.1) * 100),
               2500, (i % 12 < 5) ? 1 : 0, 1]);
}

// 144 часовых агрегата из Flash (в порядке старые → новые, как отдаёт
// реальная прошивка в /api/graph/history):
// [hourIdx, avg*100, min*100, max*100, relaySec, hasData]
// Две «правдивые» неисправности живого устройства (замеры на 192.0.2.105)
// для проверки UI 3.3.0:
//  - дыра в 20 часов (i 60..79): потерянная страница / офлайн — UI обязан
//    рвать линию и показывать пустоту, а не соединять несмежные часы;
//  - ведро hasData=0 с нулями (i=90): час без достоверных замеров отдаётся
//    нулями (web.cpp) — UI обязан отбросить его, иначе ось уезжает в 0 °C.
const hours = [];
for (let i = 0; i < 144; i++) {
  if (i >= 60 && i < 80) continue;
  const avg = 21.5 + Math.sin(i / 12) * 1.6;
  if (i === 90) { hours.push([5000 + i, 0, 0, 0, 0, 0]); continue; }
  hours.push([5000 + i, Math.round(avg * 100), Math.round((avg - 0.6) * 100),
              Math.round((avg + 0.7) * 100), (i % 9 < 4) ? 2100 : 0, 1]);
}

// Блок clock снимка — как в штатном buildStatusJson() прошивки (внутри
// объекта clock, а не в корне: UI читает привязку графика именно оттуда).
// Якорь повторяет gagg::anchorBaseEpochHour: локальный час ТЕКУЩЕГО часа
// минус индекс последнего ведра, чтобы ведро N стояло на своём календарном
// часу (baseEpochHour + hourIdx = локальный час начала ведра).
const MOCK_UTC_OFFSET_MIN = 180;
const nowLocalHour = Math.floor((Math.floor(Date.now() / 1000)
  + MOCK_UTC_OFFSET_MIN * 60) / 3600);
STATUS.clock = {
  valid: true, source: 'sntp',
  epochUtc: Math.floor(Date.now() / 1000),
  utcOffsetMin: MOCK_UTC_OFFSET_MIN,
  graphTimeKnown: true,
  graphBaseEpochHour: nowLocalHour - (5000 + 143),
};

// --- расписание [v3] ------------------------------------------------------
//
// Единицы РАЗНЫЕ и это не недосмотр, а контракт прошивки: GET отдаёт уставку
// в СОТЫХ (столько хранит устройство), PUT принимает в ГРАДУСАХ —
// parseScheduleJson() в src/thermostat/api.cpp умножает присланное на 100.
// Мок повторяет обе стороны дословно, чтобы расхождение единиц давало здесь
// ровно ту же ошибку, что на плате (400 «no valid points»), а не расходилось
// со стендом.
const SCHED_LIMITS = { maxPoints: 8, setpointMin: 10, setpointMax: 30 };
const SCHED = { enabled: false, points: [], changes: 0 };

// Снимок для /api/status и для GET: состав полей как в handleGetSchedule().
function schedSnapshot() {
  const has = SCHED.enabled && SCHED.points.length > 0;
  STATUS.schedule = {
    enabled: SCHED.enabled,
    count: SCHED.points.length,
    state: has ? 'active' : 'off',
    timeKnown: true, timeTrusted: true,
    activeIndex: has ? 0 : -1,
    activeSetpoint: has ? SCHED.points[0].setpoint / 100 : STATUS.setpoint,
    manualSetpoint: STATUS.setpoint,
    dirty: false, saves: 0, changes: SCHED.changes,
    nextChange: 0, nextChangeLocal: '',
  };
  return STATUS.schedule;
}

function sendJson(res, code, obj) {
  res.writeHead(code, { 'Content-Type': 'application/json; charset=utf-8' });
  res.end(JSON.stringify(obj));
}

function schedGetBody() {
  const snap = schedSnapshot();
  return Object.assign({
    ok: true,
    points: SCHED.points.map((p) => ({ minute: p.minute, setpoint: p.setpoint })),
    limits: SCHED_LIMITS,
  }, snap);
}

// Зеркало handlePutSchedule(): разбор тела, те же отказы 400 и та же
// нормализация (границы, сортировка, без повторов по минуте).
function schedulePut(res, body) {
  if (!body) return sendJson(res, 400, { ok: false, error: 'empty body' });
  let p;
  try { p = JSON.parse(body); }
  catch (e) { return sendJson(res, 400, { ok: false, error: 'json parse error' }); }

  const hasMinutes = Object.prototype.hasOwnProperty.call(p, 'minutes');
  const hasSetpoints = Object.prototype.hasOwnProperty.call(p, 'setpoints');
  // Признак «точки присылались вообще» — как pay.schedule.hasPoints в
  // прошивке: частичный PUT («только включение») точки не трогает.
  const hasPoints = hasMinutes || hasSetpoints;
  const minutes = hasMinutes ? p.minutes : [];
  const setpoints = hasSetpoints ? p.setpoints : [];
  if (!hasMinutes && !hasSetpoints && p.enabled === undefined) {
    return sendJson(res, 400, { ok: false, error: 'no known fields' });
  }
  if (minutes.length !== setpoints.length) {
    return sendJson(res, 400, { ok: false, error: 'minutes and setpoints length mismatch' });
  }
  if (minutes.length > SCHED_LIMITS.maxPoints) {
    return sendJson(res, 400, { ok: false, error: 'too many points' });
  }

  const lo = SCHED_LIMITS.setpointMin * 100;
  const hi = SCHED_LIMITS.setpointMax * 100;
  const pts = [];
  for (let i = 0; i < minutes.length; i++) {
    const m = Math.floor(Number(minutes[i]));
    // ГРАДУСЫ -> сотые, как в api.cpp: (int16_t)(setpoints[i] * 100.0f).
    const centi = Math.round(Number(setpoints[i]) * 100);
    if (!(m >= 0 && m < 1440)) continue;          // normalize() отбрасывает
    if (!Number.isFinite(centi) || centi < lo || centi > hi) continue;
    pts.push({ minute: m, setpoint: centi });
  }
  pts.sort((a, b) => a.minute - b.minute);
  const uniq = [];
  for (const pt of pts) {
    if (uniq.length && uniq[uniq.length - 1].minute === pt.minute) continue;
    uniq.push(pt);
  }
  // ЯВНО пустой вход («minutes: []») — очистить, а не 400: так же принимает
  // setEntries() в прошивке, и именно это обещает диалог удаления последней
  // точки. Пустой РЕЗУЛЬТАТ от непустого входа остаётся ошибкой: normalize()
  // отбросил бы присланные точки одну за другой.
  if (hasPoints && minutes.length > 0 && !uniq.length) {
    return sendJson(res, 400, { ok: false, error: 'no valid points' });
  }

  SCHED.enabled = p.enabled === true;
  if (hasPoints) SCHED.points = uniq;
  SCHED.changes += 1;
  schedSnapshot();
  // Ответ ДО «записи во Flash», как на устройстве: принят — и только.
  return sendJson(res, 200, {
    ok: true, accepted: true, enabled: SCHED.enabled,
    // Как в handlePutSchedule(): без ключей точек в ответе — p.count, то есть 0.
    count: hasPoints ? uniq.length : 0,
    note: 'saved to flash after 5 s of idle',
  });
}

// Первичный снимок, чтобы /api/status отдавал поле schedule целиком.
schedSnapshot();

const ROUTES = {
  '/api/status': STATUS,
  '/api/settings': {
    setpoint: 25.0, hysteresis: 0.5, k: 0.5, autoMode: true, dirty: false,
    limits: { setpointMin: 10, setpointMax: 30, hysteresisMin: 0.1,
              hysteresisMax: 2, kMin: 0, kMax: 1 },
  },
  '/api/wifi': {
    connected: true, ssid: 'MyNet', ip: '192.168.1.50', mac: '02:00:00:01:02:03',
    mdns: 'thermostat', mdnsUrl: 'http://thermostat.local', rssi: -58,
    state: 'CONNECTED', apActive: true, apSsid: 'Thermostat-010203',
    apIp: '192.168.4.1', wlStatus: 'подключено', wlStatusCode: 3,
    hasPassword: true, fails: 0, staChannel: 6, apChannel: 6,
  },
  '/api/history': {
    heating: [{ index: 0, seconds: 2220, duration: '37 min' },
              { index: 1, seconds: 2340, duration: '39 min' }],
    cooling: [{ index: 0, seconds: 3060, duration: '51 min' },
              { index: 1, seconds: 3360, duration: '56 min' }],
    counts: { heating: 2, cooling: 2 },
    lastHeating: '00:37:00', lastCooling: '00:54:00',
    estimatedHeating: '00:37:28', estimatedCooling: '00:54:08',
    estimatedHeatingSeconds: 2248, estimatedCoolingSeconds: 3248,
    backupAvailable: true, minCyclesForBackup: 2, weights: [1, 2, 3, 4, 5],
    currentCycleSeconds: 4997, interruptedCycleSeconds: 0, rejected: 0,
  },
  '/api/graph': { intervalSec: 300, count: points.length, capacity: 288, points },
  '/api/graph/history': {
    intervalSec: 3600, count: hours.length, capacity: 144, saves: 3, hours,
  },
  '/api/sensors': {
    count: 2, onlineCount: 2,
    sensors: [
      { index: 0, rom: '28-FF0000000001', online: true, valid: true,
        raw: 23.45, filtered: 23.45, failures: 0, resolution: 12,
        state: true, slot: 0, absentScans: 0 },
      { index: 1, rom: '28-FF0000000002', online: true, valid: true,
        raw: 23.49, filtered: 23.49, failures: 0, resolution: 12,
        state: true, slot: 1, absentScans: 0 },
    ],
    recoverySamples: 0, recovering: false, skipFilters: false,
    outOfRangeErrors: 0, lossEvents: 0, oor0: 0, loss0: 0,
    oor1: 0, loss1: 0, readGlitches: 0, powerOnResets: 0,
    knownSlots: 2, rebinds: 2, registryEvictions: 0,
    stuckTrips: 0, stuckFalseAlarms: 0, stuckVerifying: false,
  },
  '/api/ping': { pong: true, uptime: 86400, mode: 3, ip: '192.168.1.50' },
  '/api/ble': {
    supported: true, bleAvailable: true, dropped: 0,
    preferred: { kind: 'ds18b20', mac: '' },
    active: { kind: 'ds18b20', mac: '', reason: 'ds_preferred' },
    devices: [
      { mac: 'A4:C1:38:12:34:56', name: 'Спальня', rssi: -65, tempC: 22.8, humidity: 45, batteryPct: 88, stale: false, ageSec: 4 },
      { mac: 'A4:C1:38:78:9A:BC', name: 'Кухня', rssi: -72, tempC: 24.1, humidity: 50, batteryPct: 92, stale: false, ageSec: 12 },
    ],
  },
  '/api/mqtt': {
    supported: true, enabled: false, host: '192.168.1.100', port: 1883,
    user: 'homeassistant', prefix: 'homeassistant', hasPassword: true,
    deviceId: 'thermostat-60e31a', state: 'DISCONNECTED', connected: false,
    published: 0, reconnects: 0, dropped: 0,
  },
};

const MIME = {
  '.html': 'text/html; charset=utf-8',
  '.css': 'text/css; charset=utf-8',
  '.js': 'application/javascript; charset=utf-8',
};

http.createServer((req, res) => {
  const url = req.url.split('?')[0];

  // --- расписание [v3]: метод зависит от ответа, поэтому раньше ROUTES ---
  if (url === '/api/schedule') {
    if (req.method === 'PUT' || req.method === 'POST') {
      let body = '';
      req.on('data', (c) => { body += c; });
      req.on('end', () => schedulePut(res, body));
      return;
    }
    return sendJson(res, 200, schedGetBody());
  }

  // PUT /api/settings: принять частичное обновление, как прошивка.
  // Обязан стоять ДО ROUTES: там '/api/settings' — GET-снимок, и PUT
  // попал бы в него по совпадению URL.
  if (url === '/api/settings' && (req.method === 'PUT' || req.method === 'POST')) {
    let body = '';
    req.on('data', (c) => { body += c; });
    req.on('end', () => {
      let p;
      try { p = JSON.parse(body); }
      catch (e) { return sendJson(res, 400, { ok: false, error: 'json parse error' }); }
      const st = ROUTES['/api/settings'];
      // Честность с прошивкой (api.cpp parseSettingsJson): setpoint/hysteresis/k
      // обязаны быть числом, иначе 400 no known fields.
      for (const k of ['setpoint', 'hysteresis', 'k']) {
        if (p[k] !== undefined && (typeof p[k] !== 'number' || !Number.isFinite(p[k]))) {
          return sendJson(res, 400, { ok: false, error: 'no known fields' });
        }
      }
      for (const k of ['setpoint', 'hysteresis', 'k', 'autoMode', 'utcOffsetMin']) {
        if (p[k] !== undefined) { st[k] = p[k]; STATUS[k] = p[k]; }
      }
      return sendJson(res, 200, {
        ok: true, accepted: true,
        settings: {
          setpoint: st.setpoint, hysteresis: st.hysteresis, k: st.k,
          autoMode: st.autoMode, utcOffsetMin: st.utcOffsetMin || 180,
        },
        note: 'saved to flash after 5 s of idle',
      });
    });
    return;
  }

  // [BUG-062] Тестовый роут: переключить режим для проверки тостов
  // (флажок NORMAL -> SAFE -> NORMAL). Только в моке, в прошивке его нет.
  // Тело: { mode?: 'SAFE MODE'|..., lastReason?: 4, stuckVerifying?: bool }.
  if (url === '/api/debug/mode' && (req.method === 'POST' || req.method === 'PUT')) {
    let body = '';
    req.on('data', (c) => { body += c; });
    req.on('end', () => {
      let p;
      try { p = JSON.parse(body); }
      catch (e) { return sendJson(res, 400, { ok: false, error: 'json parse error' }); }
      if (p.mode !== undefined) STATUS.mode = String(p.mode);
      if (p.modeCode !== undefined) STATUS.modeCode = p.modeCode;
      if (p.lastReason !== undefined) STATUS.lastReason = p.lastReason;
      if (p.stuckVerifying !== undefined) STATUS.stuckVerifying = !!p.stuckVerifying;
      if (p.wsSilent !== undefined) wsSilent = !!p.wsSilent;
      return sendJson(res, 200, {
        ok: true, mode: STATUS.mode, lastReason: STATUS.lastReason,
        stuckVerifying: STATUS.stuckVerifying, wsSilent: wsSilent,
      });
    });
    return;
  }

  if (ROUTES[url]) {
    res.writeHead(200, { 'Content-Type': 'application/json; charset=utf-8' });
    return res.end(JSON.stringify(ROUTES[url]));
  }


  if (url === '/api/export') {
    res.writeHead(200, {
      'Content-Type': 'application/json',
      'Content-Disposition': 'attachment; filename=thermostat-export.json',
    });
    return res.end(JSON.stringify({ mock: true, settings: STATUS }, null, 2));
  }

  if (url === '/update') {
    res.writeHead(200, { 'Content-Type': 'text/html; charset=utf-8' });
    return res.end('<!doctype html><meta charset=utf-8><body><h3>Форма OTA (мок)</h3></body>');
  }

  // Статика Web UI
  const rel = url === '/' ? 'index.html' : url.replace(/^\/+/, '');
  const p = path.resolve(ROOT, rel);
  if (p.startsWith(path.resolve(ROOT)) && fs.existsSync(p) && fs.statSync(p).isFile()) {
    // no-store: правки CSS/JS при разработке видны сразу. На устройстве
    // кэшированием рулит serveFile (?v= -> immutable), мок его не имитирует.
    res.writeHead(200, {
      'Content-Type': MIME[path.extname(p)] || 'text/plain',
      'Cache-Control': 'no-store',
    });
    return res.end(fs.readFileSync(p));
  }

  res.writeHead(404, { 'Content-Type': 'text/plain' });
  res.end('not found');
}).listen(8099, () => console.log('mock thermostat on http://127.0.0.1:8099 ROOT=' + ROOT));

// ---------------------------------------------------------------------------
//  Мок WebSocket на порту 81 — как у прошивки (src/port/ws.h: порт одинаков
//  на обеих платформах). Сервер только ШЛЁТ: после рукопожатия кадр-указание
//  {"snap":1,"refetch":1}, затем живой кадр раз в секунду с компактными
//  полями buildWsMessage(). Клиентские кадры читаются только ради close.
//  Без этого мока UI работал бы в вечном polling и живой путь (mergeLive)
//  оставался бы непроверенным.
// ---------------------------------------------------------------------------
const net = require('net');
const crypto = require('crypto');
const WS_GUID = '258EAFA5-E914-47DA-95CA-C5AB0DC85B11';

function wsFrame(text) {
  const p = Buffer.from(text, 'utf8');
  const n = p.length;
  let head;
  if (n < 126) { head = Buffer.from([0x81, n]); }
  else if (n < 65536) { head = Buffer.alloc(4); head[0] = 0x81; head[1] = 126; head.writeUInt16BE(n, 2); }
  else { head = Buffer.alloc(10); head[0] = 0x81; head[1] = 127; head.writeBigUInt64BE(BigInt(n), 2); }
  return Buffer.concat([head, p]);
}

let wsSeq = 0;
function wsLive() {
  const st = STATUS;
  return JSON.stringify({
    seq: ++wsSeq,
    t: st.temperature, tf: st.filteredTemperature, sp: st.setpoint,
    hy: st.hysteresis, k: st.k, r: st.relay, m: st.mode,
    cs: (st.currentCycleSeconds || 0) + 1, am: st.autoMode,
    s0: st.sensor0, s1: st.sensor1, rs: 0, rc: 0, bt: st.system.uptimeSeconds + wsSeq,
    ph: 'H', pd: 2248, pe: 600, pr: 1648, bs: false,
    lhv: st.lastHeatingSeconds, lcv: st.lastCoolingSeconds,
    s0t: st.sensors.raw0, s1t: st.sensors.raw1,
    s0o: st.sensors.online0, s1o: st.sensors.online1,
    s0f: 0, s1f: 0, sl0: 0, sl1: 1, crc0: 0, loss0: 0, crc1: 0, loss1: 0,
    fo: false, ol: false, dv: 0, do: -1, lr: st.lastReason || 0, sv: st.stuckVerifying ? 1 : 0,
    bc: 0, bv: 1, bl: 0, hf: st.system.freeHeap,
    cv: 1, ce: Math.floor(Date.now() / 1000),
    // Как в прошивке: при выключенном расписании activeSetpoint = ручная
    // уставка (schedule.activeSetpoint в моке заморожен в момент старта).
    as: (st.schedule && st.schedule.state === 'active' && st.schedule.count)
      ? st.schedule.activeSetpoint : st.setpoint,
    sc: st.schedule && st.schedule.state === 'active' ? 1 : 0, nc: 0,
  });
}

try {
  net.createServer((sock) => {
    let handshaken = false;
    let buf = Buffer.alloc(0);
    let timer = null;
    sock.on('data', (chunk) => {
      buf = Buffer.concat([buf, chunk]);
      if (!handshaken) {
        const end = buf.indexOf('\r\n\r\n');
        if (end < 0) return;
        const head = buf.slice(0, end).toString('latin1');
        const m = /Sec-WebSocket-Key:\s*(\S+)/i.exec(head);
        if (!m) { sock.destroy(); return; }
        const accept = crypto.createHash('sha1').update(m[1] + WS_GUID).digest('base64');
        sock.write('HTTP/1.1 101 Switching Protocols\r\n'
          + 'Upgrade: websocket\r\nConnection: Upgrade\r\n'
          + 'Sec-WebSocket-Accept: ' + accept + '\r\n\r\n');
        buf = buf.slice(end + 4);
        handshaken = true;
        sock.write(wsFrame('{"snap":1,"refetch":1}'));
        timer = setInterval(() => {
          if (wsSilent) return;   // [BUG-063] «питание снято»: кадр не уходит
          // Небольшой дрейф температуры, чтобы было видно живое обновление.
          STATUS.temperature = Math.round((STATUS.temperature + 0.01) * 100) / 100;
          sock.write(wsFrame(wsLive()));
        }, 1000);
        return;
      }
      // После рукопожатия клиентские кадры (ping/close) просто смотрим
      // на opcode: на close отвечаем close и закрываемся.
      if (buf.length >= 2) {
        const op = buf[0] & 0x0f;
        if (op === 0x8) { try { sock.end(Buffer.from([0x88, 0])); } catch (e) { /* сокет уже закрыт пиром — закрытие best-effort */ } }
        buf = Buffer.alloc(0);
      }
    });
    const bye = () => { if (timer) clearInterval(timer); };
    sock.on('close', bye);
    sock.on('error', bye);
  }).listen(81, () => console.log('mock websocket on ws://127.0.0.1:81'));
} catch (e) {
  console.warn('mock websocket disabled:', e.message);
}
