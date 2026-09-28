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
