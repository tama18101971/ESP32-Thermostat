'use strict';
// Генерируется из data32/ скриптом scripts/gzip_data.py.

// ---- climate.js ----
'use strict';

const esp8266UI = globalThis.document?.documentElement?.dataset.platform === 'esp8266';

// Same-origin device API. Read routes are intentionally separate from commands.
function createTransport({
  onStatus = () => {}, onFrame = () => {}, onConnection = () => {},
  onAuth = () => {}, onReset = () => {},
  fetchImpl = globalThis.fetch.bind(globalThis),
  WebSocketImpl = globalThis.WebSocket,
  location = globalThis.location, now = () => performance.now(),
  timeoutMs = 7000, tickMs = 1000, readOnly = false,
} = {}) {
  const reads = new Set([
    '/api/ping', '/api/status', '/api/settings', '/api/schedule', '/api/sensors',
    '/api/graph', '/api/graph/history', '/api/history', '/api/wifi', '/api/export',
    ...(!esp8266UI ? ['/api/ble', '/api/mqtt'] : []),
  ]);
  const puts = new Map([
    ['/api/settings', '/api/settings'], ['/api/schedule', '/api/schedule'],
    ...(!esp8266UI ? [
      ['/api/mqtt', '/api/mqtt'], ['/api/ble/source', '/api/ble'], ['/api/ble/name', '/api/ble'],
    ] : []),
  ]);
  const actions = new Set([
    '/api/wifi/scan', '/api/reboot', '/api/ap/enable', '/api/factory-reset', '/api/update/confirm',
  ]);
  let key = '', running = false, busy = false, ota = false, observing = false;
  let generation = 0, revision = 0, bootEpoch = 0, lastSeq, lastUptime, socket, reconnect, tick;
  let lastFrame = -Infinity, lastGood = -Infinity, lastAttempt = -Infinity;
  let lastSync = -Infinity, opened = -Infinity, backoff = 1000, connection = '';
  let syncJob, readTail = Promise.resolve(), requestTail = Promise.resolve();
  const jobs = new Map();
  const tokenKey = 'th.auth.token';
  const validToken = value => /^[a-f0-9]{16}$/i.test(value) && !/^0{16}$/.test(value);

  try {
    const saved = globalThis.localStorage?.getItem(tokenKey);
    if (!readOnly && saved && validToken(saved)) key = saved.toLowerCase();
  } catch { /* Storage is optional. */ }

  // Keep every open tab in step when another tab enters or revokes the key.
  // The storage event is not fired in the tab that made the change, so its
  // existing setToken() path remains the single-tab notification.
  globalThis.addEventListener?.('storage', event => {
    if (readOnly || (event.key !== tokenKey && event.key !== null)) return;
    const next = event.newValue && validToken(event.newValue)
      ? event.newValue.toLowerCase() : '';
    if (next === key) return;
    key = next;
    onAuth(Boolean(key));
  });

  function setToken(value = '') {
    if (readOnly) return;
    if (value && !validToken(value)) {
      throw new Error('Проверьте 16 знаков ключа из Serial.');
    }
    key = value.toLowerCase();
    try {
      if (key) globalThis.localStorage?.setItem(tokenKey, key);
      else globalThis.localStorage?.removeItem(tokenKey);
    } catch { /* The current tab can still use the key. */ }
    onAuth(Boolean(key));
  }

  function request(path, options) {
    if (!esp8266UI) return sendRequest(path, options);
    const job = requestTail.then(() => sendRequest(path, options));
    requestTail = job.catch(() => {});
    return job;
  }

  async function sendRequest(path, {
    method = 'GET', body, command = false, html = false,
    timeout = timeoutMs, headers = {}, controller = new AbortController(),
  } = {}) {
    if (controller.signal.aborted) throw new DeviceError('Запрос отменён.');
    if (readOnly && method !== 'GET') throw new DeviceError('Проверочный интерфейс доступен только для чтения.');
    if (command && !key) throw new DeviceError('Введите ключ доступа.', 401);
    if (command) headers['X-Auth-Token'] = key;
    const timer = setTimeout(() => controller.abort(), timeout);
    try {
      const response = await fetchImpl(path, {
        method, body, headers, cache: 'no-store', redirect: 'error', signal: controller.signal,
      });
      if (response.status === 401 && command && headers['X-Auth-Token'] === key) setToken();
      if (!response.ok) {
        const kind = (response.headers.get('content-type') || '').includes('text/html') ? ' · HTML-ответ' : '';
        const messages = {
          400: 'Устройство отклонило параметры', 401: 'Ключ не принят. Введите его снова',
          403: 'Источник запроса запрещён', 404: 'Маршрут недоступен',
          409: 'На устройстве уже выполняется обновление', 413: 'Тело запроса слишком велико',
          503: 'Устройство занято',
        };
        const uncertain = command && response.status >= 500 && response.status !== 503;
        throw new DeviceError((messages[response.status] || 'Ошибка устройства') + ' (HTTP ' + response.status + ')' + kind, response.status, uncertain);
      }
      if (html) return await response.text();
      try {
        return await response.json();
      } catch (error) {
        if (controller.signal.aborted) throw error;
        throw new DeviceError('Устройство вернуло неполный JSON или HTML вместо JSON.', response.status, command);
      }
    } catch (error) {
      if (error instanceof DeviceError) throw error;
      throw new DeviceError(controller.signal.aborted ? 'Истекло время ожидания.' : 'Соединение прервано.', 0, command);
    } finally {
      clearTimeout(timer);
    }
  }

  function get(path) {
    if (!reads.has(path)) throw new Error('Маршрут чтения недоступен.');
    if (ota && !observing) return Promise.reject(new DeviceError('Чтение приостановлено на время OTA.'));
    if (jobs.has(path)) return jobs.get(path).promise;
    const controller = new AbortController();
    const job = {};
    job.cancel = () => controller.abort();
    job.promise = readTail.then(async () => {
      if (controller.signal.aborted) throw new DeviceError('Чтение отменено.');
      try {
        return await request(path, { controller });
      } catch (error) {
        if (error.status !== 503 || controller.signal.aborted) throw error;
        await new Promise(resolve => setTimeout(resolve, 550));
        if (controller.signal.aborted) throw new DeviceError('Чтение отменено.');
        return request(path, { controller });
      }
    }).finally(() => {
      if (jobs.get(path) === job) jobs.delete(path);
    });
    jobs.set(path, job);
    readTail = job.promise.catch(() => {});
    return job.promise;
  }

  async function once(confirmed, operation) {
    if (confirmed !== true) throw new DeviceError('Подтвердите действие.');
    if (busy) throw new DeviceError('Другая команда выполняется.');
    busy = true;
    try {
      return await operation();
    } finally {
      busy = false;
    }
  }

  async function put(path, payload, { confirmed, matches, acceptedOnly = false, onAccepted = () => {} } = {}) {
    if (!puts.has(path) || ota) throw new DeviceError('Запись сейчас недоступна.');
    const body = JSON.stringify(payload);
    if (new TextEncoder().encode(body).length > 1024) throw new DeviceError('Тело JSON превышает 1024 байта.', 413);
    return once(confirmed, async () => {
      const reply = await request(path, {
        method: 'PUT', command: true, body, headers: { 'Content-Type': 'application/json' },
      });
      if (reply?.accepted !== true) throw new DeviceError('Нет подтверждения приёма команды.', 0, reply?.ok !== false);
      onAccepted();
      if (acceptedOnly) return reply;
      const wifi = path === '/api/settings' && ['ssid', 'hostname', 'password', 'staChannel'].some(field => field in payload);
      const target = wifi ? '/api/wifi' : puts.get(path);
      const started = now();
      let snapshot;
      // Only GETs repeat. A readback verifies visible state, not authorship or persistence.
      for (const delay of [200, 500, 1100, 1900]) {
        await new Promise(resolve => setTimeout(resolve, delay));
        try {
          snapshot = await get(target);
          if (matches(snapshot)) return { target, snapshot, verified: true };
        } catch (error) {
          if (now() - started > timeoutMs) break;
        }
      }
      return { target, snapshot, verified: false };
    });
  }

  async function action(path, { confirmed } = {}) {
    if (!actions.has(path) || (ota && path !== '/api/update/confirm')) throw new DeviceError('Команда сейчас недоступна.');
    return once(confirmed, async () => {
      const reply = await request(path, { method: 'POST', command: true });
      if (path === '/api/update/confirm' && reply?.ok && reply?.relayRestored) {
        ota = observing = false;
        stop();
        start();
      }
      return reply;
    });
  }

  function publish() {
    const time = now();
    const kind = !running ? 'paused' : !observing && time - lastFrame < 10000 ? 'ws' :
      time - lastGood < 15000 ? 'poll' : 'offline';
    if (kind !== connection) {
      connection = kind;
      onConnection(kind);
    }
  }

  function sync() {
    if (!running) return Promise.resolve();
    if (syncJob) return syncJob;
    const gen = generation, marker = revision, boot = bootEpoch;
    lastAttempt = now();
    const job = get('/api/status').then(snapshot => {
      if (!running || gen !== generation || boot !== bootEpoch) return;
      if (typeof snapshot?.mode !== 'string' || typeof snapshot.temperatureValid !== 'boolean') return;
      lastSync = lastGood = now();
      onStatus(snapshot, marker !== revision && now() - lastFrame < 10000);
      publish();
      return snapshot;
    }).catch(() => publish()).finally(() => {
      if (syncJob === job) syncJob = undefined;
    });
    syncJob = job;
    return job;
  }

  function scheduleReconnect(gen) {
    if (reconnect !== undefined || gen !== generation || !running || observing) return;
    reconnect = setTimeout(() => {
      reconnect = undefined;
      connect(gen);
    }, backoff);
    backoff = Math.min(10000, backoff * 2);
  }

  function connect(gen) {
    if (!WebSocketImpl || !running || observing || gen !== generation) return;
    let ws;
    try {
      ws = new WebSocketImpl('ws://' + location.hostname + ':81/');
    } catch {
      scheduleReconnect(gen);
      return;
    }
    socket = ws;
    opened = now();
    ws.onmessage = event => {
      if (socket !== ws || gen !== generation) return;
      let frame;
      try { frame = JSON.parse(event.data); } catch { return; }
      if (frame?.snap || frame?.refetch) {
        void sync();
        return;
      }
      if (!Number.isInteger(frame?.seq) || !Number.isInteger(frame.bt) ||
          typeof frame.tv !== 'boolean' || typeof frame.m !== 'string' || typeof frame.r !== 'boolean') return;
      const rebooted = lastUptime !== undefined && (frame.bt < lastUptime ||
        lastFrame < opened && frame.seq < lastSeq && lastSeq - frame.seq < 0x80000000);
      if (!rebooted && lastSeq !== undefined && frame.seq <= lastSeq) {
        if (frame.seq === lastSeq || lastSeq - frame.seq < 0x80000000) return;
      }
      if (rebooted) {
        bootEpoch++;
        onReset();
        if (syncJob) void syncJob.then(() => sync());
        else void sync();
      }
      lastSeq = frame.seq;
      lastUptime = frame.bt;
      lastFrame = lastGood = now();
      revision++;
      backoff = 1000;
      onFrame(frame);
      publish();
    };
    ws.onclose = () => {
      if (socket === ws) socket = undefined;
      scheduleReconnect(gen);
    };
    ws.onerror = () => ws.close();
  }

  function stop() {
    running = false;
    generation++;
    clearInterval(tick);
    clearTimeout(reconnect);
    reconnect = undefined;
    const previous = socket;
    socket = undefined;
    if (previous) previous.close();
    for (const job of jobs.values()) job.cancel();
    jobs.clear();
    syncJob = undefined;
    lastFrame = lastGood = lastAttempt = lastSync = -Infinity;
    lastSeq = lastUptime = undefined;
    publish();
  }

  function start() {
    if (running || (ota && !observing)) return;
    running = true;
    const gen = ++generation;
    backoff = 1000;
    void sync();
    connect(gen);
    tick = setInterval(() => {
      const time = now();
      if (time - lastAttempt >= 5000 &&
          (time - lastSync >= 30000 || (time - lastFrame >= 10000 && time - lastSync >= 5000))) void sync();
      if (socket && time - Math.max(opened, lastFrame) > 15000) socket.close();
      publish();
    }, tickMs);
  }

  function prepareOTA({ confirmed } = {}) {
    if (ota) throw new DeviceError('Сессия OTA уже открыта.');
    if (!key) throw new DeviceError('Введите ключ доступа.', 401);
    return once(confirmed, async () => {
      ota = true;
      stop();
      try {
        const html = await request('/update', { command: true, html: true });
        return parseOTA(html);
      } catch (error) {
        if ([401, 403, 404].includes(error.status)) {
          ota = false;
          start();
        }
        throw error;
      }
    });
  }

  function uploadOTA(file, { confirmed, fs, format, chipId }) {
    if (!ota || observing) throw new DeviceError('Сначала откройте режим OTA.');
    return once(confirmed, async () => {
      await validateOTAFile(file, fs, format, chipId);
      const headers = {};
      let body = file;
      if (format.upload === 'raw') {
        headers['Content-Type'] = 'application/octet-stream';
        headers['X-File-Name'] = file.name.replace(/[^a-zA-Z0-9_.-]/g, '_').slice(-100);
      } else {
        body = new FormData();
        body.append('firmware', file);
      }
      const html = await request('/api/update' + (fs ? '?fs=1' : ''), {
        method: 'POST', command: true, html: true, body, headers, timeout: 180000,
      });
      const expected = fs ? 'Файловая система обновлена.' : 'Прошивка установлена.';
      if (!html.includes('<h3>' + expected + ' Перезагрузка...</h3>')) {
        throw new DeviceError('Ответ сервера не подтвердил завершение загрузки.', 200, true);
      }
    });
  }

  function observeOTA() {
    if (!ota || busy || observing) return;
    observing = true;
    start();
  }

  function resumeAfterOTA(snapshot) {
    if (!ota || !observing || snapshot?.otaLocked !== false) return false;
    ota = observing = false;
    stop();
    start();
    return true;
  }

  return {
    scanStatus: () => request('/api/wifi/scan?status=1', { command: true }),
    get, put, action, sync, start, stop, setToken, prepareOTA, uploadOTA, observeOTA, resumeAfterOTA,
    hasToken: () => Boolean(key), inOTA: () => ota, refreshConnection: publish,
  };
}

class DeviceError extends Error {
  constructor(message, status = 0, uncertain = false) {
    super(message);
    this.status = status;
    this.uncertain = uncertain;
  }
}

function parseOTA(html) {
  // The device emits dataset assignments as source text. Nothing in this response is executed.
  const platform = html.match(/f\.dataset\.platform='(esp32|esp8266)'/)?.[1];
  const fssize = Number(html.match(/f\.dataset\.fssize='([0-9]+)'/)?.[1]);
  const upload = html.match(/f\.dataset\.upload='(raw|multipart)'/)?.[1];
  const budgets = { esp32: 917504, esp8266: 2097152 };
  if (!platform || !upload || fssize !== budgets[platform]) {
    throw new DeviceError('Прошивка вернула неизвестный формат OTA. Проверьте состояние блокировки.', 200, true);
  }
  return { platform, fssize, upload };
}

async function validateOTAFile(file, fs, format, chipId) {
  if (!file || !/\.bin$/i.test(file.name)) throw new DeviceError('Выберите образ .bin.');
  const esp8266 = chipId === 'esp8266';
  const [minFirmware, maxFirmware, filesystemSize] = esp8266
    ? [200000, 1100000, 2097152] : [300000, 1550000, 917504];
  if (!format || !['raw', 'multipart'].includes(format.upload) ||
      format.platform !== (esp8266 ? 'esp8266' : 'esp32') || format.fssize !== filesystemSize ||
      (!esp8266 && ![0, 5].includes(chipId))) {
    throw new DeviceError('Профиль устройства не распознан.');
  }
  if (fs ? file.size !== filesystemSize : file.size < minFirmware || file.size > maxFirmware) {
    throw new DeviceError(fs ? 'LittleFS должен занимать ровно ' + filesystemSize.toLocaleString('ru-RU') + ' байт.'
      : 'Размер прошивки должен быть от ' + minFirmware.toLocaleString('ru-RU') + ' до ' + maxFirmware.toLocaleString('ru-RU') + ' байт.');
  }
  const header = new Uint8Array(await file.slice(0, fs ? 4096 : 24).arrayBuffer());
  if (fs) {
    const signature = new TextDecoder().decode(header).includes('littlefs');
    if (!signature) throw new DeviceError('В первом блоке отсутствует сигнатура LittleFS.');
  } else {
    // ESP8266 has an 8-byte image header and no chip ID. Its entry point is in Xtensa IRAM.
    const entry = new DataView(header.buffer).getUint32(4, true);
    const compatible = esp8266 ? entry >= 0x40100000 && entry < 0x40110000
      : (header[12] | (header[13] << 8)) === chipId && !(entry >= 0x40100000 && entry < 0x40110000);
    if (header[0] !== 0xe9 || !compatible) throw new DeviceError('Заголовок образа несовместим с чипом устройства.');
  }
}

// ---- graph.js ----
'use strict';

let graphRange = 'short';
let graphFetched;
const graphRoute = () => graphRange === 'long' ? '/api/graph/history' : '/api/graph';

const GRAPH_Y_PADDING_RATIO = 0.14;
const GRAPH_Y_MIN_THRESHOLD_C = 0.01;
const GRAPH_Y_FLAT_MARGIN_C = 0.005;
const GRAPH_DISCONNECTED_CENTI = -12700;
const GRAPH_MODES = ['boot', 'normal', 'backup', 'safe', 'freeze'];
const GRAPH_MODE_LABELS = {
  boot: 'Запуск', normal: 'Нормальный', backup: 'Резервное регулирование',
  safe: 'Защитный режим', freeze: 'Антизаморозка', unknown: 'Неизвестный режим',
};

const historicalMode = value => Number.isInteger(value) ? GRAPH_MODES[value] ?? 'unknown' : 'unknown';

function graphRows(source, long) {
  if (!Array.isArray(source)) return [];
  const rows = [];
  const limit = long ? 144 : 288;
  // Retain the newest chronological segment and the last record for a duplicate slot.
  let nextTime = Infinity;
  for (let i = source.length - 1; i >= 0 && rows.length < limit; i--) {
    const row = source[i];
    if (!Array.isArray(row) || row.length < 6 || !Number.isInteger(row[0]) || row[0] < 0) continue;
    if (row[0] > nextTime) break;
    if (row[0] === nextTime) continue;
    rows.push(row);
    nextTime = row[0];
  }
  return rows.reverse();
}

function graphRelayTotals(rows, long, interval) {
  let on = 0, off = 0, hasData = false;
  if (long) {
    for (const row of rows) {
      const seconds = row[4];
      if (!Number.isInteger(seconds) || seconds < 0 || seconds > 3600) continue;
      on += seconds;
      off += 3600 - seconds;
      hasData = true;
    }
  } else {
    for (let i = 0; i < rows.length - 1; i++) {
      const state = rows[i][4], seconds = rows[i + 1][0] - rows[i][0];
      if ((state !== 0 && state !== 1) || seconds <= 0 || seconds > interval * 1.5) continue;
      if (state) on += seconds;
      else off += seconds;
      hasData = true;
    }
  }
  return hasData ? { on, off } : { on: NaN, off: NaN };
}

function graphRelayTime(seconds) {
  if (!Number.isFinite(seconds)) return '—';
  if (seconds === 0) return '0 мин';
  const minutes = Math.round(seconds / 60);
  if (minutes < 60) return (seconds % 60 ? fmt(seconds / 60, 1) : minutes) + ' мин';
  const hours = Math.floor(minutes / 60), remainder = minutes % 60;
  return hours + ' ч' + (remainder ? ' ' + remainder + ' мин' : '');
}

function graphRelayUsage(source) {
  const { onMinutes, offMinutes } = source?.relayUsage ?? {};
  if (!Number.isInteger(onMinutes) || onMinutes < 0 ||
      !Number.isInteger(offMinutes) || offMinutes < 0 || onMinutes + offMinutes > 1440) return undefined;
  return { on: onMinutes * 60, off: offMinutes * 60 };
}

function graphRelayCards({ on, off }) {
  return stat('Реле включено', graphRelayTime(on), 'hot') + stat('Реле выключено', graphRelayTime(off), 'ice');
}

function usagePeriod(usage) {
  if (!usage) return 'До 24 часов';
  const elapsed = usage.on + usage.off;
  return elapsed === 86400 ? 'Последние 24 часа' : 'С запуска · ' + (elapsed ? graphRelayTime(elapsed) : 'меньше минуты');
}

function graphExtremes(plot, long) {
  const values = column => (long ? plot.rows.filter(r => r[5] === 1).map(r => centi(r[column])) : plot.raw).filter(Number.isFinite);
  return [Math.min(...values(2)), Math.max(...values(3))];
}

function daySummary(source) {
  const daily = graphRelayUsage(source);
  return daily ? `<div class="daily"><span>${usagePeriod(daily)}</span>
    <b class="hot">Вкл. ${graphRelayTime(daily.on)}</b><b class="ice">Выкл. ${graphRelayTime(daily.off)}</b></div>` : '';
}

const centi = value => Number.isInteger(value) && value > -32767 && value <= 32767 &&
  value !== GRAPH_DISCONNECTED_CENTI ? value / 100 : NaN;

function graphValues(rows, long, interval) {
  // Short history is written only on a measuredFresh_ tick, including recovery.
  // The hourly route uses column 5 for temperature presence instead of mode.
  const raw = rows.map(row => !long || row[5] === 1 ? centi(row[1]) : NaN);
  if (long) return { raw, display: raw };
  const adjacent = i => i > 0 && i < rows.length - 1 &&
    rows[i][0] - rows[i - 1][0] <= interval * 1.5 &&
    rows[i + 1][0] - rows[i][0] <= interval * 1.5;
  const cleaned = raw.map((current, i) => {
    if (!adjacent(i) || !Number.isFinite(current)) return current;
    const left = raw[i - 1], right = raw[i + 1];
    if (!Number.isFinite(left) || !Number.isFinite(right)) return current;
    const mid = (left + right) / 2;
    const isolated = Math.abs(left - right) <= .25 && Math.abs(current - mid) > .4 &&
      (current - Math.max(left, right) > .3 || Math.min(left, right) - current > .3);
    return isolated ? mid : current;
  });
  const display = cleaned.map((current, i) => adjacent(i) &&
    [current, cleaned[i - 1], cleaned[i + 1]].every(Number.isFinite)
    ? (cleaned[i - 1] + 6 * current + cleaned[i + 1]) / 8 : current);
  return { raw, display };
}

function buildModeIntervals(rows, interval) {
  const intervals = [];
  rows.forEach((row, i) => {
    const mode = historicalMode(row[5]);
    if (mode === 'normal') return;
    // The timestamp is the start of the uptime slot containing the sample.
    const startTime = row[0], endTime = Math.min(startTime + interval, rows[i + 1]?.[0] ?? Infinity);
    const previous = intervals.at(-1);
    if (previous?.mode === mode && previous.endTime === startTime) {
      previous.endTime = endTime;
      previous.sampleCount++;
    } else {
      intervals.push({ startTime, endTime, mode, sampleCount: 1 });
    }
  });
  return intervals;
}

function renderModeIntervals(intervals, timeX, left, right, top, bottom, compact) {
  if (!intervals.length) return '';
  const clip = compact ? 'homeModeClip5' : 'historyModeClip5';
  const shapes = intervals.map(({ startTime, endTime, mode }) => {
    const x = timeX(startTime), width = Math.min(right, timeX(endTime)) - x;
    return width > 0
      ? `<rect class="mode5 ${mode}" x="${x}" y="${top}" width="${width}" height="${bottom - top}"/>`
      : `<line class="mode5 ${mode}" x1="${x}" x2="${x}" y1="${top}" y2="${bottom}"
        vector-effect="non-scaling-stroke" stroke-width="2"/>`;
  }).join('');
  return `<defs><clipPath id="${clip}"><rect x="${left}" y="${top}" width="${right - left}" height="${bottom - top}"/></clipPath></defs>
    <g class="modes5" clip-path="url(#${clip})" aria-hidden="true">${shapes}</g>`;
}

function computeTemperatureDomain(temperatures, setpoints = []) {
  let min = Infinity, max = -Infinity;
  for (const series of [temperatures, setpoints]) {
    for (const value of series) {
      if (!Number.isFinite(value)) continue;
      min = Math.min(min, value);
      max = Math.max(max, value);
    }
  }
  if (min === Infinity) return null;

  // Adjacent centidegrees can subtract to just below 0.01 in binary floating point.
  const tolerance = Number.EPSILON * Math.max(1, Math.abs(min), Math.abs(max));
  if (max - min < GRAPH_Y_MIN_THRESHOLD_C - tolerance) {
    min -= GRAPH_Y_FLAT_MARGIN_C;
    max += GRAPH_Y_FLAT_MARGIN_C;
  }
  const padding = (max - min) * GRAPH_Y_PADDING_RATIO;
  return { yMin: min - padding, yMax: max + padding };
}

function graphPath(rows, values, x, y, interval, step = false, baseline) {
  let path = '', previous, area = '', start, firstX;
  function endRun() {
    if (previous && !step && Number.isFinite(baseline)) {
      area += path.slice(start) + `V${baseline}H${firstX}Z`;
    }
    previous = undefined;
  }
  const isolated = [];
  rows.forEach((row, i) => {
    const value = values[i];
    if (!Number.isFinite(value)) {
      endRun();
      return;
    }
    if (previous && row[0] - previous.time > interval * 1.5) endRun();
    const px = x(row), py = y(value);
    if (!previous) {
      start = path.length;
      firstX = px;
      path += `M${px} ${py} `;
      if (!Number.isFinite(values[i + 1]) || rows[i + 1][0] - row[0] > interval * 1.5) isolated.push([px, py]);
    } else if (step) {
      path += `H${px} V${py} `;
    } else {
      const dx = (px - previous.x) / 3, dy = (py - previous.y) * .15;
      path += `C${previous.x + dx} ${previous.y + dy} ${px - dx} ${py - dy} ${px} ${py} `;
    }
    previous = { time: row[0], x: px, y: py };
  });
  endRun();
  return { path, isolated, area };
}

function graphPlot(source, long, compact = false) {
  const rows = graphRows(long ? source?.hours : source?.points, long);
  if (!rows.length) return;
  const sampleInterval = source.intervalSec;
  const interval = long ? 1 : Number.isFinite(sampleInterval) && sampleInterval > 0 ? sampleInterval : 300;
  const { raw, display } = graphValues(rows, long, interval);
  const targets = long ? [] : rows.map(row => centi(row[3]));
  const domain = computeTemperatureDomain(display, targets);
  const modeIntervals = long ? [] : buildModeIntervals(rows, interval);
  const modes = [...new Set(modeIntervals.map(({ mode }) => mode))];
  const [width, height, left, right, top, bottom, relayY, axisY, lines] =
    compact ? [390, 143, 6, 376, 14, 105, 115, 137, 3] : [770, 290, 6, 756, 17, 230, 248, 280, 5];
  const start = rows[0][0], span = rows.at(-1)[0] - start;
  const timeX = time => span ? left + (time - start) / span * (right - left) : (left + right) / 2;
  const x = row => timeX(row[0]);
  const shade = compact ? 'dayShade' : 'plotShade';
  let grid = '', axis = '', curves = '';
  if (domain) {
    const { yMin, yMax } = domain;
    const range = yMax - yMin, intervals = lines - 1;
    const y = value => top + (yMax - value) / range * (bottom - top);
    const ticks = Array.from({ length: lines }, (_, i) => yMax - range * i / intervals);
    const decimals = range / intervals >= 0.1 ? 1 : 2;
    let labels = ticks.map(value => fmt(value, decimals));
    if (new Set(labels).size < lines) labels = ticks.map(value => fmt(value, decimals + 1));
    grid = ticks.map(value => `<path d="M${left} ${y(value)}H${right}" stroke="var(--line)"/>`).join('');
    axis = labels.map((label, i) => `<span style="top:${y(ticks[i]) / height * 100}%">${label}°</span>`).join('');
    const line = (data, color, step = false) => {
      const { path, isolated, area } = graphPath(rows, data, x, y, interval, step, bottom);
      if (!path) return '';
      return (area ? `<path d="${area}" fill="url(#${shade})"/>` : '') + `<path class="curve5" d="${path}" stroke="${color}" stroke-width="${step ? 1.25 : 1.35}"
        ${step ? 'stroke-dasharray="6 4"' : ''} fill="none" stroke-linecap="round" stroke-linejoin="round"/>` +
        isolated.map(([px, py]) => `<circle cx="${px}" cy="${py}" r="2.4" fill="${color}"/>`).join('');
    };
    curves = line(display, 'var(--chart-temperature)') +
      (long ? '' : line(targets, 'var(--chart-target)', true));
  }
  const relayWidth = Math.max(1, Math.min(span ? 40 : 10, (right - left) * interval / (span + interval) * .92));
  const relay = rows.map(row => {
    const state = row[4];
    if (long ? !Number.isInteger(state) || state < 0 || state > 3600 : state !== 0 && state !== 1) return '';
    const opacity = long ? Math.min(1, state / 3600) : state === 1 ? .85 : .08;
    const x0 = x(row) - relayWidth / 2;
    const bar = `<rect x="${x0}" y="${relayY}" width="${relayWidth}" height="${compact ? 5 : long ? 11 : 9}"
      rx="${long ? 0 : 1}" fill="var(--chart-relay)" opacity="${opacity}"/>`;
    // A solid baseline keeps short on-times visible at one or two pixels per hour.
    return long && state > 0 ? bar + `<rect x="${x0}" y="${relayY + 9}" width="${relayWidth}" height="2" fill="var(--heat)"/>` : bar;
  }).join('');
  const last = x(rows.at(-1));
  const svg = `<svg ${compact ? '' : 'id="plot5"'} class="${compact ? 'graph' : 'graph5'}" viewBox="0 0 ${width} ${height}"
    preserveAspectRatio="none"
    role="img" aria-label="Температура${long ? '' : ', уставка'}, реле${modes.length ? ' и режимы работы' : ''}">
    <defs><linearGradient id="${shade}" x1="0" x2="0" y1="0" y2="1">
      <stop stop-color="var(--chart-temperature)" stop-opacity=".32"/>
      <stop offset="1" stop-color="var(--chart-temperature)" stop-opacity=".012"/></linearGradient></defs>
    ${renderModeIntervals(modeIntervals, timeX, left, right, top, bottom, compact)}${grid}${curves}${relay}
    <line id="${compact ? 'homeCursor' : 'cursor5'}" x1="${last}" x2="${last}" y1="${top}" y2="${relayY + 8}"
      stroke="var(--muted)" stroke-dasharray="3 5" hidden/>
    </svg>`;
  const chart = `<div class="graphframe5${compact ? ' compact' : ''}" style="aspect-ratio:${width}/${height}">
    ${domain ? `<div class="graphaxis5" aria-hidden="true">${axis}</div>` : ''}
    ${svg}
    <div class="graph-point" id="${compact ? 'homePoint' : 'pointinfo5'}" hidden></div>
    <div class="time-axis" aria-hidden="true">${Array.from({ length: 5 }, (_, i) => {
      const elapsed = Math.round(span * i / 4);
      const label = !span ? (i === 2 ? '—' : '') : long ? elapsed + ' ч' : Math.floor(elapsed / 3600) + ':' + String(Math.floor(elapsed / 60) % 60).padStart(2, '0');
      return `<span>${label}</span>`;
    }).join('')}</div>
    ${domain ? '' : '<p class="graphnodata5">Нет температурных данных</p>'}</div>`;
  return { chart, rows, x, raw, width, left, right, interval, modes };
}

function graphLegend(long, modes) {
  const modeKeys = modes.map(mode =>
    `<span><i class="mode5 ${mode}"></i>${GRAPH_MODE_LABELS[mode]}</span>`).join('');
  return `<div class="legend5 static-legend5"><span><i style="background:var(--chart-temperature)"></i>Температура</span>
    ${long ? '' : '<span><i style="background:none;border-top:2px dashed var(--chart-target)"></i>Уставка</span>'}
    <span><i style="background:var(--chart-relay)"></i>Реле</span>${modeKeys}</div>`;
}

const graphModeNote = 'Цвет отмечает режим в записанных слотах. Точное время переключения неизвестно.';

function graphView() {
  const long = graphRange === 'long';
  const route = graphRoute(), source = required(route);
  const heading = '<h1>Графики</h1>';
  const tabs = `<div class="actions5 ranges" role="group" aria-label="Период графика">
    <button class="btn5" data-range="short" aria-pressed="${!long}">До 24 часов</button>
    <button class="btn5" data-range="long" aria-pressed="${long}">До 6 суток</button></div>`;
  const plot = source && graphPlot(source, long);
  const cursor = $('chartcursor5');
  const selectedTime = cursor && cursor.value !== cursor.max &&
    $('page5').querySelector(`[data-range="${graphRange}"][aria-pressed=true]`) ? Number(cursor.dataset.time) : NaN;
  const bind = () => {
    $('page5').querySelectorAll('[data-range]').forEach(button => button.onclick = () => {
      if (graphRange === button.dataset.range) return;
      graphRange = button.dataset.range;
      pageGeneration++;
      renderPage(true);
      $('page5').querySelector('[aria-pressed=true]')?.focus();
      void refreshPage();
    });
    if (plot) bindGraph(plot, long, selectedTime);
  };
  const measuredRelay = long ? undefined : graphRelayUsage(source);
  const relayNote = 'Время реле рассчитано по переключениям с запуска, максимум за 24 часа.';
  if (!plot) {
    const empty = source ? '<p class="empty5">Нет данных для графика.</p>' : loadMessage(route);
    const summaries = measuredRelay
      ? `<h2>${usagePeriod(measuredRelay)}</h2><p class="note5">${relayNote}</p><div class="split5 compactstats5">${graphRelayCards(measuredRelay)}</div>` : '';
    return { html: heading + tabs + empty + summaries + (long ? daySummary(required('/api/graph')) : ''), bind };
  }
  const [min, max] = graphExtremes(plot, long);
  const relayTotals = measuredRelay ?? graphRelayTotals(plot.rows, long, plot.interval);
  const error = failures.get(route);
  return {
    html: `<div class="graph-head">${heading}${tabs}</div>
      <h2>${long ? 'Часовой архив · ' + plot.rows.length + ' из 144 ч' : usagePeriod(measuredRelay)}</h2>
      ${graphLegend(long, plot.modes)}
      <div class="plot5">${plot.chart}<input class="range5" id="chartcursor5" aria-label="Выбрать точку графика"
      type="range" min="0" max="${plot.rows.length - 1}" value="${plot.rows.length - 1}">
      </div>
      <div class="split5 compactstats5 graph-summary5">${stat('Минимум', deg(min))}${stat('Максимум', deg(max))}
      ${graphRelayCards(relayTotals)}</div>
      <p class="note5">${long ? 'Средняя температура за час. Яркость полосы показывает долю часа с включённым реле. Итоги по сохранённым часам.' :
        'Шаг 5 минут. ' + (measuredRelay ? relayNote : 'Время реле оценено по соседним точкам.')}
        ${plot.modes.length ? graphModeNote : ''}</p>
      ${error ? loadMessage(route) : ''}
      ${long ? daySummary(required('/api/graph')) : ''}
      <button class="back" data-page5="history">История циклов ›</button>`,
    bind,
  };
}

function bindGraph(plot, long, selectedTime, compact = false) {
  const cursor = $(compact ? 'homeRange' : 'chartcursor5');
  const svg = compact ? $('graphDetail').querySelector('svg') : $('plot5');
  const marker = $(compact ? 'homeCursor' : 'cursor5'), info = $(compact ? 'homePoint' : 'pointinfo5');
  const clock = liveStatus();
  const first = plot.rows[0][0], span = plot.rows.at(-1)[0] - first;
  if (fresh() && clock.clock.valid) {
    svg.parentElement.querySelectorAll('.time-axis span').forEach((label, index) => {
      if (!span && index !== 2) return;
      const t = first + Math.round(index * span / 4);
      const stamp = long ? clock.clock.graphTimeKnown && at((clock.clock.graphBaseEpochHour + t) * 3600, 0)
        : at(clock.clock.epochUtc - (clock.system.uptimeSeconds - t), clock.clock.utcOffsetMin);
      if (stamp && stamp !== '—') label.textContent = long && span >= 72 ? stamp.slice(8, 10) + '.' + stamp.slice(5, 7) : stamp.slice(11, 16);
    });
  }
  const moveCursor = x => {
    marker.setAttribute('x1', x);
    marker.setAttribute('x2', x);
  };
  const select = () => {
    const index = Number(cursor.value), sample = plot.rows[index], x = plot.x(sample);
    cursor.dataset.time = sample[0];
    moveCursor(x);
    const s = liveStatus();
    const epoch = long && s.clock.graphTimeKnown && s.clock.graphBaseEpochHour
      ? (s.clock.graphBaseEpochHour + sample[0]) * 3600
      : !long && s.clock.valid ? s.clock.epochUtc - (s.system.uptimeSeconds - sample[0]) : null;
    const stamp = Number.isFinite(epoch) && epoch > 0 && s.clock.valid && fresh() ? at(epoch, long ? 0 : s.clock.utcOffsetMin) : '—';
    const note = stamp !== '—'
      ? stamp.slice(8, 10) + '.' + stamp.slice(5, 7) + ' · ' + stamp.slice(11, 16)
      : long ? 'Час ' + sample[0] : '+' + (sample[0] - plot.rows[0][0]) / 60 + ' мин';
    const measured = Number.isFinite(plot.raw[index]) ? deg(plot.raw[index]) : 'Нет данных';
    const relay = long ? Number.isInteger(sample[4]) && sample[4] >= 0 && sample[4] <= 3600 ? `Вкл. ${graphRelayTime(sample[4])} · выкл. ${graphRelayTime(3600 - sample[4])}` : 'Реле — Нет данных'
      : 'реле ' +
        (sample[4] === 1 ? 'вкл.' : sample[4] === 0 ? 'выкл.' : '— Нет данных');
    const target = long ? '' : `<span>Уставка ${deg(centi(sample[3]))}</span>`;
    const mode = long ? '' : ' · ' + GRAPH_MODE_LABELS[historicalMode(sample[5])];
    const hour = long && sample[5] === 1 ? `<span>Мин. ${deg(centi(sample[2]))} · макс. ${deg(centi(sample[3]))}</span>` : '';
    info.innerHTML = `<span>${escapeHTML(note)}</span> <strong>${measured}</strong> ${target}
      <div>${relay}${mode}</div> ${hour}`;
    cursor.setAttribute('aria-valuetext', info.textContent);
  };
  let dismiss;
  const reveal = open => {
    clearTimeout(dismiss);
    marker.toggleAttribute('hidden', !open);
    info.hidden = !open;
    if (open) info.classList.toggle('below', svg.getBoundingClientRect().top < info.offsetHeight + 8);
  };
  const dismissLater = () => { dismiss = setTimeout(() => reveal(false), 5000); };
  cursor.oninput = () => { select(); reveal(true); dismissLater(); };
  if (Number.isFinite(selectedTime)) {
    const index = plot.rows.findIndex(row => row[0] >= selectedTime);
    if (index >= 0) cursor.value = index;
  }
  select();
  const selectPointer = event => {
    const bounds = svg.getBoundingClientRect();
    const x = Math.max(plot.left, Math.min(plot.right, (event.clientX - bounds.left) / bounds.width * plot.width));
    const rows = plot.rows;
    const next = rows.findIndex(row => plot.x(row) > x);
    let index = next < 0 ? rows.length - 1 : Math.max(0, next - 1);
    if (next > 0) {
      const start = plot.x(rows[index]), end = plot.x(rows[next]);
      const gap = rows[next][0] - rows[index][0];
      if (gap > plot.interval * 1.5 && x >= start + (end - start) * plot.interval / gap) {
        moveCursor(x);
        info.innerHTML = '<span>Пропуск истории</span><strong>Нет записи</strong>';
        return;
      }
      // A shaded slot owns its tooltip. Keep nearest-point selection within ordinary runs.
      if (gap <= plot.interval * 1.5 &&
          (long || [rows[index], rows[next]].every(row => historicalMode(row[5]) === 'normal')) &&
          x - start > end - x) index = next;
    }
    cursor.value = index;
    select();
  };
  cursor.onfocus = () => reveal(true);
  cursor.onblur = () => reveal(false);
  cursor.onkeydown = e => { if (e.key === 'Escape') reveal(false); };
  svg.onpointerleave = e => { if (e.pointerType === 'mouse') reveal(false); };
  svg.onpointercancel = () => reveal(false);
  svg.onpointerdown = svg.onpointermove = e => {
    if (e.pointerType !== 'mouse' && !e.buttons) return;
    selectPointer(e);
    reveal(true);
    if (e.pointerType !== 'mouse') dismissLater();
  };
}

function renderHomeGraph() {
  const source = required('/api/graph');
  const plot = source && graphPlot(source, false, true);
  const measured = graphRelayUsage(source);
  const daily = measured || (plot && graphRelayTotals(plot.rows, false, plot.interval));
  setText('graphPeriod', usagePeriod(measured));
  const error = failures.get('/api/graph');
  const [low, high] = plot ? graphExtremes(plot, false) : [];
  const summary = `<div class="summary-stats">
    ${plot ? `<span>Мин. <b>${deg(low)}</b></span><span>Макс. <b>${deg(high)}</b></span>` : ''}
    ${daily ? `<span>Включено <b class="hot">${graphRelayTime(daily.on)}</b></span>
    <span>Выключено <b class="ice">${graphRelayTime(daily.off)}</b></span>` : ''}</div>`;
  $('graphDetail').innerHTML = (error ? `<p class="note5">${escapeHTML(error)}</p>` : '') +
    (plot ? graphLegend(false, plot.modes) + plot.chart +
      `<input class="home-range" id="homeRange" aria-label="Точка суточного графика" type="range"
        min="0" max="${plot.rows.length - 1}" value="${plot.rows.length - 1}">` :
      `<p class="empty5">${source ? 'Нет записей температуры.' : 'Запрашиваем данные…'}</p>`) + summary + (plot && !measured ? '<small class="note5">Время реле оценено по соседним точкам графика.</small>' : '');
  if (plot) bindGraph(plot, false, undefined, true);
}

// ---- history.js ----
'use strict';

function backupPrediction(history, status) {
  const b = status?.backup || {};
  const active = status?.mode === 'SENSOR BACKUP';
  const heat = active ? b.scheduleHeatingSeconds : b.estimatedHeatingSeconds ?? history.estimatedHeatingSeconds;
  const cool = active ? b.scheduleCoolingSeconds : b.estimatedCoolingSeconds ?? history.estimatedCoolingSeconds;
  const available = active || (b.available ?? history.backupAvailable);
  if (!available) return '<p class="note5">Для расчёта недостаточно завершённых циклов.</p>';
  if (!Number.isSafeInteger(heat) || !Number.isSafeInteger(cool) || !heat || !cool)
    return '<p class="note5">Нет данных для расчёта.</p>';
  return `<div class="split5 phases">
      ${stat('Нагрев', phaseTime(heat), 'hot') }
      ${stat('Охлаждение', phaseTime(cool), 'ice')}
      ${stat('Полный цикл', phaseTime(heat + cool))}</div>
      <div class="balance"><i style="width:${100 * heat / (heat + cool)}%"></i></div>
      <p class="note5">${active ? 'Расписание при входе в резерв.' : 'Прогноз при отказе датчиков сейчас с учётом текущей фазы.'}</p>`;
}

function updateBackupCycle(s) {
  const prediction = $('backupPrediction');
  if (prediction) {
    const html = backupPrediction(required('/api/history') || {}, fresh() ? s : null);
    if (prediction.dataset.value !== html) {
      prediction.innerHTML = html;
      prediction.dataset.value = html;
    }
  }
  const box = $('backupLive');
  if (!box) return;
  const b = s.backup;
  const phase = backupPhase(b);
  const active = fresh() && s.mode === 'SENSOR BACKUP';
  const live = active ? row(b.coldStart ? 'Холодный старт' : 'Текущая фаза',
    [phase.name, b.suspended ? 'приостановлена' : 'осталось ' + phaseTime(phase.remaining)].filter(Boolean).join(' · ')) : '';
  if (box.dataset.value !== live) {
    box.innerHTML = live;
    box.dataset.value = live;
  }
}

function historyView() {
  const route = '/api/history', history = required(route);
  const heading = title('05', 'История', 'Завершённые циклы и оценки резервного алгоритма.');
  if (!history || !Array.isArray(history.heating) || !Array.isArray(history.cooling)) return { html: heading + loadMessage(route) };
  const currentCycle = fresh() ? liveStatus().currentCycleSeconds : history.currentCycleSeconds;
  const max = Math.max(1, ...[...history.heating, ...history.cooling].map(cycle => Number(cycle.seconds) || 0));
  function cycles(entries, color) {
    if (!entries.length) return '<p class="empty5">Нет завершённых циклов.</p>';
    return entries.slice().reverse().map((cycle, i) => {
      const start = cycle.startEpoch > 0 ? cycle.startLocal : '';
      const end = cycle.endEpoch > 0 ? cycle.endLocal : '';
      const minutes = Math.round(cycle.seconds / 60);
      const elapsed = Number.isFinite(cycle.seconds)
        ? (minutes >= 60 ? Math.floor(minutes / 60) + ' ч ' : '') + minutes % 60 + ' мин'
        : '—';
      return `<div class="cycle5" title="${escapeHTML(start && end ? start + ' — ' + end : 'Время неизвестно')}">
        <span>${escapeHTML(start ? start.slice(11, 16) : '#' + (i + 1))}</span>
        <div class="bar5"><i style="width:${Number.isFinite(cycle.seconds) ? 100 * cycle.seconds / max : 0}%;background:${color}"></i></div>
        <strong>${elapsed}</strong></div>`;
    }).join('');
  }
  const daily = graphRelayUsage(required('/api/graph'));
  return { html: heading + `
    <div class="line5"><span>Текущая фаза</span><strong id="currentCycleLive">${phaseTime(currentCycle)}</strong></div>
    ${daily ? `<p class="muted5">${usagePeriod(daily)}</p><div class="split5 compactstats5">${graphRelayCards(daily)}</div>` : ''}
    <section class="section5 backup"><h2>Резервный цикл <small>SENSOR BACKUP</small></h2>
    <div id="backupPrediction">${backupPrediction(history, fresh() ? liveStatus() : null)}</div>
    <div id="backupLive"></div></section>
    <section class="section5"><h2>Нагрев</h2>${cycles(history.heating, '#d8a17b')}</section>
    <section class="section5"><h2>Охлаждение</h2>${cycles(history.cooling, '#bf733f')}</section>` };
}

// ---- schedule.js ----
'use strict';

function climateView() {
  const route = '/api/settings', settings = required(route);
  const heading = title('02', 'Климат', 'Настройка терморегулирования.');
  if (!settings?.limits) return { html: heading + loadMessage(route) };
  const fields = [
    ['setpoint', 'Ручная уставка', ' °C'], ['hysteresis', 'Гистерезис', ' °C'], ['k', 'Коэффициент k', ''],
  ];
  const limits = settings.limits;
  const range = ([key, label, units]) => `<div class="edit5">
    <label for="climate_${key}">${label}<output id="output_${key}">${fmt(settings[key])}${units}</output></label>
    <input id="climate_${key}" type="range" min="${Number(limits[key + 'Min'])}" max="${Number(limits[key + 'Max'])}"
      step=".01" value="${Number(settings[key])}">
    <div class="captionline muted5"><span>${fmt(limits[key + 'Min'])}${units}</span><span>${fmt(limits[key + 'Max'])}${units}</span></div></div>`;
  return {
    html: heading + `<div class="split5">${stat('Активная уставка', '<span id="activeLive">' + deg(liveStatus().schedule.activeSetpoint) + '</span>')}
      ${stat('Ручная уставка', deg(settings.setpoint))}</div>
      <fieldset data-write="climate" disabled><form id="climateForm">${range(fields[0])}
      <details id="climateAdvanced" class="advanced"><summary>Расширенные настройки</summary>${fields.slice(1).map(range).join('')}</details>
      <label class="line5"><span>Режим регулирования</span><select id="autoMode">
      <option value="true" ${settings.autoMode ? 'selected' : ''}>Автоматический</option>
      <option value="false" ${settings.autoMode ? '' : 'selected'}>Отключен</option></select></label>
      ${saveButton('Применить настройки')}</form></fieldset>
      <p class="note5">Активная уставка может задаваться расписанием. Нагревом управляет термостат.</p>`,
    bind() {
      for (const [key, , units] of fields) {
        $('climate_' + key).oninput = event => setText('output_' + key, fmt(event.target.valueAsNumber) + units);
      }
      $('climateForm').onsubmit = event => {
        event.preventDefault();
        const payload = {};
        for (const [key] of fields) {
          const value = $('climate_' + key).valueAsNumber;
          if (!Number.isFinite(value) || value < limits[key + 'Min'] || value > limits[key + 'Max']) {
            return setNotice('Значение вне диапазона устройства.');
          }
          if (!equals(value, settings[key])) payload[key] = value;
        }
        const autoMode = $('autoMode').value === 'true';
        if (autoMode !== settings.autoMode) payload.autoMode = autoMode;
        void save(route, payload, { climate: true, form: event.currentTarget });
      };
    },
  };
}

const minutesLabel = minute => String(Math.floor(minute / 60)).padStart(2, '0') + ':' + String(minute % 60).padStart(2, '0');

function scheduleChart(points) {
  const sorted = points.filter(p => Number.isInteger(p.minute) && Number.isFinite(p.temperature))
    .sort((a, b) => a.minute - b.minute);
  if (!sorted.length) return '<p class="empty5">Нет точек расписания.</p>';
  const values = sorted.map(p => p.temperature);
  const low = Math.min(...values) - .5, high = Math.max(...values) + .5;
  const x = minute => 40 + minute / 1440 * 690, y = temp => 15 + (high - temp) / (high - low) * 122;
  let path = `M40 ${y(sorted.at(-1).temperature)}`;
  sorted.forEach(p => { path += ` H${x(p.minute)} V${y(p.temperature)}`; });
  path += ' H730';
  return `<svg class="graph5" viewBox="0 0 750 170" role="img" aria-label="Суточный график уставки">
    ${[0, 6, 12, 18, 24].map(h => `<path d="M${x(h * 60)} 12V140" stroke="var(--line)"/>
      <text x="${x(h * 60)}" y="160" font-size="12" text-anchor="middle" fill="var(--muted)">${minutesLabel(h * 60)}</text>`).join('')}
    <path d="${path} L730 140 H40 Z" fill="var(--accent)" opacity=".08"/>
    <path d="${path}" stroke="var(--accent)" stroke-width="2.5" fill="none"/>
    ${sorted.map(p => `<circle cx="${x(p.minute)}" cy="${y(p.temperature)}" r="3.5" fill="var(--accent)"/>
      <text x="${Math.max(45, Math.min(710, x(p.minute) + 14))}" y="${y(p.temperature) - 8}" font-size="12"
        fill="var(--muted)">${fmt(p.temperature)}</text>`).join('')}</svg>`;
}

function scheduleView() {
  const route = '/api/schedule', settings = required(route);
  const heading = title('03', 'Расписание', 'Один суточный профиль, до восьми точек переключения.');
  if (!settings?.limits || !Array.isArray(settings.points)) return { html: heading + loadMessage(route) };
  const points = settings.points.map(p => ({ minute: p.minute, temperature: p.setpoint / 100 }));
  const { setpointMin: min, setpointMax: max, maxPoints: limit } = settings.limits;
  const next = settings.state === 'active' && settings.nextChange && settings.nextChangeLocal ? settings.nextChangeLocal.slice(11, 16) : '—';
  return {
    html: heading + `<div class="split5 schedule-summary">${stat('Активная уставка', '<span id="activeLive">' + deg(settings.activeSetpoint) + '</span>')}
      ${stat('Следующее переключение', escapeHTML(next))}</div>
      <div id="scheduleChart"></div><fieldset data-write disabled><form id="scheduleForm">
      <label class="line5"><span>Расписание</span><select id="scheduleOn">
      <option value="true" ${settings.enabled ? 'selected' : ''}>Включено</option>
      <option value="false" ${settings.enabled ? '' : 'selected'}>Отключено</option></select></label>
      <div class="captionline" style="margin-top:20px"><strong>Точки переключения</strong><span class="muted5" id="pointCount"></span></div>
      <div id="pointRows"></div><div class="actions5">
      <button type="button" class="btn5" id="addPoint">＋ Точка</button><button type="submit" class="btn5 primary">Сохранить</button></div></form></fieldset>
      <p class="note5">${escapeHTML(scheduleState(settings.state))} · ${settings.timeTrusted ? 'Время подтверждено' :
        settings.timeKnown ? 'Время известно, ожидается проверка' : 'Время неизвестно'}.${settings.dirty ? ' Запись во flash ожидается.' : ''}</p>`,
    bind() {
      const preview = () => { $('scheduleChart').innerHTML = scheduleChart(points); };
      function editors() {
        $('pointRows').innerHTML = points.map((p, i) => `<div class="schedrow5">
          <input type="time" aria-label="Время точки ${i + 1}" required value="${Number.isInteger(p.minute) ? minutesLabel(p.minute) : ''}">
          <input type="number" aria-label="Уставка точки ${i + 1}, °C" min="${Number(min)}" max="${Number(max)}"
            step=".01" required value="${Number.isFinite(p.temperature) ? p.temperature : ''}">
          <button type="button" class="btn5 schedule-delete5" aria-label="Удалить точку ${i + 1}">
            <svg width="18" height="18" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.8"
              stroke-linecap="round" stroke-linejoin="round" aria-hidden="true" focusable="false">
              <path d="M6 6L18 18M18 6L6 18"/>
            </svg></button></div>`).join('');
        setText('pointCount', points.length + ' / ' + limit);
        $('addPoint').disabled = points.length >= limit;
        [...$('pointRows').children].forEach((editor, i) => {
          const [time, temp, remove] = editor.children;
          time.oninput = () => {
            const [h, m] = time.value.split(':').map(Number);
            points[i].minute = h * 60 + m;
            preview();
          };
          temp.oninput = () => {
            points[i].temperature = temp.valueAsNumber;
            preview();
          };
          remove.onclick = () => {
            points.splice(i, 1);
            $('scheduleForm').dataset.edited = 'true';
            pageDirty = true;
            editors();
            updateControls();
            ($('pointRows').children[i]?.firstElementChild || $('addPoint')).focus();
          };
        });
        preview();
      }
      $('addPoint').onclick = () => {
        let time = 0;
        while (points.some(p => p.minute === time)) time += 30;
        points.push({ minute: time, temperature: liveStatus().setpoint ?? min });
        $('scheduleForm').dataset.edited = 'true';
        pageDirty = true;
        editors();
        updateControls();
        $('pointRows').lastElementChild.firstElementChild.focus();
      };
      $('scheduleForm').onsubmit = event => {
        event.preventDefault();
        const sorted = [...points].sort((a, b) => a.minute - b.minute);
        if (sorted.length > limit || sorted.some((p, i) => !Number.isInteger(p.minute) || p.minute < 0 || p.minute > 1439 ||
            sorted[i - 1]?.minute === p.minute || !Number.isFinite(p.temperature) || p.temperature < min || p.temperature > max)) {
          return setNotice('Укажите разные времена и уставки в допустимом диапазоне.');
        }
        void save(route, { enabled: $('scheduleOn').value === 'true', minutes: sorted.map(p => p.minute), setpoints: sorted.map(p => p.temperature) },
          { form: event.currentTarget });
      };
      editors();
    },
  };
}

// ---- sensors.js ----
'use strict';

let sensorFilter = 'all';
const isMac = value => typeof value === 'string' && /^(?:[0-9a-f]{2}:){5}[0-9a-f]{2}$/i.test(value);
const utf8 = value => new TextEncoder().encode(value).length;
const sensorName = (item, index) => item.name || 'BLE · ' + (index + 1);
const bleState = state => ({ live: 'На связи', stale: 'Устарели', new: 'Новый', restoring: 'Восстановление' })[state] || state;
const sourceKind = kind => ({ ble: 'BLE', ds18b20: 'DS18B20', none: 'Нет доступного источника' })[kind] || 'Неизвестный источник';
const sourceReason = reason => ({
  none: 'Источник ещё не выбран',
  ds18b20_preferred: 'Выбран по умолчанию',
  ble_live: 'Выбран пользователем',
  ble_fallback: 'BLE-датчик недоступен; используется DS18B20',
  ble_restoring: 'Ожидается восстановление показаний BLE-датчика',
  no_source: 'Нет доступных показаний датчиков',
})[reason] || 'Причина выбора неизвестна';

function sensorDetailsKeys(items, keyFor) {
  const keys = items.map(keyFor);
  const duplicates = new Set(keys.filter((key, i) => keys.indexOf(key) !== i));
  return keys.map(key => detailsKeys.sensors.test(key) && !duplicates.has(key) ? key : '');
}

function sensorsView() {
  const dsRoute = '/api/sensors', bleRoute = '/api/ble';
  const ds = required(dsRoute), ble = esp8266UI ? null : required(bleRoute);
  const heading = title('06', 'Датчики', 'Показания, источники и диагностика датчиков.');
  if (!ds || !Array.isArray(ds.sensors)) return { html: heading + loadMessage(dsRoute) };
  const wireless = ble?.supported === true && Array.isArray(ble.devices);
  const devices = wireless ? ble.devices.filter(item => isMac(item.mac)) : [];
  // The API's ROM format contains the family and serial bytes, without the CRC byte.
  const wiredKeys = sensorDetailsKeys(ds.sensors, s => typeof s.rom === 'string' ? 'ds18b20:' + s.rom.toLowerCase() : '');
  const bleKeys = sensorDetailsKeys(devices, s => 'ble:' + s.mac.toLowerCase());
  const tabs = wireless ? `<div class="actions5">${[['all', 'Все'], ['ble', 'BLE'], ['ds', 'DS18B20']].map(([key, name]) =>
    `<button class="btn5" data-sensor-filter="${key}" aria-pressed="${key === sensorFilter}">${name}</button>`).join('')}</div>` : '';
  const wiredRows = ds.sensors.map((s, i) => `<details id="wired_${i}" data-details-key="${wiredKeys[i]}"><summary><div class="sensor5" style="flex:1">
    <div>DS18B20 · ${i + 1}<small class="muted5" id="wiredState_${i}" style="display:block">${dsLabel(s)}</small></div>
    <div class="value5" id="wiredTemp_${i}">${s.valid && s.online ? deg(s.raw) : '—'}</div></div></summary>
    ${row('Адрес ROM', s.rom || '—')}${row('Медиана', s.valid ? deg(s.median) : '—')}${row('Фильтрованная', s.valid ? deg(s.filtered) : '—')}
    ${row('Разрешение', unit(s.resolution, 'бит'))}${row('Ошибки чтения', s.failures)}${row('Место в реестре', s.slot === -1 ? 'Свободно' : s.slot)}
    ${row('Отсутствовал при поиске', s.absentScans)}${row('Состояние', typeof s.state === 'boolean' ? binary(s.state) : s.state)}</details>`).join('');
  const bleRows = devices.map((s, i) => `<details id="ble_${escapeHTML(s.mac)}" data-details-key="${bleKeys[i]}" ${s.act ? 'open' : ''}>
    <summary><div class="sensor5" style="flex:1"><div>${escapeHTML(sensorName(s, i))}
    <small class="muted5" style="display:block">${s.act ? 'Активный источник · ' : ''}${escapeHTML(bleState(s.state))}</small></div>
    <div class="value5" data-ble-reading="${s.hasValue && s.state === 'live' ? deg(s.t / 100) : '—'}">
      ${s.hasValue && s.state === 'live' ? deg(s.t / 100) : '—'}</div></div></summary>
    ${row('MAC', s.mac)}
    ${row('Влажность', s.hasValue && s.h >= 0 ? fmt(s.h / 100) + ' %' : '—')}
    ${row('Батарея', s.b >= 0 ? unit(s.b, '%') : '—')}${row('Напряжение', s.mv >= 0 ? unit(s.mv, 'мВ') : '—')}
    ${row('RSSI', unit(s.rssi, 'dBm'))}${row('Возраст данных', unit(s.ageS, 'с'))}${row('Предпочтительный источник', binary(s.pref))}
    <div class="sensorconfig5 config5"><fieldset data-write disabled><form data-sensor-name="${i}">
    <label class="line5"><span>Имя датчика</span><input type="text" value="${escapeHTML(s.name || '')}" maxlength="24" required autocomplete="off"></label>
    ${saveButton('Сохранить имя')}</form></fieldset></div></details>`).join('');
  const preference = wireless ? `<section class="section5 config5"><h2>Источник регулирования</h2>
    ${row('Активный', sourceKind(ble.active?.kind))}${row('Причина выбора', sourceReason(ble.active?.reason))}${row('Пропущенные объявления BLE', ble.dropped)}
    <fieldset data-write disabled><form id="sourceForm"><label class="line5"><span>Предпочтительный</span>
    <select id="sourceChoice"><option value="ds18b20" ${ble.preferred?.kind !== 'ble' ? 'selected' : ''}>DS18B20</option>
    ${ble.preferred?.kind === 'ble' && isMac(ble.preferred.mac) && !devices.some(s => s.mac === ble.preferred.mac)
      ? `<option value="${escapeHTML(ble.preferred.mac)}" selected disabled>${escapeHTML(ble.preferred.mac)} · недоступен</option>` : ''}
    ${devices.map((s, i) => `<option value="${escapeHTML(s.mac)}" ${s.mac === ble.preferred?.mac ? 'selected' : ''}>${escapeHTML(sensorName(s, i))}</option>`).join('')}
    </select></label>${saveButton('Применить')}</form></fieldset>
    <p class="note5">Термостат выбирает активный источник по доступности измерений.</p></section>` : '';
  return {
    html: heading + tabs + (wireless && sensorFilter !== 'ds' ? `<h2>Bluetooth LE · ${devices.length}</h2>${bleRows ||
      '<p class="empty5">Датчики BLE пока не обнаружены.</p>'}` : '') +
      (!wireless || sensorFilter !== 'ble' ? `<h2>Проводные датчики · ${escapeHTML(ds.count)}</h2>${wiredRows}` : '') +
      (!esp8266UI && !ble ? loadMessage(bleRoute) : '') + (sensorFilter !== 'ble' ? `<details id="busDiagnostics"><summary>Диагностика шины</summary>
      ${row('DS18B20 на связи', ds.onlineCount + ' / ' + ds.count)}${row('Известные слоты', ds.knownSlots)}
      ${row('Вне диапазона', ds.outOfRangeErrors)}${row('Потери', ds.lossEvents)}${row('Ошибки чтения', ds.readGlitches)}
      ${row('Перепривязки', ds.rebinds)}${row('Удаления из реестра', ds.registryEvictions)}
      ${row('Эпизоды 85 °C', ds.powerOnResets)}${row('Проверка застывания', binary(ds.stuckVerifying))}
      ${row('Восстановление', binary(ds.recovering))}${row('Измерения для восстановления', ds.recoverySamples)}</details>` : '') + preference,
    bind() {
      $('page5').querySelectorAll('[data-sensor-filter]').forEach(button => button.onclick = () => {
        if (pageDirty || commandBusy) return setNotice('Сохраните изменения или отмените их перед сменой фильтра.');
        sensorFilter = button.dataset.sensorFilter;
        renderPage(true);
        $('page5').querySelector('[aria-pressed=true]')?.focus();
      });
      if ($('sourceForm')) $('sourceForm').onsubmit = event => {
        event.preventDefault();
        const value = $('sourceChoice').value;
        if (value !== 'ds18b20' && !devices.some(item => item.mac === value)) return setNotice('Выберите доступный датчик.');
        void save('/api/ble/source', value === 'ds18b20' ? { source: value } : { source: 'ble', mac: value }, { form: event.currentTarget });
      };
      $('page5').querySelectorAll('[data-sensor-name]').forEach(form => form.onsubmit = event => {
        event.preventDefault();
        const name = form.querySelector('input').value.trim();
        if (!name || utf8(name) > 24 || /[\x00-\x1f\x7f]/.test(name)) return setNotice('Имя должно занимать от 1 до 24 байт UTF‑8.');
        void save('/api/ble/name', { name, mac: devices[Number(form.dataset.sensorName)].mac }, { form });
      });
    },
  };
}

function dsLabel(sensor) {
  return sensor.online ? sensor.valid ? 'Достоверные данные' : 'Недостоверные данные' : 'Нет связи';
}

function updateWired(frame, freshData) {
  $('page5').querySelectorAll('[data-ble-reading]').forEach(element => {
    const text = freshData ? element.dataset.bleReading : '—';
    if (element.textContent !== text) element.textContent = text;
  });
  for (const i of [0, 1]) {
    if (!freshData) {
      setText('wiredTemp_' + i, '—');
      setText('wiredState_' + i, 'Нет свежих данных');
    } else if (frame && typeof frame['s' + i + 'o'] === 'boolean') {
      const online = frame['s' + i + 'o'], valid = frame['s' + i];
      setText('wiredTemp_' + i, online && valid ? deg(frame['s' + i + 't']) : '—');
      setText('wiredState_' + i, dsLabel({ online, valid }));
    }
  }
}

// ---- system.js ----
'use strict';

let scanResult, otaFormat, otaChip, otaAttempted = false;
let recoveryAvailable;

const input = (id, label, value, type = 'text', attrs = '') =>
  `<label class="line5"><span>${label}</span><input id="${id}" type="${type}" value="${escapeHTML(value ?? '')}" ${attrs}></label>`;
const systemAction = (id, label, detail, caption, gate = '') =>
  `<div class="system-action5"><span>${label}<small>${detail}</small></span>
    <button type="button" id="${id}" class="btn5" ${gate ? 'data-maintenance="' + gate + '"' : ''}>${caption}</button></div>`;

function updateAuth() {
  setText('authState', transport.hasToken() ? 'Ключ введён' : 'Только чтение');
  setText('authButton', transport.hasToken() ? 'Удалить ключ' : 'Ввести ключ');
}

function shortDevice(device) {
  const board = String(device || '').match(/\(([^)]+)\)/)?.[1];
  const chip = (board || '').match(/^esp32(?:-[a-z]\d+)?\b/i) || String(device || '').match(/\besp32(?:-[a-z]\d+)?\b/i);
  return chip ? chip[0].toUpperCase() : device || '—';
}

function wifiView(w) {
  const status = wifiProgress || (w.testing ? 'Подключаемся…' : w.wifiError ? wifiFailure(w) : '');
  return `<p id="wifiStatus" role="status">${escapeHTML(status)}</p>
    ${wifiOptions(w)}
    <details id="wifiDetails"><summary>Параметры подключения</summary>${row('Подключение', ({ CONNECTED: 'Подключено', CONNECTING: 'Подключается', IDLE: 'Нет подключения' })[w.state] || w.state)}
    ${row('SSID', w.ssid || '—')}${row('IP', w.ip || '—')}${row('MAC', w.mac || '—')}${row('mDNS', w.mdnsUrl || w.mdns)}
    ${row('RSSI', w.connected ? unit(w.rssi, 'dBm') : '—')}${row('Канал', w.staChannel)}
    ${row('Ошибки подключения', w.fails)}${row('Интервал переподключения', unit(w.backoffSec, 'с'))}
    ${row('Точка доступа', w.apActive ? 'Активна' : 'Выключена')}
    ${w.apActive ? row('SSID точки доступа', w.apSsid) + row('Адрес точки доступа', w.apIp) + row('Клиенты', w.apClients) : ''}
    </details>`;
}

function wifiOptions(w) {
  return `<details id="wifiEdit" open><summary>Доступные сети · 2,4 ГГц</summary>
    <fieldset data-write disabled>
      <div class="actions5"><button type="button" class="btn5 primary" id="scanBtn">Найти сети</button>
      <button type="button" class="btn5" id="otherWifi">Скрытая сеть</button></div>
      <div id="scanResults" aria-live="polite"></div>
      <p class="note5">Во время поиска ${w.apActive ? 'связь через точку доступа может прерваться' : 'возможна короткая пауза связи'}${esp8266UI ? '' : ', поиск датчиков BLE приостановится'}.</p>
    </fieldset></details>
    <details><summary>Дополнительно</summary><div class="config5">
    <fieldset data-write disabled><form id="wifiForm">
    ${input('wifiHost', 'Имя mDNS', w.mdns, 'text', 'required maxlength="32" autocomplete="off"')}
    <div class="actions5"><button type="submit" class="btn5">Сохранить имя</button>
    <button type="button" id="editNetwork" class="btn5">Изменить сеть вручную</button></div>
    </form></fieldset></div></details>`;
}

function mqttView(m) {
  return `${row('Соединение', m.connected ? 'Подключено' : ({ connecting: 'Подключается', disabled: 'Отключено' })[m.state] || m.state)}
    ${row('Публикации', m.published)}${row('Переподключения', m.reconnects)}${row('Потери', m.dropped)}
    ${row('Идентификатор устройства', m.deviceId)}
    <details class="config-inner5" id="mqttEdit"><summary>Настройки MQTT</summary><div class="config5">
    <fieldset data-write disabled><form id="mqttForm"><label class="line5"><span>MQTT</span><select id="mqttEnabled">
    <option value="true" ${m.enabled ? 'selected' : ''}>Включен</option><option value="false" ${m.enabled ? '' : 'selected'}>Отключен</option></select></label>
    ${input('mqttHost', 'Брокер', m.host, 'text', 'maxlength="63" autocomplete="off"')}
    ${input('mqttPort', 'Порт', m.port, 'number', 'min="1" max="65535" step="1" required')}
    ${input('mqttUser', 'Пользователь', m.user, 'text', 'maxlength="27" autocomplete="off"')}
    ${input('mqttPrefix', 'Префикс', m.prefix, 'text', 'maxlength="23" autocomplete="off"')}
    ${input('mqttPass', 'Новый пароль', '', 'password', 'maxlength="51" placeholder="Не менять" autocomplete="new-password"')}
    <label class="line5"><span>Показать новый пароль</span><input type="checkbox" id="mqttShow"></label>
    <label class="line5"><span>Очистить сохранённый пароль</span><input type="checkbox" id="mqttClear"></label>
    ${saveButton()}</form></fieldset><p class="note5">Пустой адрес брокера отключает MQTT.</p></div></details>`;
}

function accessSection() {
  return `<details id="authDetails"><summary>Доступ</summary><div class="line5"><span>Ключ доступа</span><strong id="authState"></strong></div>
      <div class="actions5"><button class="btn5" id="authButton"></button></div>
      <p class="note5">Браузер запоминает ключ для этого адреса. Используйте HTTP в доверенной локальной сети.</p></details>`;
}

const backToSystem = '<button class="back" data-page5="system">‹ Система</button>';

function wifiPage() {
  const w = required('/api/wifi');
  return {
    html: backToSystem + title('08', 'Настройка Wi-Fi', 'Подключение термостата к домашней сети.') +
      (w ? `<div class="split5">${stat(w.connected ? '✓ Подключено' : 'Сеть', escapeHTML(w.ssid || '—'))}
        ${stat(w.connected ? 'IP-адрес' : 'Подключение', w.connected ? escapeHTML(w.ip) : 'Нет связи с сетью')}</div>
        ${wifiView(w)}` : loadMessage('/api/wifi')) +
      systemAction('apBtn', 'Точка доступа', 'Временное подключение к термостату', 'Включить', 'write') + accessSection(),
    bind() {
      if (w) bindWifi(w);
      bindAccess();
      bindAP();
    },
  };
}

function otaPage() {
  if (!esp8266UI && (uiRelease || recoveryAvailable)) {
    return {
      html: backToSystem + title('09', 'Обновление по Wi-Fi', '') +
        `<div class="split5 ota-versions">${stat('Контроллер', '<span id="otaDevice"></span>')}
        ${stat('Прошивка', '<span id="otaFirmware"></span>')}${stat('Интерфейс', UI_VERSION)}</div>
        <nav class="ota-links" aria-label="Обновление и восстановление">
        ${/^2\.[0-5]\./.test(liveStatus().system?.firmware || '') ? '' :
          `<a class="ota-package" href="/recovery#update-all">${navIcon('M12 16V3m-5 5 5-5 5 5M4 14v6h16v-6')}
          <span>Обновить термостат<small>Один файл update.aura для прошивки и веб-интерфейса</small></span></a>`}
        <a href="/recovery#update-firmware">${navIcon('M5 5h14v14H5zM9 2v3m6-3v3M9 19v3m6-3v3M2 9h3m-3 6h3m14-6h3m-3 6h3M9 9h6v6H9z')}
          <span>Обновить прошивку<small>Выберите firmware.bin. При записи реле временно выключится.</small></span></a>
        <a href="/recovery#update-interface">${navIcon('M2 4h20v16H2zM2 9h20M10 9v11')}
          <span>Обновить интерфейс<small>Выберите thermostat-ui.bin. Проверьте новую версию перед переключением.</small></span></a>
        <a href="/recovery#emergency">${navIcon('M3 11a9 9 0 1 1 2 7M3 5v6h6M12 7v5l3 2')}
          <span>Восстановление<small>Вернитесь к сохранённой версии или восстановите повреждённое хранилище.</small></span></a>
        </nav><p class="note5">Для изменений понадобится ключ доступа. Его нужно ввести на встроенной странице.</p>`,
    };
  }
  return {
    html: backToSystem + title('09', 'Обновление по Wi-Fi', 'Установка прошивки или веб-интерфейса из файла .bin.') +
      `<div class="split5">${stat('Контроллер', '<span id="otaDevice"></span>')}
      ${stat('Прошивка', '<span id="otaFirmware"></span>')}${stat('Интерфейс', UI_VERSION)}</div>
      <p class="ota-warning">При входе в режим OTA термостат выключит реле. Подготовьте файл для своей платы заранее. Запись LittleFS заменит веб-интерфейс.</p>
      <section class="section5"><h2 id="otaState"></h2>
      ${systemAction('otaBtn', 'Режим OTA', 'Потребуется подтверждение', 'Войти в OTA', 'write')}
      ${systemAction('otaContinue', 'Файл обновления', 'Текущая сессия OTA', 'Выбрать')}
      ${systemAction('otaObserve', 'Проверка связи', 'Чтение статуса после OTA', 'Проверить')}
      ${systemAction('releaseBtn', 'Блокировка OTA', 'Вернуть управление реле термостату', 'Снять', 'release')}
      </section>
      ${accessSection()}`,
    bind() {
      bindAccess();
      bindOTA();
    },
  };
}

function clockRows(clock) {
  const rtc = clock.rtcPresent === true
    ? row('Останов RTC', binary(clock.rtcOscStopped)) + row('Дрейф RTC', clock.driftValid ? unit(clock.rtcDriftSeconds, 'с') : '—')
    : '';
  return row('Источник времени', clock.source) + row('RTC обнаружен', binary(clock.rtcPresent)) +
    row('Достоверность времени', binary(clock.valid)) + rtc + row('Синхронизации SNTP', clock.sntpSets) +
    row('Последняя синхронизация', at(clock.lastNtpSyncUtc, clock.utcOffsetMin));
}

function flashRows(sys) {
  const flash = sys.flash;
  const wear = flash?.wear;
  const uptime = sys.uptimeSeconds;
  const rate = Number.isFinite(sys.nvsErases) && uptime > 0
    ? fmt(sys.nvsErases * 86400 / uptime, 2) + (uptime < 86400 ? ' · менее суток наблюдения' : '')
    : '—';
  const state = sys.nvsHealthy === false ? 'Журнал недоступен' :
    flash?.retryMs > 0 ? 'Ошибка записи · повтор через ' + duration(Math.ceil(flash.retryMs / 1000)) :
    flash?.writeError ? 'Ошибка записи · повтор разрешён' : sys.nvsHealthy ? 'Готов' : 'Нет данных';
  const wearState = flash?.wearError ? 'Ошибка статистики' :
    !wear ? 'Нет данных' : flash.wearIncomplete ? 'Статистика неполная' : 'Учтено с начала наблюдения';
  return row('Журнал Flash', state) +
    row('Записи с переносами', sys.nvsWrites) + row('Стирания журнала', sys.nvsErases) +
    row('Ротации', sys.nvsRotations) + row('Пропуски дублей', flash?.duplicates) +
    row('Ошибки записи', flash?.writeErrors) + row('Отложенные попытки', flash?.deferred) +
    row('Потери настроек', sys.nvsDropped) + row('Средний темп стираний, в сутки', rate) +
    row('Максимальное время стирания', unit(sys.nvsEraseMsMax, 'мс')) +
    row('Статистика износа', wearState) + (wear ?
      row('Стирания с начала наблюдения', wear.total) + row('Максимум на сектор', wear.max) +
      row('Стирания области статистики', wear.statsErases) +
      wear.sectors.map((count, index) => row('Сектор ' + index, count)).join('') : '');
}

function systemView() {
  const s = liveStatus(), settings = required('/api/settings');
  const m = esp8266UI ? null : required('/api/mqtt');
  const clock = s.clock, sys = s.system;
  const diagnostics = `${row('Устройство', shortDevice(sys.device))}${row('Прошивка', sys.firmware)}${row('Web UI устройства', UI_VERSION)}
    <div class="line5" hidden><span>Температура процессора</span><strong id="chipTempLive"></strong></div>
    ${row('Сборка прошивки', sys.buildTime)}${row('Сокеты', sys.wsSlots === undefined ? '—' : sys.wsClients + ' / ' + sys.wsSlots)}
    ${row('Сохранения циклов', sys.cycleSaves)}${row('Настройки ожидают записи во flash', binary(settings?.dirty ?? sys.settingsDirty))}`;
  return {
    html: title('07', 'Система', 'Связь, время, память и обслуживание контроллера.') + `
      <div class="split5">${stat('Свободная RAM', '<span id="heapLive">' + fmt(sys.freeHeap / 1024, 1) + '</span> <small>KiB</small>', 'ram-extra5')}
      ${stat('Время работы', '<span id="uptimeLive">' + duration(sys.uptimeSeconds, true) + '</span>', 'uptime-extra5')}</div>
      <div class="system-pages">
        <button data-page5="wifi"><span>Настройка Wi-Fi<small>Сеть и точка доступа</small></span></button>
        <button data-page5="ota"><span>Обновление по Wi-Fi<small>Прошивка, веб-интерфейс и восстановление</small></span></button>
      </div>
      <details id="deviceDetails" open><summary>Устройство и диагностика</summary>${diagnostics}</details>
      <details id="clockDetails"><summary>Часы и время</summary>
      <div class="line5"><span>Локальное время</span><strong id="clockLive">${escapeHTML(clock.valid ? at(clock.epochUtc, clock.utcOffsetMin) : '—')}</strong></div>
      <div id="clockRows">${clockRows(clock)}</div>
      <details class="config-inner5" id="clockEdit"><summary>Настройка часового пояса</summary>
      ${settings ? `<fieldset data-write disabled><form id="clockForm">
      ${input('offset', 'Смещение UTC, минут', settings.utcOffsetMin, 'number', 'min="-720" max="840" step="1" required')}
      ${saveButton('Применить')}</form></fieldset>` : loadMessage('/api/settings')}
      <p class="note5">Фиксированное смещение UTC. Автоматический переход на летнее время не предусмотрен.</p></details></details>
      ${esp8266UI || m?.supported === false ? '' : `<details id="mqttDetails"><summary>MQTT</summary>${m ? mqttView(m) : loadMessage('/api/mqtt')}</details>`}
      <details id="flashDetails"><summary>Флеш-память</summary><div id="flashRows">${flashRows(sys)}</div></details>
      <details id="maintenanceDetails"><summary>Обслуживание</summary>
      ${systemAction('exportBtn', 'Экспорт', 'Настройки и статистика в JSON', 'Скачать')}
      ${systemAction('rebootBtn', 'Перезагрузка', 'Устройство временно потеряет связь', 'Перезапустить', 'write')}
      ${systemAction('factoryBtn', 'Заводской сброс', 'Настройки и журнал будут стёрты', 'Сбросить', 'write')}
      </details>
      ${accessSection()}`,
    bind() {
      if (m?.supported) bindMqtt(m);
      if ($('clockForm')) $('clockForm').onsubmit = event => {
        event.preventDefault();
        const offset = $('offset').valueAsNumber;
        if (!Number.isInteger(offset) || offset < -720 || offset > 840) return setNotice('Смещение должно быть целым числом от −720 до 840 минут.');
        void save('/api/settings', offset === settings.utcOffsetMin ? {} : { utcOffsetMin: offset }, { form: event.currentTarget });
      };
      bindAccess();
      bindMaintenance();
    },
  };
}

function updateSystemControls() {
  const active = transport.inOTA();
  if ($('exportBtn')) $('exportBtn').disabled = active || commandBusy;
  const sys = liveStatus().system;
  setText('otaDevice', esp8266UI ? 'ESP8266' : shortDevice(sys.device));
  setText('otaFirmware', sys.firmware || '—');
  if (!$('otaContinue')) return;
  setText('otaState', active ? 'Сессия OTA' : otaLocked() ? 'Реле заблокировано' :
    !fresh() ? 'Ожидание связи' : transport.hasToken() ? 'Подготовка' : 'Для обновления нужен ключ доступа');
  $('otaBtn').parentElement.hidden = otaLocked();
  $('releaseBtn').parentElement.hidden = !otaLocked();
  $('otaContinue').parentElement.hidden = !active || !otaFormat || otaAttempted;
  $('otaContinue').disabled = commandBusy || !transport.hasToken();
  $('otaObserve').parentElement.hidden = !active;
  $('otaObserve').disabled = commandBusy;
}

function byteLimit(value, max, label, jsonLiteral = false) {
  const encoded = jsonLiteral ? JSON.stringify(value).slice(1, -1) : value;
  if (utf8(encoded) > max || /[\x00-\x1f\x7f]/.test(value)) {
    throw new Error(label + ' · допустимо до ' + max + ' байт, без управляющих символов.');
  }
}

function wifiSignal(rssi) {
  const n = rssi >= -55 ? 4 : rssi >= -67 ? 3 : rssi >= -77 ? 2 : 1;
  return '<span class="wifiBars" aria-hidden="true">' + '▂▄▆█'.slice(0, n) +
    '<i>' + '▂▄▆█'.slice(n) + '</i></span><span>' +
    ['', 'Слабый', 'Средний', 'Хороший', 'Отличный'][n] + ' сигнал</span>';
}

const wifiDelay = ms => new Promise(resolve => setTimeout(resolve, ms));
let wifiProgress = '', wifiConnecting = false;

async function findNetworks() {
  if (scanResult?.scanning || !writeAllowed()) return;
  wifiProgress = '';
  setText('wifiStatus', '');
  const job = scanResult = { scanning: true };
  const deadline = Date.now() + 32000;
  showNetworks();
  try {
    let reply = await service('/api/wifi/scan');
    while (reply?.scanning || reply?.idle) {
      if (Date.now() >= deadline) throw new DeviceError('Поиск занял слишком много времени. Повторите поиск.');
      await wifiDelay(1100);
      if (scanResult !== job || page !== 'wifi' || transport.inOTA()) return;
      try {
        reply = await transport.scanStatus();
      } catch (error) {
        if (error.status && error.status !== 503) throw error;
      }
    }
    if (reply?.error || !Array.isArray(reply?.networks)) throw new DeviceError('Не удалось получить список сетей. Повторите поиск.');
    job.networks = reply.networks.filter(net => net.ssid).sort((a, b) => b.rssi - a.rssi);
  } catch (error) {
    job.error = errorText(error);
  } finally {
    job.scanning = false;
    showNetworks();
  }
}

function showNetworks() {
  const box = $('scanResults'), w = resources.get('/api/wifi');
  if (!box || !w) return;
  const busy = scanResult?.scanning;
  for (const id of ['scanBtn', 'otherWifi', 'editNetwork']) $(id).disabled = Boolean(busy || w.testing);
  $('scanBtn').textContent = busy ? 'Ищем сети…' : scanResult?.networks ? 'Обновить' : 'Найти сети';
  box.classList.toggle('searching', !!busy);
  box.textContent = busy ? 'Поиск может занять до 30 секунд' : scanResult?.error || '';
  if (!scanResult?.networks) return;
  if (!scanResult.networks.length) box.textContent = 'Сети не найдены. Проверьте диапазон 2,4 ГГц или введите имя сети вручную.';
  for (const net of scanResult.networks) {
    const current = w.connected && w.ssid === net.ssid && Boolean(w.hasPassword) === Boolean(net.secure);
    const item = document.createElement('button');
    item.type = 'button';
    item.className = 'line5 wifiNetwork';
    item.disabled = !!w.testing;
    item.innerHTML = `<span><b>${escapeHTML(net.ssid)}</b><small>${wifiSignal(net.rssi)} · ${net.secure ? 'Защищена' : 'Открыта'}</small></span>
      <strong>${current ? '✓ Подключено' : '›'}</strong>`;
    item.onclick = () => selectNetwork(w, net);
    box.append(item);
  }
}

function selectNetwork(w, net) {
  const manual = !net;
  const same = !manual && net.ssid === w.ssid && Boolean(net.secure) === Boolean(w.hasPassword);
  if (same && w.connected) {
    modal('Вы уже подключены', '<p>' + escapeHTML(net.ssid) + '</p>', 'Закрыть');
    return;
  }
  modal(manual ? 'Другая сеть' : net.ssid,
    (manual ? input('wifiSSID', 'Имя сети', '', 'text', 'required maxlength="32" data-initial-focus autocomplete="off"') +
      '<label class="line5">Открытая сеть<input id="wifiOpen" type="checkbox"></label>' : '') +
    `<div id="wifiSecret">${input('wifiPass', 'Пароль Wi-Fi', '', 'password',
      'maxlength="64" autocomplete="new-password" ' + (manual ? '' : 'data-initial-focus ') +
      (same ? 'placeholder="Оставить прежний"' : 'required'))}
      <label class="line5">Показать пароль<input type="checkbox" id="wifiShow"></label></div>
      <p id="wifiWarning">Сеть открыта. Данные могут быть доступны другим пользователям. Сохранённый пароль будет удалён при подключении.</p>
      <p>Связь с термостатом может прерваться. После смены сети подключитесь к ней и откройте ${escapeHTML(w.mdnsUrl || 'новый адрес из списка устройств роутера')}.</p>`,
    'Подключиться', () => {
      const ssid = manual ? $('wifiSSID').value : net.ssid;
      const password = $('wifiPass').disabled ? '' : $('wifiPass').value;
      byteLimit(ssid, 32, 'Имя сети');
      byteLimit(password, 64, 'Пароль');
      if (password && (utf8(password) < 8 || (utf8(password) === 64 && !/^[0-9a-f]{64}$/i.test(password))))
        throw new DeviceError('Пароль должен содержать 8–63 байта или 64 шестнадцатеричных знака.');
      const payload = { ssid };
      if (password || $('wifiPass').disabled) payload.password = password;
      if (Number.isInteger(net?.channel) && net.channel >= 1 && net.channel <= 13) payload.staChannel = net.channel;
      if (wifiConnecting || !writeAllowed()) throw new DeviceError('Нет связи или доступа. Повторите попытку.');
      void connectWifi(w, payload);
    });
  const pass = $('wifiPass');
  $('wifiShow').onchange = () => { pass.type = $('wifiShow').checked ? 'text' : 'password'; };
  function security() {
    const open = manual ? $('wifiOpen').checked : !net.secure;
    pass.disabled = $('wifiSecret').hidden = open;
    $('wifiWarning').hidden = !open;
    pass.value = '';
    if (open && !manual) $('modal53').querySelector('[data-cancel]').focus();
  }
  if (manual) $('wifiOpen').onchange = security;
  security();
}

async function connectWifi(w, payload) {
  const report = text => {
    wifiProgress = text;
    if (page === 'wifi') setText('wifiStatus', text);
  };
  const lost = 'Проверьте подключение к сети «' + payload.ssid + '». Откройте ' +
    (w.mdnsUrl || 'адрес термостата в списке устройств роутера') + ' или вернитесь к прежней сети.';
  wifiConnecting = true;
  updateControls();
  report('Подключаемся к «' + payload.ssid + '»… Если связь прервётся, откройте ' +
    (w.mdnsUrl || 'новый адрес из списка устройств роутера') + ' в выбранной сети.');
  const deadline = Date.now() + 60000;
  try {
    try {
      await transport.put('/api/settings', payload, { confirmed: true, acceptedOnly: true });
    } catch (error) {
      if (!error.uncertain) throw error;
    }
    while (Date.now() < deadline) {
      await wifiDelay(1500);
      if (transport.inOTA()) break;
      let next;
      try { next = await transport.get('/api/wifi'); } catch { continue; }
      if (next.testing || (w.attempt != null && next.attempt === w.attempt)) continue;
      if (next.wifiError || (next.connected && next.ssid === payload.ssid)) {
        resources.set('/api/wifi', next);
        report(next.wifiError ? wifiFailure(next) : 'Подключено к ' + next.ssid + ' · ' + next.ip);
        if (page === 'wifi') showNetworks();
        return;
      }
    }
    report('Связь не подтверждена. ' + lost);
  } catch (error) {
    report(errorText(error));
  } finally {
    wifiConnecting = false;
    updateControls();
    if (page === 'wifi' && !pageDirty && !commandBusy) renderPage(true);
  }
}

function wifiFailure(w) {
  return (w.wifiError === 'storage' ? 'Не удалось сохранить сеть.' : 'Подключение не удалось. Проверьте пароль и сигнал.') +
    (w.ssid ? ' Восстановлены параметры сети «' + w.ssid + '».' : ' Выберите сеть ещё раз.');
}

function bindWifi(w) {
  showNetworks();
  $('scanBtn').onclick = findNetworks;
  $('otherWifi').onclick = () => selectNetwork(resources.get('/api/wifi'));
  $('editNetwork').onclick = () => {
    const current = resources.get('/api/wifi');
    selectNetwork(current);
    $('wifiSSID').value = current.ssid;
  };
  $('wifiForm').onsubmit = event => {
    event.preventDefault();
    const hostname = $('wifiHost').value.trim();
    if (!/^[a-z0-9](?:[a-z0-9-]{0,30}[a-z0-9])?$/i.test(hostname))
      return setNotice('Имя mDNS — до 32 знаков, латиница, цифры и дефис.');
    const form = event.currentTarget;
    confirmAction('Имя mDNS', 'Термостат переподключится к сети.', 'Сохранить',
      () => save('/api/settings', hostname === w.mdns ? {} : { hostname }, { form }));
  };
}

function bindMqtt(m) {
  const form = $('mqttForm');
  $('mqttShow').onchange = () => { $('mqttPass').type = $('mqttShow').checked ? 'text' : 'password'; };
  form.onsubmit = event => {
    event.preventDefault();
    const values = {
      enabled: $('mqttEnabled').value === 'true', host: $('mqttHost').value.trim(), port: $('mqttPort').valueAsNumber,
      user: $('mqttUser').value, prefix: $('mqttPrefix').value || 'homeassistant', password: $('mqttPass').value,
    };
    try {
      if (!values.host && values.enabled && m.host === '') throw new Error('Укажите брокер для включения MQTT.');
      if (!values.host) values.enabled = false;
      for (const [key, max, label] of [['host', 63, 'Брокер'], ['user', 27, 'Имя'], ['prefix', 23, 'Префикс'], ['password', 51, 'Пароль']]) {
        byteLimit(values[key], max, label, true);
      }
      if (!Number.isInteger(values.port) || values.port < 1 || values.port > 65535) throw new Error('Укажите порт от 1 до 65535.');
      if ($('mqttClear').checked && values.password) throw new Error('Очистите поле нового пароля перед сбросом.');
    } catch (error) { return setNotice(error.message); }
    const payload = Object.fromEntries(Object.entries(values).filter(([key, value]) =>
      key === 'password' ? value.length > 0 : value !== m[key]));
    if ($('mqttClear').checked) payload.password = '';
    if ($('mqttClear').checked) {
      confirmAction('Очистка пароля MQTT', 'Сохранённый пароль брокера будет удалён.', 'Очистить', async () => {
        await save('/api/mqtt', payload, { form });
      });
    } else {
      void save('/api/mqtt', payload, { form });
    }
  };
}

function modal(titleText, body, label, accept) {
  const dialog = $('modal53');
  const wasOpen = dialog.open;
  const opener = wasOpen ? dialog.restoreFocus : document.activeElement;
  const card = document.createElement('form');
  dialog.restoreFocus = opener;
  card.innerHTML = `<h2 id="modalTitle53">${escapeHTML(titleText)}</h2>${body}
    <p class="error5" role="status"></p><div class="actions5">
    ${accept ? '<button type="button" class="btn5" data-cancel>Отмена</button>' : ''}
    <button type="submit" class="btn5 primary">${escapeHTML(label)}</button></div>`;
  dialog.replaceChildren(card);
  if (!wasOpen) dialog.showModal();
  const submit = card.querySelector('button[type=submit]');
  const cancel = card.querySelector('[data-cancel]');
  (card.querySelector('[data-initial-focus]') || cancel || submit).focus();
  if (cancel) cancel.onclick = () => dialog.close();
  dialog.oncancel = event => { if (submit.disabled) event.preventDefault(); };
  dialog.onclose = () => {
    if (dialog.open) return;
    dialog.replaceChildren();
    if (opener?.isConnected && !opener.disabled) opener.focus();
    else $('page5').focus({ preventScroll: true });
  };
  card.onsubmit = async event => {
    event.preventDefault();
    submit.disabled = true;
    if (cancel) cancel.disabled = true;
    try {
      if (!accept || await accept(card) !== false) {
        if (card.isConnected && dialog.open) dialog.close();
      }
    } catch (error) {
      if (card.isConnected) card.querySelector('.error5').textContent = errorText(error);
    } finally {
      submit.disabled = false;
      if (cancel) cancel.disabled = false;
    }
  };
}

function confirmAction(titleText, description, label, accept) {
  modal(titleText, '<p>' + escapeHTML(description) + '</p>', label, accept);
}

async function service(route) {
  const releasing = route === '/api/update/confirm';
  if (!(releasing ? otaLocked() && transport.hasToken() && !commandBusy : writeAllowed())) throw new DeviceError('Команда сейчас недоступна.');
  commandBusy = true;
  updateControls();
  try {
    return await transport.action(route, { confirmed: true });
  } catch (error) {
    if (error.uncertain && !otaLocked()) {
      holdWrites = true;
      void transport.sync();
    }
    throw error;
  } finally {
    commandBusy = false;
    updateControls();
  }
}

async function restartDevice(factory) {
  const uptime = liveStatus().system.uptimeSeconds;
  let reply;
  try {
    reply = await service(factory ? '/api/factory-reset' : '/api/reboot');
  } catch (error) {
    if (factory && error.uncertain) transport.setToken();
    throw error;
  }
  if (!reply?.ok || !reply?.pending) throw new DeviceError('Устройство не подтвердило постановку команды в очередь.', 0, true);
  if (factory) {
    transport.setToken();
    draftPages.clear();
    pageDirty = false;
    remoteChanged = false;
    manualDraft = undefined;
    scanResult = undefined;
    wifiProgress = '';
    resources.clear();
    renderPage(true);
  }
  waitingRestart = Number.isFinite(uptime) ? uptime : 0;
  holdWrites = true;
  setNotice(factory ? 'Принято · ожидается перезапуск. Для записи потребуется новый ключ из Serial.' :
    'Принято · ожидается перезапуск.');
  transport.stop();
  transport.start();
}

function bindAccess() {
  updateAuth();
  $('authButton').onclick = () => {
    if (transport.hasToken()) return transport.setToken();
    const group = start => '<div class="access-group">' + Array.from({ length: 8 }, (_, offset) => {
      const i = start + offset;
      return `<input type="password" aria-label="Знак ${i + 1} из 16" required maxlength="1" autocomplete="off"
        autocapitalize="off" spellcheck="false" ${i === 0 ? 'data-initial-focus' : ''}>`;
    }).join('') + '</div>';
    modal('Ключ доступа', `<p class="access-description">Введите или вставьте ключ из Serial.</p>
      <div class="access-meta"><span>16 знаков</span><span id="accessCount">0 / 16</span></div>
      <div id="accessInput" role="group" aria-label="Ключ">${group(0)}${group(8)}</div>
      <button type="button" class="btn5" id="accessReveal" aria-controls="accessInput" aria-pressed="false">Показать</button>`,
    'Использовать ключ', () => {
      const value = fields.map(field => field.value).join('');
      transport.setToken(value);
      fields.forEach(field => { field.value = ''; });
      setNotice('Ключ принят вкладкой. Устройство проверит его при первой команде.');
    });
    const fields = [...$('accessInput').querySelectorAll('input')];
    $('accessInput').closest('form').classList.add('access-card');
    function updateCount() {
      setText('accessCount', fields.filter(field => field.value).length + ' / 16');
    }
    function distribute(value, index) {
      const clean = value.replace(/[\s\-\u2010-\u2015\u2212]/g, '');
      if (!/^[a-f0-9]*$/i.test(clean) || clean.length > fields.length) return false;
      if (clean.length === fields.length) index = 0;
      for (const [offset, char] of [...clean].entries()) {
        if (fields[index + offset]) fields[index + offset].value = char;
      }
      if (clean) fields[Math.min(index + clean.length, fields.length - 1)].focus();
      updateCount();
      return true;
    }
    fields.forEach((field, i) => {
      field.onfocus = () => field.select();
      field.oninput = () => {
        const value = field.value;
        field.value = '';
        distribute(value, i);
      };
      field.onpaste = event => {
        event.preventDefault();
        distribute(event.clipboardData.getData('text'), i);
      };
      field.onkeydown = event => {
        if (!event.ctrlKey && !event.metaKey && !event.altKey && !event.isComposing) {
          const char = /^[a-f0-9]$/i.test(event.key) ? event.key :
            /^[а-яё]$/i.test(event.key) && /^Key[A-F]$/.test(event.code) ? event.code.slice(-1).toLowerCase() : '';
          if (char) {
            event.preventDefault();
            distribute(char, i);
            return;
          }
        }
        const offset = event.key === 'ArrowLeft' || event.key === 'Backspace' && !field.value ? -1 :
          event.key === 'ArrowRight' ? 1 : 0;
        if (offset && fields[i + offset]) {
          event.preventDefault();
          fields[i + offset].focus();
        }
      };
    });
    $('accessReveal').onclick = () => {
      const reveal = fields[0].type === 'password';
      fields.forEach(field => { field.type = reveal ? 'text' : 'password'; });
      $('accessReveal').setAttribute('aria-pressed', String(reveal));
      setText('accessReveal', reveal ? 'Скрыть' : 'Показать');
    };
  };
}

function bindMaintenance() {
  $('exportBtn').onclick = async () => {
    try {
      const data = await transport.get('/api/export');
      const url = URL.createObjectURL(new Blob([JSON.stringify(data, null, 2)], { type: 'application/json' }));
      const anchor = document.createElement('a');
      anchor.href = url;
      anchor.download = 'thermostat-export.json';
      anchor.click();
      setTimeout(() => URL.revokeObjectURL(url), 1000);
    } catch (error) { setNotice(errorText(error)); }
  };
  $('rebootBtn').onclick = () => confirmAction('Перезагрузка', 'Устройство перезапустится, связь временно прервётся.',
    'Перезапустить', () => restartDevice(false));
  $('factoryBtn').onclick = () => confirmAction('Заводской сброс',
    'Будут стёрты параметры климата и сети, MQTT, расписание, реестр датчиков, ключ доступа, циклы и архив графика в журнале. LittleFS с интерфейсом сохранится.',
    'Продолжить', () => {
      modal('Подтверждение сброса', '<p>Введите СБРОС, чтобы отправить команду.</p>' +
        input('factoryWord', 'Подтверждение', '', 'text', 'required autocomplete="off"'), 'Сбросить настройки', async () => {
        if ($('factoryWord').value !== 'СБРОС') throw new Error('Введите СБРОС.');
        await restartDevice(true);
      });
      return false;
    });
}

function bindAP() {
  $('apBtn').onclick = () => confirmAction('Включение точки доступа',
    'Термостат запустит защищённую точку доступа. Пароль будет показан в следующем окне.', 'Включить', async () => {
      const result = await service('/api/ap/enable');
      if (!result?.ok || !result.apPassword) throw new DeviceError('Реквизиты точки доступа не получены.', 0, true);
      modal('Реквизиты точки доступа', row('SSID', result.apSsid) + row('Адрес', result.apIp) +
        row('Пароль', result.apPassword) + '<p>После закрытия пароль исчезнет из этой вкладки.</p>', 'Готово');
      void refreshPage({ quiet: true });
      return false;
    });
}

function bindOTA() {
  if (!esp8266UI && recoveryAvailable === undefined && !uiTrial) {
    void fetch('/api/ota/status', {cache: 'no-store'}).then(response => {
      if (!response.ok) return;
      recoveryAvailable = true;
      if ($('otaContinue')) renderPage(true);
    }).catch(() => {});
  }
  $('otaBtn').onclick = openOTA;
  $('otaContinue').onclick = showUpload;
  $('otaObserve').onclick = () => {
    otaFormat = undefined;
    transport.observeOTA();
    updateControls();
    setNotice('Проверяем статус устройства. Команды обновления не отправляются.');
    void transport.sync();
  };
  $('releaseBtn').onclick = () => confirmAction('Снять блокировку OTA',
    'Термостат продолжит управлять реле согласно своему режиму. Во время записи устройство отклонит команду.',
    'Снять блокировку', async () => {
      const result = await service('/api/update/confirm');
      if (!result?.relayRestored) throw new DeviceError('Устройство не подтвердило снятие блокировки.');
      otaFormat = undefined;
      otaAttempted = false;
      setNotice('Снятие подтверждено устройством. Сверяем статус…');
      updateControls();
    });
}

function openOTA() {
  if (!writeAllowed()) return;
  const device = esp8266UI ? 'ESP8266' : shortDevice(liveStatus().system.device);
  otaChip = ({ ESP8266: 'esp8266', ESP32: 0, 'ESP32-C3': 5 })[device];
  if (otaChip === undefined) return setNotice('Не удалось определить профиль платы для обновления.');
  confirmAction('Обновление устройства', 'Вход в OTA принудительно выключит реле и закроет WebSocket. Подготовьте файл для ' + device + '.',
    'Войти в режим OTA', async () => {
      if (!writeAllowed()) throw new DeviceError('Состояние устройства изменилось.');
      commandBusy = true;
      updateControls();
      try {
        otaFormat = undefined;
        otaFormat = await transport.prepareOTA({ confirmed: true });
        otaAttempted = false;
        setNotice('Режим OTA открыт. Реле заблокировано.');
      } finally {
        commandBusy = false;
        updateControls();
        renderHome();
      }
      showUpload();
      return false;
    });
}

function showUpload() {
  if (!otaFormat || otaAttempted || !transport.inOTA() || !transport.hasToken()) return;
  const device = otaChip === 'esp8266' ? 'ESP8266' : otaChip === 5 ? 'ESP32-C3' : 'ESP32';
  modal('Обновление · OTA', `<p>Выберите образ, собранный для ${device}. Образ LittleFS заменит существующий интерфейс.</p>
    <label class="line5"><span>Тип образа</span><select id="imageType"><option value="fw">Прошивка</option>
    <option value="fs">LittleFS</option></select></label>
    <p><input id="imageFile" type="file" accept=".bin" required aria-label="Образ .bin"></p>
    <label class="line5" id="fsAck" hidden><span>Подтверждаю профиль и резервную копию LittleFS</span><input type="checkbox" id="fsAckBox"></label>
    <p role="status" id="imageStatus"></p>`, 'Загрузить образ', async () => {
    if (otaAttempted) throw new Error('Запрос уже отправлялся. Проверьте состояние устройства.');
    const file = $('imageFile').files[0], fs = $('imageType').value === 'fs';
    if (fs && !$('fsAckBox').checked) throw new Error('Подтвердите профиль образа и резервную копию LittleFS.');
    await validateOTAFile(file, fs, otaFormat, otaChip);
    commandBusy = otaAttempted = true;
    updateControls();
    setText('imageStatus', 'Идёт передача и запись образа. Оставьте вкладку открытой.');
    $('imageFile').disabled = $('imageType').disabled = true;
    try {
      await transport.uploadOTA(file, { confirmed: true, fs, format: otaFormat, chipId: otaChip });
      setNotice('Устройство сообщило о записи образа. Ожидается перезапуск. Используйте «Проверить» для чтения статуса.');
    } catch (error) {
      setText('imageStatus', 'Закройте окно и проверьте состояние на странице обновления.');
      setNotice(errorText(error));
      throw error;
    } finally {
      commandBusy = false;
      updateControls();
    }
  });
  $('imageType').onchange = () => { $('fsAck').hidden = $('imageType').value !== 'fs'; };
}
