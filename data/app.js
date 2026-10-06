
'use strict';

const $ = (id) => document.getElementById(id);

// 1.1.0 — [v3] Карточки «Время» и «Расписание», журнал циклов с календарными
// 1.2.0 — [BUG-058] окно OTA принимает littlefs.bin (FS-образ) с предпроверкой
//         платформы; [BUG-059] успех окна определяется текстом страницы;
//         [P1] /api/status + /api/graph последовательно вместо Promise.all,
//         loadWifiForm отложен на 1.5 с; поле mDNS скрывается при выключенном
//         mDNS. Комментарии уплотнены (gzip 47.3 -> 21.1 КБ).

const UI_VERSION = '1.2.0';

function fmtDur(sec) {
  sec = Math.max(0, Math.floor(sec || 0));
  const h = Math.floor(sec / 3600);
  const m = Math.floor((sec % 3600) / 60);
  const s = sec % 60;
  return `${String(h).padStart(2, '0')}:${String(m).padStart(2, '0')}:${String(s).padStart(2, '0')}`;
}

function fmtMin(sec) {
  if (!sec) return '—';
  if (sec < 60) return `${sec} s`;
  return `${Math.round(sec / 60)} min`;
}

function fmtUptime(sec) {
  const d = Math.floor(sec / 86400);
  const h = Math.floor((sec % 86400) / 3600);
  const m = Math.floor((sec % 3600) / 60);
  if (d) return `${d} d ${h} h ${m} m`;
  if (h) return `${h} h ${m} m`;
  return `${m} m ${Math.floor(sec % 60)} s`;
}

// ---------------------------------------------------------------- время [v3]

function dateStr(epoch) {
  if (!epoch) return '—';
  const d = new Date((epoch + state.clock.offsetMin * 60) * 1000);
  const p = (n) => String(n).padStart(2, '0');
  return `${p(d.getUTCDate())}.${p(d.getUTCMonth() + 1)}.${d.getUTCFullYear()}`;
}

function timeStr(epoch) {
  if (!epoch) return '—';
  const d = new Date((epoch + state.clock.offsetMin * 60) * 1000);
  const p = (n) => String(n).padStart(2, '0');
  return `${p(d.getUTCHours())}:${p(d.getUTCMinutes())}:${p(d.getUTCSeconds())}`;
}

function dateTimeStr(epoch) {
  if (!epoch) return '—';
  return `${dateStr(epoch)} ${timeStr(epoch)}`;
}

function minStr(minute) {
  if (minute === undefined || minute === null || isNaN(minute)) return '—';
  const p = (n) => String(n).padStart(2, '0');
  return `${p(Math.floor(minute / 60) % 24)}:${p(minute % 60)}`;
}

function parseMinStr(text) {
  const m = /^(\d{1,2}):(\d{2})$/.exec(String(text || '').trim());
  if (!m) return null;
  const h = parseInt(m[1], 10), mi = parseInt(m[2], 10);
  if (h > 23 || mi > 59) return null;
  return h * 60 + mi;
}

function offsetStr(min) {
  const sign = min < 0 ? '-' : '+';
  const a = Math.abs(min);
  const p = (n) => String(n).padStart(2, '0');
  return `UTC${sign}${p(Math.floor(a / 60))}:${p(a % 60)}`;
}

const TOAST_TTL = { error: 0, warn: 8000, ok: 3500, info: 3500 };
const MAX_VISIBLE = 3;

function toastEl() {
  let box = $('toasts');
  if (!box) {
    box = document.createElement('div');
    box.id = 'toasts';
    box.className = 'toasts';
    box.setAttribute('role', 'status');
    box.setAttribute('aria-live', 'polite');
    document.body.appendChild(box);
  }
  return box;
}

function toast(msg, level = 'info') {
  const box = toastEl();
  const kind = TOAST_TTL[level] === undefined ? 'info' : level;

  for (const n of box.children) {
    if (n.dataset.msg === msg) {
      clearTimeout(parseInt(n.dataset.timer || '0', 10));
      if (kind === 'error') return;
      n.dataset.timer = String(setTimeout(() => n.remove(), TOAST_TTL[kind]));
      return;
    }
  }

  const node = document.createElement('div');
  node.className = 'toast toast-' + kind;
  node.dataset.msg = msg;
  node.textContent = msg;
  if (kind === 'error') {
    const close = document.createElement('button');
    close.className = 'toast-x';
    close.type = 'button';
    close.setAttribute('aria-label', 'Закрыть');
    close.textContent = '×';
    close.addEventListener('click', () => node.remove());
    node.appendChild(close);
  }
  box.appendChild(node);

  while (box.children.length > MAX_VISIBLE) box.firstChild.remove();

  if (kind !== 'error') {
    node.dataset.timer = String(setTimeout(() => node.remove(), TOAST_TTL[kind]));
  }
}

// [BUG-003] Устройство управляет отоплением, поэтому изменяющие запросы

const TOKEN_KEY = 'th.auth.token';

function getToken() {
  try { return localStorage.getItem(TOKEN_KEY) || ''; } catch (e) { return ''; }
}

function setToken(v) {
  try { v ? localStorage.setItem(TOKEN_KEY, v) : localStorage.removeItem(TOKEN_KEY); }
  catch (e) {  }
}

function authHeaders(extra) {
  const h = Object.assign({}, extra || {});
  const t = getToken();
  if (t) h['X-Auth-Token'] = t;
  return h;
}

let tokenAskPending = null;

let confirmPending = null;

function askConfirm(opts) {
  if (confirmPending) return confirmPending;

  const o = opts || {};
  confirmPending = new Promise((resolve) => {
    const back = document.createElement('div');
    back.className = 'modal-back';

    const box = document.createElement('div');
    box.className = 'modal';

    const h = document.createElement('h3');
    h.textContent = o.title || 'Подтвердите действие';

    const p = document.createElement('p');
    p.className = 'modal-hint';
    p.textContent = o.text || '';

    const row = document.createElement('div');
    row.className = 'row';
    const ok = document.createElement('button');
    ok.className = 'btn';
    ok.textContent = o.okText || 'Удалить';
    const cancel = document.createElement('button');
    cancel.className = 'btn ghost';
    cancel.textContent = 'Отмена';
    row.append(ok, cancel);

    box.append(h, p, row);
    back.append(box);
    document.body.appendChild(back);

    function finish(v) {
      back.remove();
      confirmPending = null;
      resolve(!!v);
    }

    ok.addEventListener('click', () => finish(true));
    cancel.addEventListener('click', () => finish(false));
    back.addEventListener('click', (ev) => { if (ev.target === back) finish(false); });
    document.addEventListener('keydown', function onKey(ev) {
      if (ev.key !== 'Escape') return;
      ev.preventDefault();
      document.removeEventListener('keydown', onKey);
      finish(false);
    });

    cancel.focus();
  });
  return confirmPending;
}

function askToken() {
  if (tokenAskPending) return tokenAskPending;

  tokenAskPending = new Promise((resolve) => {
    const back = document.createElement('div');
    back.className = 'modal-back';

    const box = document.createElement('div');
    box.className = 'modal';

    const h = document.createElement('h3');
    h.textContent = 'Ключ доступа';

    const p = document.createElement('p');
    p.className = 'modal-hint';
    p.textContent = 'Введите токен, напечатанный в Serial-порту при первом запуске '
      + 'или при подъёме точки доступа Wi-Fi. Два блока по 8 символов, '
      + 'разделитель вводить не нужно.';

    const fields = [makeTokenField(), makeTokenField()];
    const err = document.createElement('div');
    err.className = 'ota-status';

    const row = document.createElement('div');
    row.className = 'row';
    const ok = document.createElement('button');
    ok.className = 'btn';
    ok.textContent = 'ОК';
    const cancel = document.createElement('button');
    cancel.className = 'btn ghost';
    cancel.textContent = 'Отмена';
    row.append(ok, cancel);

    const joined = () => fields[0].input.value + fields[1].input.value;

    const accept = () => {
      const v = joined();
      if (v.length !== 16) {
        err.textContent = `Введено ${v.length} из 16 символов`;
        (v.length < 8 ? fields[0].input : fields[1].input).focus();
        return;
      }
      finish(v);
    };

    function finish(v) {
      back.remove();
      tokenAskPending = null;
      resolve(v);
    }

    ok.addEventListener('click', accept);
    cancel.addEventListener('click', () => finish(null));
    back.addEventListener('click', (ev) => { if (ev.target === back) finish(null); });

    fields.forEach((f, i) => {
      const el = f.input;

      el.addEventListener('paste', (ev) => {
        ev.preventDefault();
        const text = (ev.clipboardData || window.clipboardData).getData('text') || '';
        const hex = text.toLowerCase().replace(/[^0-9a-f]/g, '');
        if (!hex) return;
        el.value = hex.slice(i * 8, i * 8 + 8);
        f.sanitize();
        if (hex.length > (i + 1) * 8 && i === 0) {
          fields[1].input.value = hex.slice(8, 16);
          fields[1].sanitize();
          fields[1].input.focus();
          fields[1].input.select();
        }
      });

      el.addEventListener('keydown', (ev) => {
        if (ev.key === 'Enter') { ev.preventDefault(); accept(); return; }
        if (ev.key === 'Escape') { ev.preventDefault(); finish(null); return; }

        if (ev.key === 'Backspace' && !el.value && i === 1) {
          ev.preventDefault();
          fields[0].input.focus();
        }
        if (ev.key === 'ArrowLeft' && i === 1 && el.selectionStart === 0) {
          ev.preventDefault();
          fields[0].input.focus();
        }
        if (ev.key === 'ArrowRight' && i === 0 && el.selectionStart === el.value.length) {
          ev.preventDefault();
          fields[1].input.focus();
        }
      });

      el.addEventListener('input', () => {
        f.sanitize();
        if (el.value.length === 8 && i === 0) {
          fields[1].input.focus();
          fields[1].input.select();
        }
      });
    });

    const sep = document.createElement('span');
    sep.className = 'token-sep';
    sep.textContent = '—';

    const wrap = document.createElement('div');
    wrap.className = 'token-fields';
    wrap.append(fields[0].input, sep, fields[1].input);

    box.append(h, p, wrap, err, row);
    back.appendChild(box);
    document.body.appendChild(back);

    try { fields[0].input.focus(); } catch (e) {  }
  });

  return tokenAskPending;
}

function makeTokenField() {
  const input = document.createElement('input');
  input.type = 'text';
  input.className = 'token';
  input.inputMode = 'text';
  input.maxLength = 8;
  input.placeholder = '••••••••';
  input.autocapitalize = 'off';
  input.autocomplete = 'off';
  input.autocorrect = 'off';
  input.spellcheck = false;
  input.setAttribute('autocapitalize', 'off');
  input.setAttribute('autocorrect', 'off');
  input.setAttribute('spellcheck', 'false');

  const sanitize = () => {
    const v = input.value.toLowerCase().replace(/[^0-9a-f]/g, '').slice(0, 8);
    if (v !== input.value) input.value = v;
  };

  return { input, sanitize };
}

async function authError(r, url) {
  if (r.status !== 401) return null;
  const v = await askToken();
  if (v === null) return new Error(`${url} — HTTP 401, токен не введён`);
  if (!v) return new Error(`${url} — HTTP 401, токен пуст`);
  setToken(v);
  return 'retry';
}

function openHtmlModal(title, html) {
  const back = document.createElement('div');
  back.className = 'modal-back';
  const box = document.createElement('div');
  box.className = 'modal';

  const body = document.createElement('div');
  body.innerHTML = html;

  // [BUG-016] Идёт ли сейчас запись прошивки. Пока идёт, блокировку реле

  let uploading = false;

  const closeBtn = document.createElement('button');
  closeBtn.className = 'btn';
  closeBtn.textContent = 'Закрыть';

  const closeModal = async () => {
    if (uploading) return;
    back.remove();
    try {
      await fetch('/api/update/confirm', {
        method: 'POST',
        headers: authHeaders(),
        cache: 'no-store',
      });
    } catch (e) {  }
  };

  closeBtn.addEventListener('click', closeModal);

  window.addEventListener('pagehide', () => {
    if (uploading) return;
    const done = (r) => { if (r && r.status === 401) console.warn('OTA: снятие блокировки отвергнуто (401)'); };
    let p;
    try {
      p = fetch('/api/update/confirm', {
        method: 'POST',
        headers: authHeaders(),
        cache: 'no-store',
        keepalive: true,
      }).then(done).catch(() => {});
    } catch (e) {
      p = null;
    }
    if (!p && navigator.sendBeacon) navigator.sendBeacon('/api/update/confirm');
  }, { once: true });

  const form = body.querySelector('form');
  if (form) {
    const input = form.querySelector('input[type=file]');
    const btn = form.querySelector('button[type=submit], button');
    const status = document.createElement('div');
    status.className = 'ota-status';
    form.addEventListener('submit', async (ev) => {
      ev.preventDefault();
      if (!input || !input.files || !input.files[0]) {
        status.textContent = 'Выберите файл прошивки (.bin)';
        return;
      }
      // [BUG-058] Тип образа: .bin → прошивка, littlefs.bin → файловая
      // система. Маркер уходит аргументом запроса (?fs=1): устройство
      // на стадии kStart выбирает раздел и пороги, а не пытается
      // угадывать по имени файла.
      const isFs = /\.littlefs\.bin$/i.test(input.files[0].name)
                || /(^|\/)littlefs\.bin$/i.test(input.files[0].name);
      // [BUG-059] Предпроверка образа чужой платы: страница устройства
      // отдаёт форме data-platform и data-fssize (ожидаемый размер FS-
      // образа этой платы). Расхождение показываем СРАЗУ, а не после
      // минуты передачи двух мегабайт и отказа «Ошибка обновления».
      // ВАЖНО: прошивку (firmware.bin) такой фильтр не проверяет — её
      // размеры у плат пересекаются, а точный образ firmware проверяет
      // само устройство своим порогом.
      if (form.dataset.platform && isFs && input.files[0].size !== Number(form.dataset.fssize)) {
        status.textContent = 'Это образ другой платы (ожидался размер '
          + form.dataset.fssize + ' Б, файл ' + input.files[0].size
          + ' Б). littlefs.bin должен быть собран для ЭТОЙ платы: '
          + form.dataset.platform + '.';
        return;
      }
      const target = isFs ? '/api/update?fs=1' : '/api/update';
      const fd = new FormData();
      fd.append('firmware', input.files[0]);
      uploading = true;
      if (btn) btn.disabled = true;
      closeBtn.disabled = true;
      status.textContent = isFs
        ? 'Отправка образа файловой системы… не закрывайте страницу'
        : 'Отправка… не закрывайте страницу';
      try {
        const r = await fetch(target, { method: 'POST', headers: authHeaders(), body: fd });
        const txt = await r.text();
        // [BUG-059] Успех считается ТОЛЬКО по тексту страницы: устройство
        // отвечает HTTP 200 и на неудачу (страница «Ошибка обновления»),
        // поэтому r.ok недостаточно — при загрузке littlefs.bin НЕ ТЕЙ
        // ПЛАТФОРМЫ (например, ESP8266-образ на ESP32) это показывало
        // «Файловая система принята, устройство перезагружается» вместо
        // отказа, и перезагрузка не приходила (стенд 06.10 10:34).
        const okMsg = isFs
          ? (txt.indexOf('Файловая система обновлена') >= 0)
          : (txt.indexOf('Прошивка установлена') >= 0);
        status.innerHTML = okMsg
          ? (isFs
              ? 'Файловая система принята, устройство перезагружается.'
              : 'Прошивка принята, устройство перезагружается.')
          : 'Ошибка: ' + (txt.replace(/<[^>]*>/g, ' ') || ('HTTP ' + r.status));

        uploading = false;
        closeBtn.disabled = false;
        if (btn) btn.disabled = false;
      } catch (e) {
        status.textContent = 'Ошибка сети: ' + e.message;
        uploading = false;
        closeBtn.disabled = false;
        if (btn) btn.disabled = false;
      }
    });
    form.appendChild(status);
  }

  if (title) box.appendChild(Object.assign(document.createElement('h3'), { textContent: title }));
  box.append(body, closeBtn);
  back.appendChild(box);

  back.addEventListener('click', (e) => { if (e.target === back) closeModal(); });
  document.body.appendChild(back);
}

async function getJSON(url, timeoutMs = 12000) {

  const ac = new AbortController();
  const timer = setTimeout(() => ac.abort(), timeoutMs);
  try {
    const r = await fetch(url, { cache: 'no-store', signal: ac.signal });
    if (!r.ok) throw new Error(`${url} — HTTP ${r.status}${await errorDetail(r)}`);
    return await r.json();
  } catch (e) {
    if (e && e.name === 'AbortError') {
      throw new Error(`${url} — нет ответа ${timeoutMs / 1000} с`);
    }
    throw e;
  } finally {
    clearTimeout(timer);
  }
}

async function errorDetail(r) {
  try {
    const b = await r.json();
    return b && typeof b.error === 'string' && b.error ? `, ${b.error}` : '';
  } catch (e) {
    return '';
  }
}

async function putJSON(url, body, prompted) {
  const r = await fetch(url, {
    method: 'PUT',
    headers: authHeaders({ 'Content-Type': 'application/json' }),
    body: JSON.stringify(body),
    cache: 'no-store',
  });
  if (!r.ok) {
    if (r.status === 401 && !prompted) {
      const e = await authError(r, url);
      if (e === 'retry') return putJSON(url, body, true);
      if (e) throw e;
    }
    throw new Error(r.status === 401
      ? `${url} — HTTP 401, токен отвергнут. Проверьте 16 символов в Serial-порту.`
      : `${url} — HTTP ${r.status}${await errorDetail(r)}`);
  }
  return r.json();
}

async function post(url, prompted) {
  const r = await fetch(url, {
    method: 'POST',
    headers: authHeaders(),
    cache: 'no-store',
  });
  if (!r.ok) {
    if (r.status === 401 && !prompted) {
      const e = await authError(r, url);
      if (e === 'retry') return post(url, true);
      if (e) throw e;
    }
    throw new Error(r.status === 401
      ? `${url} — HTTP 401, токен отвергнут. Проверьте 16 символов в Serial-порту.`
      : `${url} — HTTP ${r.status}${await errorDetail(r)}`);
  }
  return r.json();
}

const state = {
  graph: [],
  graphInterval: 300,

  graphError: null,
  hoursError: null,
  hours: [],
  range: '24h',
  last: null,
  cyc: { heating: 0, cooling: 0, weights: '—' },
  netChannels: {},
  ws: null,
  wsRetry: 1000,
  wsPending: false,        // [A-M5] уже запланировано одно переподключение
  wsRetryTimer: null,      // [A-M5] таймер переподключения (для отмены)
  wsFails: 0,
  pollTimer: null,
  settingsDirtyLocal: false,

  localDirty: new Set(),

  // [v3] Время. Одно поле на всё: и подпись карточки, и ось графика, и

  clock: { epoch: 0, valid: false, offsetMin: 0, source: 'none' },

  // [v3] Расписание: точки приходят из GET /api/schedule и правятся здесь.

  sched: {
    points: [],
    enabled: false,
    deviceState: 'off',
    nextChange: 0,
    dirty: false,
    deviceDirty: false,
    loaded: false,
  },
};

function activeSetpointOf(s) {
  if (!s) return null;
  if (typeof s.activeSetpoint === 'number') return s.activeSetpoint;
  const sc = s.schedule;
  if (sc && typeof sc.activeSetpoint === 'number') return sc.activeSetpoint;
  return null;
}

function renderStatus(s) {
  state.last = s;

  const badge = $('modeBadge');
  badge.textContent = s.mode;
  badge.className = 'badge ' + (
    s.mode === 'NORMAL' ? 'normal'
      : s.mode === 'SENSOR BACKUP' ? 'backup'
        : s.mode === 'SAFE MODE' ? 'safe' : 'boot');

  $('curTemp').innerHTML = (s.temperatureValid ? s.temperature.toFixed(2) : '--.--')
    + '<span class="unit">°C</span>';
  $('curTempSub').textContent =

    `filtered: ${s.temperatureValid ? s.filteredTemperature.toFixed(2) : '--.--'} °C` +
    ` · hysteresis ${s.hysteresis.toFixed(2)} °C · k ${s.k.toFixed(2)}`;

  const rs = $('relayState');
  rs.textContent = s.relay ? 'ON' : 'OFF';
  rs.className = 'relay-state' + (s.relay ? ' on' : '');
  $('cardHero').querySelector('.hero-relay').classList.toggle('on', s.relay);
  $('cycleText').textContent = 'cycle ' + (s.currentCycle || '00:00:00');
  $('curCycle').textContent = s.currentCycle || '--';

  // [v3] Время и расписание. Вызывается здесь же, а не по setInterval:

  renderClock(s.clock);
  renderSchedule(s.schedule);

  // [v3] Разница между ручной и действующей уставкой — под ползунком.

  const spNote = $('setpointActiveNote');
  const manual = (typeof s.setpoint === 'number') ? s.setpoint : null;
  const active = activeSetpointOf(s);
  if (manual !== null && active !== null && Math.abs(active - manual) > 0.005) {
    spNote.hidden = false;
    spNote.textContent =
      `Ползунок задаёт ручную уставку ${manual.toFixed(2)} °C. Сейчас действует ` +
      `${active.toFixed(2)} °C — по расписанию.`;
  } else {
    spNote.hidden = true;
  }

  const sen = s.sensors || {};
  paintSensor(0, sen.online0, sen.valid0, sen.raw0, sen.rom0, sen.failures0,
              sen.slot0, sen.absentScans0);
  paintSensor(1, sen.online1, sen.valid1, sen.raw1, sen.rom1, sen.failures1,
              sen.slot1, sen.absentScans1);

  if (typeof sen.sensorRebinds === 'number') {
    if (state.lastRebinds === undefined) state.lastRebinds = sen.sensorRebinds;
    else if (sen.sensorRebinds > state.lastRebinds) {
      const roms = [sen.rom0, sen.rom1].filter(Boolean).join(' и ');
      toast('Датчик подключён: ' + (roms || 'новый адрес') + ' — канал занят', 'ok');
      state.lastRebinds = sen.sensorRebinds;
    }
  }

  const recSamples = s.recoverySamples !== undefined ? s.recoverySamples : sen.recoverySamples;
  if (recSamples !== undefined && recSamples > 0 && recSamples < 5) {
    $('recoveryLine').hidden = false;
    $('recoverySamples').textContent = recSamples;
  } else if (recSamples >= 5 && (s.sensor0 || s.sensor1)) {
    $('recoveryLine').hidden = false;
    $('recoverySamples').textContent = recSamples;
  } else {
    $('recoveryLine').hidden = true;
  }

  const dvPill = $('sensorDivergence');
  if (dvPill) {
    const ch = s.outlierChannel;
    const excluded = ch === 0 || ch === 1;
    const has = s.divergenceSeconds > 0 || excluded;
    dvPill.hidden = !has;
    if (has) {
      dvPill.textContent = ch === 0 ? 'датчик 1 отклонён'
        : (ch === 1 ? 'датчик 2 отклонён' : 'расхождение датчиков');
      dvPill.className = 'pill warn';
    }
  }

  if (!state.settingsDirtyLocal) {
    setInput('setpoint', s.setpoint);
    setInput('hysteresis', s.hysteresis);
    setInput('k', s.k);
    $('autoMode').checked = !!s.autoMode;
  }

  $('lastHeating').textContent = s.lastHeating ? `${s.lastHeating} (${fmtMin(s.lastHeatingSeconds)})` : '—';
  $('lastCooling').textContent = s.lastCooling ? `${s.lastCooling} (${fmtMin(s.lastCoolingSeconds)})` : '—';

  const b = s.backup || {};
  const backupOn = s.mode === 'SENSOR BACKUP' || s.mode === 'SAFE MODE';
  $('backupCard').hidden = !backupOn;
  if (backupOn) {
    $('backupPhase').textContent = b.phase || '—';

    if (b.suspended) {
      $('backupElapsed').textContent = 'нагрев приостановлен';
      $('backupRemaining').textContent = 'регулирование выключено';
      $('backupDuration').textContent = '';
    } else {
      $('backupElapsed').textContent = 'прошло ' + (b.phaseElapsed || '00:00:00');
      $('backupRemaining').textContent = b.phaseRemaining || '—';
      $('backupDuration').textContent = 'из ' + (b.phaseDuration || '00:00:00');
    }

    const reasonEl = $('backupReason');
    if (b.coldStart) {
      reasonEl.textContent =
        'Длительности фаз фиксированные: 30 мин нагрев, 30 мин остывание. ' +
        'История циклов не использовалась — после загрузки не было ни одного измерения.';
    } else if (b.lastTempValid) {
      const age = b.lastTempAgeMinutes !== undefined
        ? fmtDur(b.lastTempAgeMinutes * 60)
        : fmtDur(b.lastTempAgeSeconds);
      reasonEl.textContent =
        `Обратной связи нет. Последнее измерение ${b.lastTemperature !== undefined ? b.lastTemperature.toFixed(2) : '—'} °C ` +
        `было ${age} назад; фазы идут по длительностям последних успешных циклов.`;
    } else {
      reasonEl.textContent =
        'Обратной связи нет: ни одного достоверного измерения с загрузки. ' +
        'Длительности фаз фиксированные.';
    }

    $('backupCycles').textContent =
      `Справочно: взвешенная оценка нагрева ${b.estimatedHeating || '—'} · оценка остывания ${b.estimatedCooling || '—'}` +
      ` · доступных циклов: ${state.cyc.heating} нагрев / ${state.cyc.cooling} остывание` +
      ` · веса ${state.cyc.weights}`;
  }

  if (s.interruptedCycleSeconds > 0) {
    $('interrupted').hidden = false;
    $('interrupted').textContent =
      `Предыдущая сессия закончилась незавершённым циклом (${fmtDur(s.interruptedCycleSeconds)}). ` +
      `В историю он не записан — только завершённые циклы попадают в статистику.`;
  } else {
    $('interrupted').hidden = true;
  }

  if (s.lostCycleSeconds > 0) {
    $('lostCycles').hidden = false;
    $('lostCycles').textContent =
      `Аварийные отключения отняли у отопления ${fmtDur(s.lostCycleSeconds)} ` +
      `за текущую сессию. В историю это не записано (только завершённые ` +
      `циклы), но время показано, чтобы потери не были молчаливыми.`;
  } else {
    $('lostCycles').hidden = true;
  }

  const sy = s.system || {};
  const wf = s.wifi || {};
  $('firmware').textContent = sy.firmware || '—';
  $('uptime').textContent = fmtUptime(sy.uptimeSeconds || 0);

  const heapBytes = s.liveHeapBytes !== undefined ? s.liveHeapBytes : sy.freeHeap;
  $('heap').textContent = heapBytes ? `${(heapBytes / 1024).toFixed(1)} KB` : '—';
  $('nvsInfo').textContent = sy.nvsHealthy
    ? `${sy.nvsWrites} записей / ${sy.nvsErases} стираний`
    : 'NVS недоступна';

  const ds = s.system?.diagnostics || s.diagnostics || {};
  const hasSen = typeof sen.online0 === 'boolean';
  const healthy = hasSen
    ? [0, 1].filter((i) => sen['online' + i] && sen['valid' + i]).length
    : null;

  const crc   = ds.crcErrors ?? 0;
  const bus   = ds.busErrors ?? 0;
  const resets = ds.powerOnResets ?? 0;
  const stuck = ds.stuckTrips ?? 0;
  const faults = (crc + bus + resets + stuck);

  let diagText;
  if (!hasSen) {

    diagText = 'нет данных';
  } else {
    diagText = `Исправно ${healthy}`;
    if (faults > 0) {
      diagText += ` · CRC: ${crc} · обрыв: ${bus} · перезапуск: ${resets}` +
                  ` · залипаний: ${stuck} (с перезагрузки)`;
    }
    if ((ds.stuckFalseAlarms ?? 0) > 0) {
      diagText += ` · ложных тревог: ${ds.stuckFalseAlarms}`;
    }
  }
  const diagEl = $('sensorDiag');
  diagEl.textContent = diagText;

  diagEl.classList.toggle('diag-bad', hasSen && healthy < 2);
  diagEl.classList.toggle('diag-none', !hasSen);

  $('wifiState').textContent = wf.connected ? `подключено (${wf.rssi} dBm)` : 'не подключено';

  const bi = $('buildInfo');
  if (bi) {
    bi.textContent = `UI v${UI_VERSION} · прошивка ${sy.firmware || '—'} · собрана ${sy.buildTime || '—'} · на устройстве ${fmtUptime(sy.uptimeSeconds || 0)}`;
  }

  const mdns = wf.mdns || '';
  $('wifiNet').textContent = wf.connected
    ? `${wf.ip || '—'}${mdns ? ` · http://${mdns}.local` : ''}`
    : '—';

  const apRow = $('apRow');
  if (wf.apActive) {
    apRow.hidden = false;

    $('apInfo').textContent = `${wf.apSsid} \u2192 ${wf.apIp}`;
  } else {
    apRow.hidden = true;
  }

  const apPassEl = $('apPass');
  if (apPassEl) {
    apPassEl.textContent = wf.apPassword || 'см. Serial-порт при запуске';
  }

  const wifiCard = $('wifiCard');
  if (wifiCard) {
    wifiCard.hidden = !(wf.apActive && location.hostname === wf.apIp);
  }

  const ns = $('netStatus');
  const nsText = $('netStatusText');
  if (wf.connected) {
    ns.dataset.state = 'ok';
    nsText.textContent = `подключено к «${wf.ssid}», IP ${wf.ip}` +
                         (wf.apActive ? ' (точка доступа также доступна)' : '');
  } else if (wf.ssid) {
    ns.dataset.state = 'bad';
    nsText.textContent = wf.wlStatus && wf.wlStatus !== 'IDLE' && wf.wlStatus !== 'подключено'
      ? `не подключено к «${wf.ssid}»: ${wf.wlStatus}` +
        (wf.fails ? `, попыток: ${wf.fails}` : '') +
        (wf.apActive ? ' · настройка доступна через точку доступа' : '')
      : `не подключено к «${wf.ssid}»` +
        (wf.apActive ? ' · настройка доступна через точку доступа' : '');
  } else {
    ns.dataset.state = 'warn';
    nsText.textContent = 'сеть не настроена';
  }
  $('apHelp').hidden = !wf.apActive;
  updateGraphHint();

  const prevMode = state.lastMode;
  if (prevMode !== undefined && prevMode !== s.mode) {

    const reason = s.lastReason !== undefined ? s.lastReason : state.lastReason;
    if (s.mode === 'SAFE MODE') {
      if (reason === 4) {

        toast('Датчик не реагирует на нагрев и охлаждение — отопление выключено',
              'error');
      } else if (reason === 2) {
        toast('Нет измерений и нет истории циклов — отопление выключено', 'error');
      } else {
        toast('Оба датчика недоступны, отопление выключено', 'error');
      }
    } else if (s.mode === 'SENSOR BACKUP') {
      toast('Оба датчика потеряны — работа по статистике циклов', 'warn');
    } else if (s.mode === 'NORMAL') {
      toast('Датчики восстановлены, режим NORMAL', 'ok');
    }
  }
  state.lastMode = s.mode;
  state.lastReason = s.lastReason;

  if (s.stuckVerifying && !state.warnedStuckVerify) {
    toast('Проверка датчика: отопление временно выключено, ждём остывания',
          'info');
  }
  state.warnedStuckVerify = !!s.stuckVerifying;

  const online0 = s.s0o !== undefined ? s.s0o : !!sen.online0;
  const online1 = s.s1o !== undefined ? s.s1o : !!sen.online1;
  const anySensor = online0 || online1;
  if (state.sensorsOk === true && !anySensor) {
    toast('Один из датчиков перестал отвечать — работаем на оставшемся', 'warn');
  } else if (state.sensorsOk === false && anySensor) {
    toast('Датчики снова на связи', 'ok');
  }
  state.sensorsOk = anySensor;

  const latchedNoData = s.relayLatchedNoData !== undefined
    ? !!s.relayLatchedNoData
    : (!!s.relayForcedOff && (s.mode === 'SENSOR BACKUP' || s.mode === 'SAFE MODE'));
  if (latchedNoData && !state.warnedLatched) {
    toast('Реле выключено защитой: датчиков нет, автомат работает без данных — '
          + 'нужен осмотр датчиков', 'error');
  }
  state.warnedLatched = latchedNoData;

  if (s.relayForcedOff && !state.warnedForcedOff) {
    toast('Реле принудительно выключено контролем живости цикла', 'error');
  }
  state.warnedForcedOff = !!s.relayForcedOff;

  const otaLock = !!s.otaLocked;
  const otaBanner = $('otaLockBanner');
  if (otaBanner) otaBanner.hidden = !otaLock;
  if (otaLock && !state.warnedOtaLock) {
    toast('Реле заблокировано: открыто обновление прошивки', 'warn');
  }
  state.warnedOtaLock = otaLock;

  drawChart();
}

function updateGraphHint() {
  const el = $('graphHint');
  if (!el) return;

  const fail = (state.range === '6d') ? state.hoursError : state.graphError;
  if (fail) {
    el.textContent = 'График не обновлён: не удалось получить данные с устройства — ' + fail;
    return;
  }
  if (state.range === '6d') {
    const n = (state.hours || []).length;
    el.textContent = `6 сут · агрегаты по часам из Flash · доступно ${n} ч · шаг 1 ч`;
  } else if (!state.graph.length) {

    el.textContent = '24 ч · шаг 5 мин, из памяти · данных пока нет '
                     + '(кольцо живёт только в ОЗУ, после перезагрузки начинается заново)';
  } else {
    const h = state.graphInterval * state.graph.length / 3600;
    el.textContent = `24 ч · шаг 5 мин, из памяти · доступно ${h.toFixed(1)} ч`;
  }
}

function paintSensor(idx, online, valid, raw, rom, fails, slot, absent) {
  const box = $(`sensor${idx}Box`);
  const t = $(`sensor${idx}Temp`);
  const p = $(`sensor${idx}State`);

  const freeChannel = slot === -1;
  const romKnown = rom !== undefined;
  const romOk = romKnown && !!rom && !freeChannel;

  box.classList.toggle('lost', !romOk || (!online && romOk));
  t.textContent = (valid ? Number(raw).toFixed(2) : '--.--') + ' °C';
  $(`sensor${idx}Rom`).textContent = romOk ? rom : '—';

  if (!romKnown)   { p.textContent = 'нет связи';        p.className = 'pill'; }
  else if (freeChannel) { p.textContent = 'канал свободен — вставьте датчик';
                          p.className = 'pill warn'; }
  else if (!rom)    { p.textContent = 'нет адреса';       p.className = 'pill'; }
  else if (online && valid) { p.textContent = 'OK';      p.className = 'pill ok'; }
  else if (absent > 0) { p.textContent = `нет на шине, ждём (${absent})`;
                         p.className = 'pill lost'; }
  else if (online)  { p.textContent = 'нет данных';      p.className = 'pill'; }
  else { p.textContent = `ошибка (${fails || 0})`;      p.className = 'pill lost'; }
}

// ================================================================ ЧАСЫ [v3]

const CLOCK_SOURCE_NAME = {
  rtc: 'RTC DS3231',
  sntp: 'NTP (сеть)',
  none: 'нет',
};

function renderClock(c) {
  if (!c) return;

  state.clock.offsetMin = c.utcOffsetMin || 0;
  state.clock.source = c.source || 'none';

  const liveValid = state.last && state.last.clockLiveValid;
  const liveEpoch = state.last && state.last.clockLiveEpoch;
  const valid = (liveValid !== undefined) ? liveValid : c.valid;
  const epoch = (liveEpoch !== undefined) ? liveEpoch : c.epochUtc;
  state.clock.valid = !!valid;
  state.clock.epoch = valid ? (epoch || 0) : 0;

  $('clockNow').textContent = state.clock.epoch
    ? dateTimeStr(state.clock.epoch)
    : '— время неизвестно —';

  $('clockSrcName').textContent = CLOCK_SOURCE_NAME[c.source] || (c.source || '—');

  $('clockLastNtp').textContent = c.lastNtpSyncUtc
    ? dateTimeStr(c.lastNtpSyncUtc)
    : (c.source === 'sntp' ? 'сейчас' : 'не было');

  let rtc = 'модуль не отвечает';
  if (c.rtcPresent) {
    if (c.rtcBadData) rtc = 'отвечает, но дата негодна';
    else if (c.rtcOscStopped) rtc = 'отвечает, осциллятор останавливался';
    else rtc = 'отвечает, время достоверно';
    if (c.rtcDriftValid) {
      const d = c.rtcDriftSeconds;
      rtc += `, расхождение ${d > 0 ? '+' : ''}${d} с`;
    }
    if (c.lastRtcCheckUtc) rtc += `, проверка ${timeStr(c.lastRtcCheckUtc)}`;
  }
  $('clockRtc').textContent = rtc;
  $('clockOffset').textContent = offsetStr(c.utcOffsetMin || 0);

  const warn = $('clockWarn');
  if (!c.valid) {
    let why = '';
    if (c.rtcBadData) why = 'RTC отвечает, но держит негодную дату';
    else if (!c.rtcPresent) why = 'модуль RTC DS3231 не отвечает';
    else if (c.source === 'none') why = 'нет ни RTC, ни сети';
    else why = 'источник времени недоступен';
    warn.hidden = false;
    warn.textContent =
      `Время неизвестно (${why}). Отопление и регулирование работают, но расписание ` +
      `не действует: вместо него применяется ручная уставка. Даты в журнале циклов ` +
      `и на графике недоступны.`;
  } else {
    warn.hidden = true;
  }
}

// ================================================================ РАСПИСАНИЕ [v3]

const SCHED_STATE_TEXT = {
  off: 'Расписание выключено — действует ручная уставка.',
  active: 'Расписание действует: уставка меняется по точкам ниже.',
  'no-time': 'Расписание включено, но ВРЕМЕНИ НЕТ: действует ручная уставка. ' +
             'Расписание заработает само, как только появятся часы (RTC или сеть).',

  'unverified-time': 'Время НЕ ПОДТВЕРЖДЕНО: RTC работал без батарейки, дата ' +
                     'правдоподобна, но часы стояли. Действует ручная уставка. ' +
                     'Поставьте батарейку в DS3231 или дождитесь синхронизации ' +
                     'по сети — расписание заработает само.',
};

function renderSchedule(sc) {
  if (!sc) return;

  state.sched.deviceState = sc.state;
  state.sched.nextChange = sc.nextChange || 0;
  state.sched.deviceDirty = !!sc.dirty;

  $('schedManual').textContent = (sc.manualSetpoint ?? 0).toFixed(2) + ' °C';
  $('schedActive').textContent = (sc.activeSetpoint ?? 0).toFixed(2) + ' °C';
  $('schedState').textContent = SCHED_STATE_TEXT[sc.state] || SCHED_STATE_TEXT.off;

  if (sc.state === 'active' && sc.nextChange) {
    $('schedNext').textContent =
      `Следующая смена: ${dateTimeStr(sc.nextChange)} (${minStr(nextPointMinute(sc.nextChange))})`;
  } else if (sc.state === 'no-time') {
    $('schedNext').textContent = 'Следующая смена неизвестна: нет времени.';
  } else if (sc.state === 'unverified-time') {
    $('schedNext').textContent = 'Следующая смена неизвестна: время не подтверждено.';
  } else {
    $('schedNext').textContent = 'Следующая смена: расписание выключено.';
  }
}

function nextPointMinute(epoch) {
  if (!epoch) return 0;
  return Math.floor(((epoch + state.clock.offsetMin * 60) % 86400) / 60);
}

function renderScheduleEditor() {
  const box = $('schedPoints');
  if (!box) return;
  const pts = state.sched.points;
  if (!pts.length) {
    box.innerHTML = '<div class="small">Точек нет. Добавьте первую — расписание ' +
                    'станет суточным: уставка между точками постоянна.</div>';
    return;
  }
  box.innerHTML = pts.map((p, i) => `
    <div class="sched-pt" data-i="${i}">
      <input type="time" class="sp-min" value="${minStr(p.minute)}"
             step="60" aria-label="Время точки ${i + 1}">
      <input type="number" class="sp-val" value="${(p.setpoint / 100).toFixed(2)}"
             step="0.01" min="10" max="30" aria-label="Уставка точки ${i + 1}">
      <span class="unit">°C</span>
      <button type="button" class="sched-x" data-del="${i}"
              aria-label="Удалить точку ${i + 1}">×</button>
    </div>`).join('');
}

async function loadSchedule() {
  try {
    const r = await getJSON('/api/schedule');

    if (!state.sched.dirty) {
      state.sched.points = (r.points || []).map((p) => ({
        minute: p.minute, setpoint: p.setpoint,
      }));
      state.sched.enabled = !!r.enabled;
    }
    state.sched.loaded = true;
    const en = $('schedEnabled');

    if (en && !state.sched.dirty && document.activeElement !== en) {
      en.checked = !!r.enabled;
    }
    renderScheduleEditor();
  } catch (e) {
    console.warn('Расписание: не удалось получить /api/schedule —', e.message);
  }
}

function markScheduleDirty() {
  state.sched.dirty = true;
  $('schedSaveState').textContent =
    'Есть несохранённые правки. Нажмите «Сохранить расписание».';
}

async function saveSchedule() {
  const minutes = [];
  const setpoints = [];
  for (const p of state.sched.points) {
    if (p.minute === null || p.minute === undefined) {
      toast('У одной из точек не задано время', 'error');
      return;
    }
    minutes.push(p.minute);

    setpoints.push(p.setpoint / 100);
  }
  try {
    const res = await putJSON('/api/schedule', {
      enabled: $('schedEnabled').checked,
      minutes: minutes,
      setpoints: setpoints,
    });
    state.sched.dirty = false;

    await loadSchedule();
    $('schedSaveState').textContent =
      `Принято: точек ${res.count}. Устройство запишет во Flash через 5 с без изменений.`;
    toast('Расписание сохранено', 'ok');
  } catch (e) {
    $('schedSaveState').textContent = 'Ошибка сохранения: ' + e.message;
    toast('Ошибка сохранения расписания: ' + e.message, 'error');
  }
}

function drawChart() {
  const cv = $('chart');
  if (!cv) return;
  const dpr = window.devicePixelRatio || 1;
  const w = cv.clientWidth;
  const h = cv.clientHeight;
  if (cv.width !== w * dpr || cv.height !== h * dpr) {
    cv.width = w * dpr; cv.height = h * dpr;
  }
  const g = cv.getContext('2d');
  g.setTransform(dpr, 0, 0, dpr, 0, 0);
  g.clearRect(0, 0, w, h);

  const css = getComputedStyle(document.documentElement);
  const C = (n) => css.getPropertyValue(n).trim();
  const padL = 38, padR = 34, padT = 12, padB = 18;
  const iw = w - padL - padR, ih = h - padT - padB;

  // [v3] Ось X — РЕАЛЬНОЕ ВРЕМЯ, когда оно известно, и uptime, когда нет.

  let pts;
  let useEpoch = false;
  if (state.range === '6d') {
    const n = state.hours || [];
    if (!n.length) {
      g.fillStyle = C('--fg-dim'); g.font = '12px system-ui'; g.textAlign = 'center';
      g.fillText('история ещё не накоплена (нужен 1 час работы)', w / 2, h / 2);
      return;
    }
    const baseHour = (state.last && state.last.graphBaseEpochHour) || 0;

    useEpoch = !!(state.clock.valid && state.last && state.last.graphTimeKnown && baseHour);

    pts = n.map((a) => [useEpoch ? (baseHour + a[0]) * 3600 : a[0] * 3600,
                        a[1], a[1], a[1], a[4] > 0 ? 1 : 0, a[5] ? 1 : 0]);
  } else {
    const up = (state.last && state.last.system) ? state.last.system.uptimeSeconds : 0;
    if (state.clock.valid && state.graph.length) {
      useEpoch = true;
      pts = state.graph.map((p) => [state.clock.epoch - (up - p[0]),
                                    p[1], p[2], p[3], p[4], p[5]]);
    } else {
      pts = state.graph.slice();
    }

    if (state.last) {
      const sp = activeSetpointOf(state.last);
      const x = useEpoch ? state.clock.epoch : up;
      pts.push([x, state.last.temperature * 100, state.last.filteredTemperature * 100,
                (sp === null ? state.last.setpoint : sp) * 100,
                state.last.relay ? 1 : 0, 1]);
    }
  }
  if (pts.length < 2) {
    g.fillStyle = C('--fg-dim'); g.font = '12px system-ui'; g.textAlign = 'center';

    const fail = (state.range === '6d') ? state.hoursError : state.graphError;
    g.fillText(fail ? 'не удалось получить график' : 'накопление данных…', w / 2, h / 2);
    return;
  }

  let tmin = Infinity, tmax = -Infinity;
  for (const p of pts) {
    if (p[1] > -1000) { tmin = Math.min(tmin, p[1]); tmax = Math.max(tmax, p[1]); }
    if (p[2] > -1000) { tmin = Math.min(tmin, p[2]); tmax = Math.max(tmax, p[2]); }
    tmin = Math.min(tmin, p[3]); tmax = Math.max(tmax, p[3]);
  }
  if (!isFinite(tmin) || !isFinite(tmax)) return;
  if (tmax - tmin < 1) { tmax += 0.5; tmin -= 0.5; }
  const pad = (tmax - tmin) * 0.12;
  tmin -= pad; tmax += pad;

  const t0 = pts[0][0], t1 = pts[pts.length - 1][0];
  const span = Math.max(1, t1 - t0);
  const X = (t) => padL + ((t - t0) / span) * iw;
  const Y = (v) => padT + ih - ((v - tmin) / (tmax - tmin)) * ih;

  g.strokeStyle = C('--line'); g.lineWidth = 1;
  g.fillStyle = C('--fg-dim'); g.font = '10px system-ui'; g.textAlign = 'right'; g.textBaseline = 'middle';

  const stepC = ((tmax - tmin) / 4) / 100;
  const dec = stepC >= 0.1 ? 1 : 2;
  for (let i = 0; i <= 4; i++) {
    const v = tmin + (tmax - tmin) * i / 4;
    const y = Y(v);
    g.beginPath(); g.moveTo(padL, y); g.lineTo(w - padR, y); g.stroke();
    g.fillText((v / 100).toFixed(dec), padL - 5, y);
  }
  g.textAlign = 'center'; g.textBaseline = 'top';
  // [v3] Подписи оси X. При известном времени — настоящее время суток, при

  if (useEpoch) {
    g.fillText(timeStr(t0).slice(0, 5), padL, h - padB + 4);
    g.fillText(timeStr(t1).slice(0, 5), w - padR, h - padB + 4);

    if (state.range === '24h' &&
        dateStr(t0) !== dateStr(t1)) {
      g.fillText(dateStr(Math.round((t0 + t1) / 2)).slice(0, 5),
                 padL + iw / 2, h - padB + 4);
    }
  } else {
    g.fillText(state.range === '6d' ? `${Math.round(span / 3600)} ч назад` : hoursLabel(t0),
               padL, h - padB + 4);
    g.fillText(state.range === '6d' ? 'сейчас' : hoursLabel(t1),
               w - padR, h - padB + 4);
  }

  g.fillStyle = C('--bad');
  g.globalAlpha = 0.16;
  for (let i = 1; i < pts.length; i++) {
    if (pts[i][4]) {
      const x0 = X(pts[i - 1][0]), x1 = X(pts[i][0]);
      g.fillRect(x0, padT, Math.max(1, x1 - x0), ih);
    }
  }
  g.globalAlpha = 1;

  const line = (idx, color, width) => {
    g.strokeStyle = color; g.lineWidth = width; g.lineJoin = 'round';
    g.beginPath();
    let started = false;
    for (const p of pts) {
      if (p[idx] <= -1000) { started = false; continue; }
      const x = X(p[0]), y = Y(p[idx]);
      if (!started) { g.moveTo(x, y); started = true; } else g.lineTo(x, y);
    }
    g.stroke();
  };

  line(3, C('--setp'), 1.5);
  line(1, C('--raw'), 1.5);
  line(2, C('--filt'), 2.2);

  const last = pts[pts.length - 1];
  g.fillStyle = last[4] ? C('--bad') : C('--filt');
  g.beginPath(); g.arc(X(last[0]), Y(last[2]), 3.2, 0, Math.PI * 2); g.fill();
}

function hoursLabel(t) {

  const nowSec = (state.last && state.last.system)
    ? (state.last.system.uptimeSeconds || 0) : 0;
  const hoursAgo = Math.round((nowSec - t) / 3600);
  if (hoursAgo <= 0) return 'сейчас';
  if (hoursAgo < 24) return `-${hoursAgo} ч`;
  return `-${Math.round(hoursAgo / 24)} дн`;
}

async function loadGraph() {
  try {
    const g = await getJSON('/api/graph');
    state.graphInterval = g.intervalSec || 300;
    state.graph = dropWrapped(g.points || []);
    state.graphError = null;
    if (state.range === '6d') await loadGraphHistory();
    else updateGraphHint();
    drawChart();
  } catch (e) {

    state.graphError = (e && e.message) ? e.message : String(e);
    console.warn('График: не удалось получить /api/graph —', state.graphError);
    updateGraphHint();
    drawChart();
  }
}

function dropWrapped(points) {
  for (let i = 1; i < points.length; i++) {
    if (points[i][0] < points[i - 1][0]) {
      console.warn('График: переполнение uptime, оставлено точек',
                   points.length - i, 'из', points.length);
      return points.slice(i);
    }
  }
  return points;
}

async function loadGraphHistory() {
  try {
    const h = await getJSON('/api/graph/history');
    const hrs = h.hours || [];

    state.hours = hrs.slice().sort((a, b) => a[0] - b[0]);
    state.hoursError = null;
  } catch (e) {
    state.hours = [];

    state.hoursError = (e && e.message) ? e.message : String(e);
    console.warn('График: не удалось получить /api/graph/history —', state.hoursError);
  }
  updateGraphHint();
  drawChart();
}

function setRange(r) {
  state.range = r;
  $('range24').classList.toggle('on', r === '24h');
  $('range6d').classList.toggle('on', r === '6d');
  if (r === '6d') loadGraphHistory();
  else { updateGraphHint(); drawChart(); }
}

async function loadHistory() {
  try {
    const h = await getJSON('/api/history');
    fillList('heatingList', h.heating || []);
    fillList('coolingList', h.cooling || []);
    state.cyc.heating = h.counts ? h.counts.heating : 0;
    state.cyc.cooling = h.counts ? h.counts.cooling : 0;
    state.cyc.weights = h.weights ? `[${h.weights.join(', ')}]` : '—';
    // [v3] Таблица с датами. Строится здесь же, из того же ответа: отдельный

    state.clock.offsetMin = h.utcOffsetMin || state.clock.offsetMin;
    fillCycleTable(h);
    if (state.last) renderStatus(state.last);
  } catch (e) {  }
}

// [v3] Heating/Cooling history рисуются ТАБЛИЦЕЙ в стиле журнала циклов:

function fillList(id, arr) {
  const body = $(id);
  if (!arr.length) {
    body.innerHTML = '<tr class="empty"><td colspan="2">нет данных</td></tr>';
    return;
  }
  body.innerHTML = arr.map((c) => {
    const hasTime = !!c.endEpoch;
    const start = hasTime && c.startLocal ? c.startLocal.slice(11) : null;
    const title = hasTime && c.startLocal
      ? `${c.startLocal} — ${fmtDur(c.seconds)}`
      : 'время неизвестно';
    return `<tr title="${title}">
      <td${hasTime && start ? '' : ' class="no-time"'}>${start || '—'}</td>
      <td class="ta-r">${fmtDur(c.seconds)}</td>
    </tr>`;
  }).join('');
}

// [v3] Журнал циклов одной таблицей: дата, начало, тип, длительность.

function fillCycleTable(h) {
  const body = $('cycTableBody');
  if (!body) return;
  const rows = [];
  const push = (c, type) => {
    if (!c) return;
    const hasTime = !!c.endEpoch;
    rows.push({
      epoch: c.endEpoch || 0,
      date: hasTime ? dateStr(c.startEpoch || c.endEpoch) : '—',
      start: hasTime ? timeStr(c.startEpoch || c.endEpoch).slice(0, 8) : '—',
      type,

      dur: c.seconds !== undefined ? fmtDur(c.seconds) : (c.duration || '—'),
      cls: type === 'HEATING' ? 'typ-heat' : 'typ-cool',
    });
  };
  (h.cooling || []).forEach((c) => push(c, 'COOLING'));
  (h.heating || []).forEach((c) => push(c, 'HEATING'));
  rows.sort((a, b) => b.epoch - a.epoch);

  if (!rows.length) {
    body.innerHTML = '<tr class="empty"><td colspan="4">нет данных</td></tr>';
    $('cycTableNote').hidden = true;
    return;
  }
  body.innerHTML = rows.map((r) => `<tr>
      <td>${r.date}</td><td>${r.start}</td>
      <td class="${r.cls}">${r.type}</td><td>${r.dur}</td>
    </tr>`).join('');

  const noTime = rows.filter((r) => !r.epoch).length;
  const note = $('cycTableNote');
  if (noTime > 0) {
    note.hidden = false;
    note.textContent =
      `${noTime} из ${rows.length} циклов без даты: устройство работало без ` +
      `часов (ни RTC, ни сети). Длительность сохранена полностью — на неё ` +
      `опирается резервный режим.`;
  } else {
    note.hidden = true;
  }
}

function setInput(name, value) {
  const r = $(name), n = $(`${name}Num`);
  if (r && document.activeElement !== r) r.value = value;
  if (n && document.activeElement !== n) n.value = Number(value).toFixed(2);
}

let saveTimer = null;
function scheduleSave(field) {

  state.localDirty.add(field);
  state.settingsDirtyLocal = true;
  $('saveState').textContent = 'Изменение ожидает сохранения…';
  clearTimeout(saveTimer);
  saveTimer = setTimeout(doSave, 500);
}

async function doSave() {

  const body = {};
  if (state.localDirty.has('setpoint'))   body.setpoint = parseFloat($('setpoint').value);
  if (state.localDirty.has('hysteresis')) body.hysteresis = parseFloat($('hysteresis').value);
  if (state.localDirty.has('k'))          body.k = parseFloat($('k').value);
  if (state.localDirty.has('autoMode'))   body.autoMode = $('autoMode').checked;

  if (!Object.keys(body).length) {
    state.settingsDirtyLocal = false;
    return;
  }

  try {
    const res = await putJSON('/api/settings', body);
    state.settingsDirtyLocal = false;

    state.localDirty.clear();
    const cur = `${res.settings.setpoint} / ${res.settings.hysteresis} / ${res.settings.k}`;

    $('saveState').textContent =
      `Применено (${cur}). Устройство запишет значения во Flash через 5 с без изменений…`;
    setTimeout(async () => {
      try {
        const st = await getJSON('/api/status');
        $('saveState').textContent = st.system.settingsDirty
          ? `Не записано во Flash (устройство сообщает об отказе; ${cur}). Смотрите журнал.`
          : `Сохранено во Flash (${cur}).`;
      } catch (e) {
        $('saveState').textContent = `Применено (${cur}). Состояние записи проверить не удалось.`;
      }
    }, 6500);
  } catch (e) {
    $('saveState').textContent = 'Ошибка сохранения: ' + e.message;
  }
}

function bindSettings() {
  for (const name of ['setpoint', 'hysteresis', 'k']) {
    const r = $(name), n = $(`${name}Num`);
    const onChange = (v) => {
      const clamped = Math.min(parseFloat(r.max), Math.max(parseFloat(r.min), v));
      if (!isNaN(clamped)) { r.value = clamped; n.value = clamped.toFixed(2); scheduleSave(); }
    };
    r.addEventListener('input', () => { n.value = parseFloat(r.value).toFixed(2); scheduleSave(name); });
    n.addEventListener('input', () => {
      const v = parseFloat(n.value);
      if (!isNaN(v)) { r.value = v; scheduleSave(name); }
    });
    r.addEventListener('change', () => onChange(parseFloat(r.value)));
    n.addEventListener('change', () => onChange(parseFloat(n.value)));
  }
  $('autoMode').addEventListener('change', () => scheduleSave('autoMode'));

  $('btnReload').addEventListener('click', async () => {
    await refreshAll();
    toast('Данные обновлены', 'ok');
  });

  $('btnReboot').addEventListener('click', async () => {
    if (!confirm('Перезагрузить ESP?')) return;
    try { await post('/api/reboot'); toast('Перезагрузка…', 'warn'); } catch (e) { toast('Ошибка: ' + e.message, 'error'); }
  });

  $('btnFactory').addEventListener('click', async () => {
    if (!confirm('Сбросить ВСЕ настройки, адреса датчиков и историю циклов?')) return;
    if (!confirm('Точно? Действие необратимо.')) return;
    try { await post('/api/factory-reset'); toast('Сброс выполнен, ожидается перезагрузка…', 'warn'); }
    catch (e) { toast('Ошибка: ' + e.message, 'error'); }
  });

  $('btnExport').addEventListener('click', () => {
    const a = document.createElement('a');
    a.href = '/api/export';
    a.download = 'thermostat-export.json';
    document.body.appendChild(a);
    a.click();
    document.body.removeChild(a);
    $('exportHint').innerHTML =
      '<b class="ok">Файл отправлен на загрузку.</b> ' +
      'В нём есть счётчики записей и стираний Flash — по ним видно, ' +
      'как работает wear leveling.';
    toast('Выгрузка началась');
  });

  $('range24').addEventListener('click', () => setRange('24h'));
  $('range6d').addEventListener('click', () => setRange('6d'));

  // [v3] Расписание. Правка полей идёт в state.sched.points и НИКУДА не

  $('schedPoints').addEventListener('input', (ev) => {
    const row = ev.target.closest('.sched-pt');
    if (!row) return;
    const i = parseInt(row.dataset.i, 10);
    if (isNaN(i) || !state.sched.points[i]) return;
    if (ev.target.classList.contains('sp-min')) {

      state.sched.points[i].minute = parseMinStr(ev.target.value);
    } else if (ev.target.classList.contains('sp-val')) {
      state.sched.points[i].setpoint = Math.round(parseFloat(ev.target.value) * 100);
    }
    markScheduleDirty();
  });

  $('schedPoints').addEventListener('click', async (ev) => {
    const btn = ev.target.closest('[data-del]');
    if (!btn) return;
    const i = parseInt(btn.dataset.del, 10);
    if (isNaN(i) || !state.sched.points[i]) return;
    const p = state.sched.points[i];
    const last = state.sched.points.length <= 1;
    const ok = await askConfirm({
      title: 'Удалить точку расписания?',
      text: `${minStr(p.minute)} — уставка ${(p.setpoint / 100).toFixed(2)} °C. `
          + (last
              ? 'Это последняя точка: расписание станет пустым, и до нового '
                + 'сохранения действует ручная уставка.'
              : 'Изменение попадёт на устройство только после нажатия '
                + '«Сохранить расписание».'),
      okText: 'Удалить',
    });
    if (!ok) return;
    state.sched.points.splice(i, 1);
    markScheduleDirty();
    renderScheduleEditor();
  });
  $('btnSchedAdd').addEventListener('click', () => {
    if (state.sched.points.length >= 8) {
      toast('Больше восьми точек устройство не хранит', 'warn');
      return;
    }
    state.sched.points.push({ minute: 8 * 60, setpoint: 2100 });
    markScheduleDirty();
    renderScheduleEditor();
  });
  $('btnSchedSave').addEventListener('click', saveSchedule);
  $('schedEnabled').addEventListener('change', markScheduleDirty);

  $('btnOtaUnlock').addEventListener('click', async () => {
    try {
      await post('/api/update/confirm');
      toast('Блокировка снята, отопление под управлением', 'ok');
    } catch (e) { toast('Ошибка: ' + e.message, 'error'); }
  });
}

async function loadSettings() {
  try {
    const s = await getJSON('/api/settings');
    state.settingsDirtyLocal = false;

    state.localDirty.clear();
    setInput('setpoint', s.setpoint);
    setInput('hysteresis', s.hysteresis);
    setInput('k', s.k);
    $('autoMode').checked = !!s.autoMode;
    if (s.limits) {
      $('setpointHint').textContent = `${s.limits.setpointMin} … ${s.limits.setpointMax} °C`;
      $('hysteresisHint').textContent = `${s.limits.hysteresisMin} … ${s.limits.hysteresisMax} °C`;
      $('kHint').textContent = `${s.limits.kMin.toFixed(2)} … ${s.limits.kMax.toFixed(2)}`;
    }
  } catch (e) {  }
}

let httpAlive = false;

function applyLink() {
  if (state.ws && state.ws.readyState === WebSocket.OPEN) setLink('ws');
  else if (httpAlive) setLink('poll');
  else setLink('offline');
}

function setLink(stateName) {
  const d = $('linkDot'), t = $('connText');
  if (stateName === 'ws') { d.className = 'dot on'; t.textContent = 'live'; }
  else if (stateName === 'poll') { d.className = 'dot hb'; t.textContent = 'polling'; }
  else { d.className = 'dot'; t.textContent = 'offline'; }
}

function connectWS() {
  // [A-M5] Сокет создаётся ТОЛЬКО если предыдущего нет или он мёртв.

  if (state.ws && (state.ws.readyState === WebSocket.OPEN ||
                   state.ws.readyState === WebSocket.CONNECTING)) return;

  if (state.ws) {
    state.ws.onmessage = null;
    state.ws.onclose = null;
    state.ws.onerror = null;
    try { state.ws.close(); } catch (e) {  }
    state.ws = null;
  }

  let ws;
  try {
    ws = new WebSocket(`ws://${location.hostname}:81/`);
  } catch (e) {
    applyLink();
    scheduleReconnect();
    return;
  }
  state.ws = ws;

  ws.onopen = () => {
    state.wsRetry = 1000;
    state.wsFails = 0;
    applyLink();
    stopPolling();
    refreshAll();
  };

  ws.onmessage = (ev) => {
    let d;
    try { d = JSON.parse(ev.data); } catch (e) { return; }

    if (d.snap) { httpAlive = true; refreshStatus(); return; }
    applyLive(d);
  };

  ws.onclose = () => {

    if (ws !== state.ws) return;
    applyLink();

    state.wsFails = (state.wsFails || 0) + 1;
    startPolling();
    scheduleReconnect();
  };
  ws.onerror = () => { try { ws.close(); } catch (e) {  } };
}

function scheduleReconnect() {
  // [A-M5] Один запланированный перезапуск на всю очередь: без флага

  if (state.wsPending) return;
  state.wsPending = true;
  const delay = state.wsRetry;
  state.wsRetry = Math.min(state.wsRetry * 2, 10000);
  clearTimeout(state.wsRetryTimer);
  state.wsRetryTimer = setTimeout(() => {
    state.wsPending = false;
    connectWS();
  }, delay);
}

function applyLive(d) {

  const last = state.last;
  const merged = {
    ...(last || {}),
    mode: d.m,
    temperature: d.t,
    temperatureValid: d.s0 || d.s1,
    filteredTemperature: d.tf,
    setpoint: d.sp,
    hysteresis: d.hy,
    k: d.k,
    relay: d.r,
    autoMode: d.am,
    currentCycleSeconds: d.cs,
    currentCycle: fmtDur(d.cs),

    lastHeating: fmtDur(d.lhv),
    lastHeatingSeconds: d.lhv,
    lastCooling: fmtDur(d.lcv),
    lastCoolingSeconds: d.lcv,
    recoverySamples: d.rs,
    recoveryInProgress: !!d.rc,
    backup: {
      ...((last && last.backup) || {}),
      phase: d.ph === 'H' ? 'HEATING' : 'COOLING',
      phaseDuration: fmtDur(d.pd),
      phaseElapsed: fmtDur(d.pe),
      phaseRemaining: fmtDur(d.pr),

      suspended: d.bs !== undefined ? !!d.bs : false,

      coldStart: d.bc !== undefined ? !!d.bc : false,
      lastTempValid: d.bv !== undefined ? !!d.bv : false,

      lastTempAgeMinutes: d.bl,
    },

    system: last ? { ...last.system, uptimeSeconds: d.bt } : undefined,

    ...(d.hf !== undefined ? { liveHeapBytes: d.hf } : {}),
    wifi: last ? last.wifi : undefined,
    sensors: last ? last.sensors : undefined,
    interruptedCycleSeconds: last ? last.interruptedCycleSeconds : 0,
  };

  if (merged.sensors) {
    merged.sensors.valid0  = !!d.s0;
    merged.sensors.valid1  = !!d.s1;
    merged.sensors.raw0    = d.s0t;
    merged.sensors.raw1    = d.s1t;
    merged.sensors.online0 = d.s0o !== undefined ? !!d.s0o : !!d.s0;
    merged.sensors.online1 = d.s1o !== undefined ? !!d.s1o : !!d.s1;
    if (d.s0f !== undefined) merged.sensors.failures0 = d.s0f;
    if (d.s1f !== undefined) merged.sensors.failures1 = d.s1f;

    if (d.sl0 !== undefined) merged.sensors.slot0 = d.sl0;
    if (d.sl1 !== undefined) merged.sensors.slot1 = d.sl1;
  }

  merged.sensor0 = !!d.s0;
  merged.sensor1 = !!d.s1;

  merged.s0o = d.s0o !== undefined ? !!d.s0o : !!d.s0;
  merged.s1o = d.s1o !== undefined ? !!d.s1o : !!d.s1;

  merged.relayForcedOff = !!d.fo;
  merged.otaLocked      = !!d.ol;

  merged.divergenceSeconds = d.dv !== undefined ? d.dv : 0;
  merged.outlierChannel    = d.do !== undefined ? d.do : -1;

  merged.lastReason = d.lr !== undefined ? d.lr : merged.lastReason;

  merged.stuckVerifying = d.sv !== undefined ? !!d.sv : !!merged.stuckVerifying;

  // [v3] Время и расписание — живым кадром.

  if (d.cv !== undefined) merged.clockLiveValid = !!d.cv;
  if (d.ce !== undefined) merged.clockLiveEpoch = d.ce;

  if (d.as !== undefined) {
    merged.activeSetpoint = d.as;
    merged.schedule = {
      ...((last && last.schedule) || {}),
      activeSetpoint: d.as,

      state: d.sc === 0 ? 'off'
             : (d.sc === 2 ? 'no-time'
             : (d.sc === 3 ? 'unverified-time' : 'active')),
    };
  }
  if (d.nc !== undefined) {
    merged.schedule = {
      ...((last && last.schedule) || {}),
      nextChange: d.nc,
    };
  }
  if (merged.schedule && merged.schedule.activeSetpoint === undefined) {
    merged.schedule.activeSetpoint = merged.activeSetpoint;
  }

  renderStatus(merged);
}

function startPolling() {
  if (state.pollTimer) return;
  state.pollTimer = setInterval(() => {
    getJSON('/api/status').then(renderStatus).catch(() => {});
  }, 5000);
}
function stopPolling() {
  if (state.pollTimer) { clearInterval(state.pollTimer); state.pollTimer = null; }
}

async function refreshStatus() {
  try {
    const s = await getJSON('/api/status');
    httpAlive = true;
    state.last = s;
    renderStatus(s);
    drawChart();
    applyLink();
  } catch (e) {
    httpAlive = false;
    applyLink();
  }
}

async function refreshAll() {
  try {
    // [P1-audit] Последовательно, а не через Promise.all. ESP8266-сервер всё

    const s = await getJSON('/api/status');
    httpAlive = true;
    renderStatus(s);
    const g = await getJSON('/api/graph');
    state.graphInterval = g.intervalSec || 300;
    // [BUG-040] dropWrapped() обязателен и здесь. refreshAll() зовётся при

    state.graph = dropWrapped(g.points || []);
    state.graphError = null;
    renderStatus(s);
    loadHistory();
    applyLink();
  } catch (e) {
    // [BUG-034] Признак «устройство отвечает» обновляется здесь же, и

    httpAlive = false;

    state.graphError = (e && e.message) ? e.message : String(e);
    console.warn('Снимок: не удалось получить /api/status + /api/graph —', state.graphError);
    updateGraphHint();
    applyLink();
  }
}

let wifiPollTimer = null;

function stopWifiPoll() {
  if (wifiPollTimer) { clearInterval(wifiPollTimer); wifiPollTimer = null; }
}

function startWifiPoll() {
  stopWifiPoll();
  let waited = 0;
  const box = $('wifiSaveState');
  wifiPollTimer = setInterval(async () => {
    waited += 2000;
    try {
      const w = await getJSON('/api/wifi');
      if (w.connected) {
        stopWifiPoll();
        box.innerHTML = '<b class="ok">Подключено.</b> IP: ' + w.ip +
          '. Откройте <b>http://' + w.mdns + '.local</b> или <b>http://' + w.ip + '</b>.' +
          (w.apActive ? ' Точка доступа ' + w.apSsid + ' остаётся доступна.' : '');
        toast('Устройство подключилось к сети', 'ok');

        loadWifiForm();
        return;
      }
      box.textContent = `Подключение к «${w.ssid}»… ${Math.round(waited / 1000)} с ` +
                        `(${(w.state || '').toLowerCase()})`;
      if (w.fails > 0 && w.wlStatus && w.wlStatus !== 'IDLE' && w.wlStatus !== 'скан завершён') {
        box.textContent += ` — последняя ошибка: ${w.wlStatus} (попыток: ${w.fails})`;
      }
    } catch (e) {

      if (waited > 20000) {
        stopWifiPoll();
        box.innerHTML = 'Устройство перестало отвечать по адресу точки доступа. ' +
          'Скорее всего, оно уже подключилось к роутеру: ' +
          'подключитесь к домашней сети и откройте <b>http://thermostat.local</b> ' +
          'или найдите IP в списке клиентов роутера. ' +
          'Если не помогло — вернитесь к точке доступа <b>Thermostat-…</b> и повторите.';
      }
    }
  }, 2000);
}

async function scanWifi() {
  const box = $('scanState');
  box.textContent = 'Сканирование…';
  let lastErr = '';

  for (let attempt = 0; attempt < 20; attempt++) {
    try {
      const r = await getJSON('/api/wifi/scan');
      if (!r.scanning) {
        fillNetworks(r.networks || []);

        box.textContent = r.error === 'scan failed'
          ? 'Скан не удался (чип не ответил) — укажите имя сети вручную'
          : (r.error
              ? 'Сеть не найдена: ' + r.error + ' (укажите имя вручную)'
              : 'Найдено: ' + (r.networks || []).length);
        return;
      }
      lastErr = '';
      box.textContent = 'Сканирование…';
    } catch (e) {
      lastErr = e.message;
      box.textContent = 'Сканирование… (ожидание, сеть временно недоступна)';
    }
    await new Promise((res) => setTimeout(res, 1500));
  }
  box.textContent = 'Сканирование не завершилось' + (lastErr ? ': ' + lastErr : '')
                + ' — укажите имя сети вручную';
}

function fillNetworks(list) {
  const box = $('ssidList');

  const best = new Map();
  for (const n of list) {
    const prev = best.get(n.ssid);
    if (!prev || n.rssi > prev.rssi) best.set(n.ssid, n);
  }
  const items = [...best.values()].sort((a, b) => b.rssi - a.rssi);

  box.innerHTML = items.map((n) => {

    const lock = n.secure ? '\u{1F512}' : '';
    const bars = n.rssi > -60 ? '\u2582\u2584\u2586'
                : (n.rssi > -75 ? '\u2582\u2584'
                                : '\u2582');
    return `<option value="${n.ssid}">${lock} ${bars} ${n.rssi} dBm, канал ${n.channel}</option>`;
  }).join('');

  state.netChannels = {};
  for (const n of items) state.netChannels[n.ssid] = n.channel;

  $('scanState').textContent = items.length
    ? `Найдено сетей: ${items.length}. Имя можно ввести и вручную.`
    : 'Сети не найдены (точка доступа может мешать скану). Введите имя сети вручную.';
}

async function saveWifi() {
  const ssid = $('ssid').value.trim();
  const pass = $('wifiPass').value;
  const host = $('wifiHost').value.trim() || 'thermostat';
  const st = $('wifiSaveState');
  if (!ssid) {
    st.textContent = 'Укажите имя сети (SSID). Если сеть открытая, нажмите «Сохранить» с пустым паролем.';
    return;
  }

  const body = { ssid, hostname: host };
  if (state.netChannels && state.netChannels[ssid]) {
    body.staChannel = state.netChannels[ssid];
  }

  if (pass) {
    body.password = pass;
  } else if ($('wifiOpen').checked) {
    body.password = '';
  }
  st.textContent = 'Сохранение…';
  try {
    await putJSON('/api/settings', body);

    st.innerHTML = '<b>Сохранено.</b> Подключение к сети… ' +
                   'Состояние — в строке статуса выше.';
    toast('Настройки сети сохранены, подключаемся…', 'ok');
    startWifiPoll();
  } catch (e) {
    st.textContent = 'Ошибка сохранения: ' + e.message;
  }
}

async function loadWifiForm() {
  try {
    const w = await getJSON('/api/wifi');
    if (w.ssid) $('ssid').value = w.ssid;
    $('wifiHost').value = w.mdns || 'thermostat';
    // [P1-audit] При TH_MDNS_USE=0 (config.h прошивки) поле mDNS скрывается:
    // /api/wifi отдаёт пустой mdnsUrl, и править имя, которое никуда не
    // публикуется, значило бы вводить в заблуждение.
    $('wifiHostRow').hidden = !w.mdnsUrl;

    $('passHint').textContent = w.hasPassword
      ? 'Пароль сохранён. Оставьте поле пустым, чтобы не менять его.'
      : 'Пароль не задан. Введите его или отметьте «сеть без пароля».';
  } catch (e) {  }
}

async function changeWifi() {
  const st = $('changeWifiState');
  st.hidden = false;
  st.textContent = 'Поднимаем точку доступа…';
  try {
    const r = await post('/api/ap/enable');
    if (!r.apActive) {
      st.textContent = 'Не удалось поднять точку доступа. Смотрите журнал в Serial.';
      return;
    }
    st.innerHTML =
      'Подключитесь к сети <b>' + r.apSsid + '</b> и откройте <b>' + r.apIp + '</b> ' +
      '(пароль: <b>' + r.apPassword + '</b>). Карточка «Сеть Wi-Fi» появится там сама.';
    toast('Точка доступа поднята: ' + r.apSsid, 'ok');
  } catch (e) {
    st.textContent = 'Ошибка: ' + e.message;
  }
}

function togglePassVisibility() {
  const inp = $('wifiPass');
  const btn = $('btnShowPass');
  const show = inp.type === 'password';
  inp.type = show ? 'text' : 'password';
  btn.textContent = show ? 'Скрыть' : 'Показать';
  btn.setAttribute('aria-pressed', show ? 'true' : 'false');
  inp.focus();
  try {
    const n = inp.value.length;
    inp.setSelectionRange(n, n);
  } catch (e) {  }
}

function init() {
  bindSettings();
  loadSettings();
  // [v3] Расписание грузится один раз при старте и дальше обновляется тем же

  loadSchedule();
  refreshAll();

  $('btnScan').addEventListener('click', scanWifi);
  $('btnWifiSave').addEventListener('click', saveWifi);
  $('btnShowPass').addEventListener('click', togglePassVisibility);
  $('btnChangeWifi').addEventListener('click', changeWifi);

  // [BUG-003] Страница обновления ведёт на GET /update, который теперь тоже

  $('btnUpdate').addEventListener('click', async (ev) => {
    ev.preventDefault();
    if (!getToken()) {
      const v = await askToken();
      if (v === null) return;
      if (!v) return;
      setToken(v);
    }
    try {
      const r = await fetch('/update', { headers: authHeaders(), cache: 'no-store' });
      if (!r.ok) throw new Error(`HTTP ${r.status}`);
      openHtmlModal('', await r.text());
    } catch (e) {
      toast('Ошибка: ' + e.message, 'error');
    }
  });

  // [P1-audit] loadWifiForm() отложен: пять почти одновременных fetch при

  setTimeout(loadWifiForm, 1500);
  connectWS();

  // [A-M5/3.2] Дополнительно гарантируем переподключение: сокет может

  setTimeout(() => {
    if (!state.ws || state.ws.readyState !== WebSocket.OPEN) {
      startPolling();
      applyLink();
      scheduleReconnect();
    }
  }, 6000);

  let rt = null;
  window.addEventListener('resize', () => {
    clearTimeout(rt); rt = setTimeout(drawChart, 120);
  });
  if (window.matchMedia) {
    window.matchMedia('(prefers-color-scheme: dark)').addEventListener?.('change', () => drawChart());
  }

  setInterval(() => {
    loadHistory();
    loadGraph();
    loadSchedule();
    refreshStatus();
    // [A-M5/3.2] Страховка переподключения раз в такт. Сокет, застрявший в

    if (state.ws && state.ws.readyState === WebSocket.OPEN) stopPolling();
    else scheduleReconnect();
  }, 30000);

  document.addEventListener('visibilitychange', () => {
    if (document.visibilityState === 'visible') { connectWS(); refreshAll(); }
  });
}

document.addEventListener('DOMContentLoaded', init);

