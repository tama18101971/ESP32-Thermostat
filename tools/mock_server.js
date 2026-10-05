// Локальный мок API термостата для проверки Web UI без железа.
// Отдаёт те же JSON, что и src/web/web.cpp, чтобы app.js работал без правок.
//
// Запуск:  node tools/mock_server.js     затем  http://127.0.0.1:8099
const http = require('http');
const fs = require('fs');
const path = require('path');

const ROOT = path.join(__dirname, '..', 'data');

const STATUS = {
  mode: 'NORMAL', modeCode: 1,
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
    crcErrors: 0,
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
const hours = [];
for (let i = 0; i < 144; i++) {
  const avg = 21.5 + Math.sin(i / 12) * 1.6;
  hours.push([5000 + i, Math.round(avg * 100), Math.round((avg - 0.6) * 100),
              Math.round((avg + 0.7) * 100), (i % 9 < 4) ? 2100 : 0, 1]);
}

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
              hysteresisMax: 10, kMin: 0, kMax: 1 },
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
    count: 2, onlineCount: 2, sensors: [], recoverySamples: 0,
    recovering: false, skipFilters: false, crcErrors: 0,
  },
  '/api/ping': { pong: true, uptime: 86400, mode: 3, ip: '192.168.1.50' },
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
    res.writeHead(200, { 'Content-Type': MIME[path.extname(p)] || 'text/plain' });
    return res.end(fs.readFileSync(p));
  }

  res.writeHead(404, { 'Content-Type': 'text/plain' });
  res.end('not found');
}).listen(8099, () => console.log('mock thermostat on http://127.0.0.1:8099'));
