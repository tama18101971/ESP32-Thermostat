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
