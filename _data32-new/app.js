'use strict';

// ===========================================================================
//  Thermostat UI 3.x — ядро (для ESP32 / ESP32-C3, каталог data32/).
//  Оформление: «Thermal Obsidian» (живой свет, стекло, drag-циферблат).
//
//  КОНТРАКТ С ПРОШИВКОЙ (менять запрещено, он общий с UI 2.x на ESP8266):
//    GET  /api/status            — полный снимок (раз в 30 с и по snap-кадру)
//    GET  /api/settings          — настройки + limits
//    PUT  /api/settings          — {setpoint, hysteresis, k, autoMode,
//                                   utcOffsetMin, ssid, password, hostname,
//                                   staChannel} (все ключи опциональны)
//    POST /api/update/confirm    — снятие OTA-блокировки реле
//    GET  /update                — OTA-форма (HTML генерирует прошивка)
//    POST /api/update[?fs=1]     — загрузка прошивки / образа FS
//    WS   ws://<host>:81/        — сервер только шлёт: {"snap":1,"refetch":1}
//                                  после рукопожатия, далее живой кадр 1/с.
// ===========================================================================

const UI_VERSION = '3.8.3';

const $ = (id) => document.getElementById(id);
const esc = (s) => String(s == null ? '' : s)
  .replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;')
  .replace(/"/g, '&quot;').replace(/'/g, '&#39;');

function setText(el, txt) {
  if (el && el.textContent !== txt) el.textContent = txt;
}

// ------------------------------------------------------------- форматчики
function fmtDur(sec) {
  sec = Math.max(0, Math.floor(sec || 0));
  const h = Math.floor(sec / 3600);
  const m = Math.floor((sec % 3600) / 60);
  const s = sec % 60;
  return `${String(h).padStart(2, '0')}:${String(m).padStart(2, '0')}:${String(s).padStart(2, '0')}`;
}
function fmtMin(sec) {
  if (!sec) return '—';
  if (sec < 60) return `${sec} с`;
  return `${Math.round(sec / 60)} мин`;
}
function fmtUptime(sec) {
  const d = Math.floor(sec / 86400);
  const h = Math.floor((sec % 86400) / 3600);
  const m = Math.floor((sec % 3600) / 60);
  if (d) return `${d} д ${h} ч ${m} м`;
  if (h) return `${h} ч ${m} м`;
  return `${m} м ${Math.floor(sec % 60)} с`;
}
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
function dateTimeStr(epoch) { return !epoch ? '—' : `${dateStr(epoch)} ${timeStr(epoch)}`; }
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

// --------------------------------------------------------------- тосты
const TOAST_TTL = { error: 0, warn: 8000, ok: 3500, info: 3500 };
const MAX_VISIBLE = 3;
// [BUG-062] Задержка показа error-тоста входа в SAFE MODE.
const MODE_ERR_DELAY_MS = 15000;

function toastEl() {
  let box = $('toasts');
  if (!box) {
    box = document.createElement('div');
    box.id = 'toasts'; box.className = 'toasts';
    box.setAttribute('role', 'status'); box.setAttribute('aria-live', 'polite');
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
    close.className = 'toast-x'; close.type = 'button';
    close.setAttribute('aria-label', 'Закрыть'); close.textContent = '×';
    close.addEventListener('click', () => node.remove());
    node.appendChild(close);
  }
  box.appendChild(node);
  evictToasts(box);
  if (kind !== 'error') node.dataset.timer = String(setTimeout(() => node.remove(), TOAST_TTL[kind]));
}
function evictToasts(box) {
  while (box.children.length > MAX_VISIBLE) {
    let victim = null;
    for (const c of box.children) {
      if (!c.dataset.sticky) { victim = c; break; }
    }
    if (!victim) return;
    victim.remove();
  }
}
function stickyToast(msg, level = 'warn') {
  const box = toastEl();
  for (const n of box.children) {
    if (n.dataset.msg === msg) return n;
  }
  const node = document.createElement('div');
  node.className = 'toast toast-' + level;
  node.dataset.msg = msg;
  node.dataset.sticky = '1';
  node.textContent = msg;
  const close = document.createElement('button');
  close.className = 'toast-x'; close.type = 'button';
  close.setAttribute('aria-label', 'Закрыть'); close.textContent = '×';
  close.addEventListener('click', () => node.remove());
  node.appendChild(close);
  box.appendChild(node);
  evictToasts(box);
  return node;
}
function dismissSticky(msg) {
  const box = document.getElementById('toasts');
  if (!box) return;
  for (const n of Array.from(box.children)) {
    if (n.dataset.msg === msg) n.remove();
  }
}

// ---------------------------------------------------------- авторизация
const TOKEN_KEY = 'th.auth.token';
function getToken() { try { return localStorage.getItem(TOKEN_KEY) || ''; } catch (e) { return ''; } }
function setToken(v) {
  try { v ? localStorage.setItem(TOKEN_KEY, v) : localStorage.removeItem(TOKEN_KEY); } catch (e) { }
}
function authHeaders(extra) {
  const h = Object.assign({}, extra || {});
  const t = getToken();
  if (t) h['X-Auth-Token'] = t;
  return h;
}
async function fetchAuth(url, options, prompted) {
  const opts = Object.assign({}, options || {});
  opts.headers = authHeaders(opts.headers);
  const r = await fetch(url, opts);
  if (r.status === 401 && !prompted) {
    const e = await authError(r, url);
    if (e === 'retry') return fetchAuth(url, options, true);
    if (e) throw e;
  }
  return r;
}

let tokenAskPending = null;
function askToken() {
  if (tokenAskPending) return tokenAskPending;
  tokenAskPending = new Promise((resolve) => {
    const back = document.createElement('div');
    back.className = 'modal-back';
    const box = document.createElement('div');
    box.className = 'modal';
    box.setAttribute('role', 'dialog');
    box.setAttribute('aria-label', 'Ключ доступа');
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
    err.setAttribute('role', 'alert');
    const row = document.createElement('div');
    row.className = 'row';
    const ok = document.createElement('button'); ok.className = 'btn primary'; ok.textContent = 'ОК';
    const cancel = document.createElement('button'); cancel.className = 'btn ghost'; cancel.textContent = 'Отмена';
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
    function finish(v) { back.remove(); tokenAskPending = null; resolve(v); }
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
          fields[1].sanitize(); fields[1].input.focus(); fields[1].input.select();
        }
      });
      el.addEventListener('keydown', (ev) => {
        if (ev.key === 'Enter') { ev.preventDefault(); accept(); return; }
        if (ev.key === 'Escape') { ev.preventDefault(); finish(null); return; }
        if (ev.key === 'Backspace' && !el.value && i === 1) { ev.preventDefault(); fields[0].input.focus(); }
        if (ev.key === 'ArrowLeft' && i === 1 && el.selectionStart === 0) { ev.preventDefault(); fields[0].input.focus(); }
        if (ev.key === 'ArrowRight' && i === 0 && el.selectionStart === el.value.length) { ev.preventDefault(); fields[1].input.focus(); }
      });
      el.addEventListener('input', () => {
        f.sanitize();
        if (el.value.length === 8 && i === 0) { fields[1].input.focus(); fields[1].input.select(); }
      });
    });
    const sep = document.createElement('span'); sep.className = 'token-sep'; sep.textContent = '—';
    const wrap = document.createElement('div'); wrap.className = 'token-fields';
    wrap.append(fields[0].input, sep, fields[1].input);
    box.append(h, p, wrap, err, row);
    back.appendChild(box);
    document.body.appendChild(back);
    try { fields[0].input.focus(); } catch (e) { }
  });
  return tokenAskPending;
}
function makeTokenField() {
  const input = document.createElement('input');
  input.type = 'text'; input.className = 'token'; input.maxLength = 8;
  input.placeholder = '••••••••';
  input.autocomplete = 'off'; input.spellcheck = false;
  input.setAttribute('autocapitalize', 'off');
  input.setAttribute('autocorrect', 'off');
  input.setAttribute('aria-label', 'Блок токена');
  const sanitize = () => {
    const v = input.value.toLowerCase().replace(/[^0-9a-f]/g, '').slice(0, 8);
    if (v !== input.value) input.value = v;
  };
  return { input, sanitize };
}
async function authError(r, url) {
  if (r.status !== 401) return null;
  const v = await askToken();
  if (v === null) {
    const err = new Error(`${url} — HTTP 401, токен не введён`);
    err.authCancelled = true;
    return err;
  }
  if (!v) return new Error(`${url} — HTTP 401, токен пуст`);
  setToken(v);
  return 'retry';
}

// -------------------------------------------------------------- запросы
async function getJSON(url, timeoutMs = 12000) {
  const ac = new AbortController();
  const timer = setTimeout(() => ac.abort(), timeoutMs);
  try {
    const r = await fetch(url, { cache: 'no-store', signal: ac.signal });
    if (!r.ok) throw new Error(`${url} — HTTP ${r.status}${await errorDetail(r)}`);
    return await r.json();
  } catch (e) {
    if (e && e.name === 'AbortError') throw new Error(`${url} — нет ответа ${timeoutMs / 1000} с`);
    throw e;
  } finally { clearTimeout(timer); }
}
async function errorDetail(r) {
  try {
    const b = await r.json();
    return b && typeof b.error === 'string' && b.error ? `, ${b.error}` : '';
  } catch (e) { return ''; }
}
async function putJSON(url, body, prompted) {
  const r = await fetch(url, {
    method: 'PUT', headers: authHeaders({ 'Content-Type': 'application/json' }),
    body: JSON.stringify(body), cache: 'no-store',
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
  const r = await fetch(url, { method: 'POST', headers: authHeaders(), cache: 'no-store' });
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

// ------------------------------------------------------ диалог-подтверждение
let confirmPending = null;
function askConfirm(opts) {
  if (confirmPending) return confirmPending;
  const o = opts || {};
  confirmPending = new Promise((resolve) => {
    const back = document.createElement('div');
    back.className = 'modal-back';
    const box = document.createElement('div');
    box.className = 'modal';
    box.setAttribute('role', 'dialog');
    box.setAttribute('aria-label', o.title || 'Подтвердите действие');
    const h = document.createElement('h3');
    h.textContent = o.title || 'Подтвердите действие';
    const p = document.createElement('p');
    p.className = 'modal-hint';
    p.textContent = o.text || '';
    const row = document.createElement('div');
    row.className = 'row';
    const ok = document.createElement('button');
    ok.className = 'btn primary'; ok.textContent = o.okText || 'Удалить';
    const cancel = document.createElement('button');
    cancel.className = 'btn ghost'; cancel.textContent = 'Отмена';
    row.append(ok, cancel);
    box.append(h, p, row);
    back.appendChild(box);
    document.body.appendChild(back);
    function finish(v) { back.remove(); confirmPending = null; resolve(!!v); }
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

// -------------------------------------------------- OTA-модал (общий)
function endOtaSession() {
  state.otaBusy = false;
  if (!state.ws || state.ws.readyState !== WebSocket.OPEN) scheduleReconnect();
}

function openHtmlModal(title, html) {
  const back = document.createElement('div');
  back.className = 'modal-back';
  const box = document.createElement('div');
  box.className = 'modal';
  box.setAttribute('role', 'dialog');
  const body = document.createElement('div');
  body.innerHTML = html;
  body.querySelectorAll('script').forEach((s) => {
    const n = document.createElement('script');
    if (s.src) n.src = s.src;
    else n.textContent = s.textContent;
    s.replaceWith(n);
  });
  let uploading = false;
  state.otaBusy = true;
  stopPolling();
  const closeBtn = document.createElement('button');
  closeBtn.className = 'btn modal-close'; closeBtn.textContent = 'Закрыть';
  const closeModal = async () => {
    if (uploading) return;
    back.remove();
    endOtaSession();
    try {
      await fetch('/api/update/confirm', { method: 'POST', headers: authHeaders(), cache: 'no-store' });
    } catch (e) { }
  };
  closeBtn.addEventListener('click', closeModal);
  window.addEventListener('pagehide', () => {
    if (uploading) return;
    const done = (r) => { if (r && r.status === 401) console.warn('OTA: снятие блокировки отвергнуто (401)'); };
    let p;
    try {
      p = fetch('/api/update/confirm', {
        method: 'POST', headers: authHeaders(), cache: 'no-store', keepalive: true,
      }).then(done).catch(() => {});
    } catch (e) { p = null; }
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
        status.textContent = 'Выберите файл прошивки (.bin)'; return;
      }
      const isFs = /\.littlefs\.bin$/i.test(input.files[0].name)
                || /(^|\/)littlefs\.bin$/i.test(input.files[0].name);
      if (form.dataset.platform && isFs && input.files[0].size !== Number(form.dataset.fssize)) {
        status.textContent = 'Это образ другой платы (ожидался размер '
          + form.dataset.fssize + ' Б, файл ' + input.files[0].size
          + ' Б). littlefs.bin должен быть собран для ЭТОЙ платы: '
          + form.dataset.platform + '.';
        return;
      }
      const target = isFs ? '/api/update?fs=1' : '/api/update';
      const rawUpload = form.dataset.upload === 'raw';
      const uploadHeaders = authHeaders();
      let uploadBody;
      if (rawUpload) {
        uploadHeaders['Content-Type'] = 'application/octet-stream';
        uploadHeaders['X-File-Name'] = input.files[0].name.replace(/[^\x20-\x7E]/g, '_');
        uploadBody = input.files[0];
      } else {
        const fd = new FormData();
        fd.append('firmware', input.files[0]);
        uploadBody = fd;
      }
      uploading = true;
      stopPolling();
      if (btn) btn.disabled = true;
      closeBtn.disabled = true;
      status.textContent = isFs
        ? 'Отправка образа файловой системы… не закрывайте страницу'
        : 'Отправка… не закрывайте страницу';
      let tries = 0;
      try {
        for (;;) {
          let r, txt;
          try {
            r = await fetchAuth(target, { method: 'POST', headers: uploadHeaders, body: uploadBody });
            txt = await r.text();
          } catch (e) {
            if (tries < 3) {
              tries++;
              status.textContent = 'Обрыв связи (устройство восстановится само), повтор '
                + tries + '/3…';
              await new Promise(res => setTimeout(res, 2500 * tries));
              continue;
            }
            status.textContent = 'Ошибка сети: ' + e.message;
            break;
          }
          if (r.status === 503 && tries < 3) {
            tries++;
            status.textContent = 'Устройство занято (оно само восстановится за несколько секунд), повтор '
              + tries + '/3…';
            await new Promise(res => setTimeout(res, 2500 * tries));
            continue;
          }
          const okMsg = isFs
            ? (txt.indexOf('Файловая система обновлена') >= 0)
            : (txt.indexOf('Прошивка установлена') >= 0);
          status.innerHTML = okMsg
            ? (isFs ? 'Файловая система принята, устройство перезагружается.'
                    : 'Прошивка принята, устройство перезагружается.')
            : 'Ошибка: ' + (txt.replace(/<[^>]*>/g, ' ') || ('HTTP ' + r.status));
          if (okMsg) endOtaSession();
          break;
        }
      } finally {
        uploading = false;
        closeBtn.disabled = false; if (btn) btn.disabled = false;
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

// ------------------------------------------------------------- тема
const THEME_KEY = 'th.theme';
const THEME_COLORS = { dark: '#080707', light: '#f3efe9' };
const THEME_ORDER = ['system', 'light', 'dark'];
const THEME_LABEL = { system: 'Системная', light: 'Светлая', dark: 'Тёмная' };

function currentTheme() {
  try { return localStorage.getItem(THEME_KEY) || 'system'; } catch (e) { return 'system'; }
}
function effectiveTheme() {
  const t = currentTheme();
  if (t === 'light' || t === 'dark') return t;
  return (window.matchMedia && window.matchMedia('(prefers-color-scheme: dark)').matches) ? 'dark' : 'light';
}
function applyTheme() {
  const t = currentTheme();
  const el = document.documentElement;
  if (t === 'system') el.removeAttribute('data-theme');
  else el.setAttribute('data-theme', t);
  const meta = $('themeColor');
  if (meta) meta.setAttribute('content', THEME_COLORS[effectiveTheme()]);
  const btn = $('themeBtn');
  if (btn) {
    const eff = effectiveTheme();
    btn.innerHTML = `<svg aria-hidden="true"><use href="#ic-${eff === 'dark' ? 'sun' : 'moon'}"></use></svg>`;
    btn.dataset.theme = t;
    btn.setAttribute('aria-label', `Тема: ${THEME_LABEL[t]}. Нажмите, чтобы сменить`);
    btn.title = `Тема: ${THEME_LABEL[t]}`;
  }
  if (currentPage && typeof currentPage.themeChanged === 'function') {
    try { currentPage.themeChanged(); } catch (e) { }
  }
}
function cycleTheme() {
  const cur = currentTheme();
  const next = THEME_ORDER[(THEME_ORDER.indexOf(cur) + 1) % THEME_ORDER.length];
  try { next === 'system' ? localStorage.removeItem(THEME_KEY) : localStorage.setItem(THEME_KEY, next); } catch (e) { }
  applyTheme();
  toast(`Тема: ${THEME_LABEL[next]}`, 'info');
}

// ------------------------------------------------------------- состояние
const state = {
  last: null,
  lastMode: undefined,
  lastReason: undefined,
  clock: { epoch: 0, valid: false, offsetMin: 0, source: 'none' },
  ws: null, wsRetry: 1000, wsPending: false, wsRetryTimer: null, wsFails: 0,
  wsLastMsg: 0,
  pollTimer: null,
  httpAlive: false,
  warnedOtaLock: false, warnedLatched: false, warnedForcedOff: false,
  warnedStuck: false, sensorsOk: undefined, lastRebinds: undefined,
  modeAlertTimer: null, modeAlertMsg: null,
  cyc: { heating: 0, cooling: 0, weights: '—' },
  limits: null,
};

const CLOCK_SOURCE_NAME = { rtc: 'RTC DS3231', sntp: 'NTP (сеть)', none: 'нет' };
const SCHED_STATE_TEXT = {
  off: 'Расписание выключено — действует ручная уставка.',
  active: 'Расписание действует: уставка меняется по точкам.',
  'no-time': 'Расписание включено, но ВРЕМЕНИ НЕТ: действует ручная уставка. '
    + 'Расписание заработает само, как только появятся часы (RTC или сеть).',
  'unverified-time': 'Время НЕ ПОДТВЕРЖДЕНО: RTC работал без батарейки, дата '
    + 'правдоподобна, но часы стояли. Действует ручная уставка. '
    + 'Поставьте батарейку в DS3231 или дождитесь синхронизации по сети.',
};
const SCHED_STATE_SHORT = { off: 'выключено', active: 'включено', 'no-time': 'нет времени', 'unverified-time': 'время не подтверждено' };

function activeSetpointOf(s) {
  if (!s) return null;
  if (typeof s.activeSetpoint === 'number') return s.activeSetpoint;
  const sc = s.schedule;
  if (sc && typeof sc.activeSetpoint === 'number') return sc.activeSetpoint;
  return null;
}
function scheduleOverrides(s) {
  return !!(s && s.schedule && s.schedule.state === 'active');
}
function bleActiveOf(s) {
  if (!s) return false;
  if (s.sourceActiveBle !== undefined) return !!s.sourceActiveBle;
  return !!(s.source && s.source.active === 'ble');
}
function nextPointMinute(epoch) {
  if (!epoch) return 0;
  return Math.floor(((epoch + state.clock.offsetMin * 60) % 86400) / 60);
}

// ===========================================================================
//  Роутер и навигация
// ===========================================================================
const ROUTES = {
  home:     { title: 'Главная',    icon: 'home',     core: true },
  climate:  { title: 'Климат',     icon: 'climate',  module: 'climate' },
  schedule: { title: 'Расписание', icon: 'schedule', module: 'schedule' },
  graph:    { title: 'График',     icon: 'graph',    module: 'graph' },
  history:  { title: 'История',    icon: 'history',  module: 'history',  more: true },
  sensors:  { title: 'Датчики',    icon: 'sensors',  module: 'sensors',  more: true },
  system:   { title: 'Система',    icon: 'system',   module: 'system',   more: true },
};
const BOTTOM_ROUTES = ['home', 'climate', 'schedule', 'graph'];

function icon(id) { return `<svg aria-hidden="true"><use href="#ic-${id}"></use></svg>`; }

function nativeHost() {
  try {
    const b = window.ThermostatApp;
    return !!b && typeof b.openAppSettings === 'function';
  } catch (e) { return false; }
}
function appSettingsItem() {
  if (!nativeHost()) return '';
  return `<a href="#" role="button" data-app-settings="1">${icon('app')}<span>Настройки приложения</span></a>`;
}

function buildNav() {
  const top = $('navTop');
  const bottom = $('navBottom');
  const sidebar = $('navSidebar');
  const more = $('moreItems');
  if (top) {
    top.innerHTML = Object.entries(ROUTES)
      .map(([k, r]) => `<a href="#/${k}" data-route="${k}">${icon(r.icon)}<span>${r.title}</span></a>`)
      .join('');
  }
  if (sidebar) {
    const groups = [
      { label: 'Управление', keys: ['home', 'climate', 'schedule'] },
      { label: 'Мониторинг', keys: ['graph', 'history', 'sensors'] },
      { label: 'Устройство', keys: ['system'] },
    ];
    let h = '';
    for (const g of groups) {
      h += `<div class="nav-group-title">${g.label}</div>`;
      for (const k of g.keys) {
        const r = ROUTES[k];
        h += `<a href="#/${k}" data-route="${k}">${icon(r.icon)}<span>${r.title}</span></a>`;
      }
    }
    if (nativeHost()) {
      h += `<div class="nav-group-title">Приложение</div>` + appSettingsItem();
    }
    sidebar.innerHTML = h;
    sidebar.addEventListener('click', (ev) => {
      if (!ev.target.closest('[data-app-settings]')) return;
      ev.preventDefault();
      try { window.ThermostatApp.openAppSettings(); } catch (e) { }
    });
  }
  if (bottom) {
    bottom.innerHTML = BOTTOM_ROUTES
      .map((k) => `<a href="#/${k}" data-route="${k}">${icon(ROUTES[k].icon)}<span>${ROUTES[k].title}</span></a>`)
      .join('')
      + `<button type="button" id="btnMore" data-more="1">${icon('more')}<span>Ещё</span></button>`;
  }
  if (more) {
    more.innerHTML = Object.entries(ROUTES).filter(([, r]) => r.more)
      .map(([k, r]) => `<a href="#/${k}" data-route="${k}">${icon(r.icon)}<span>${r.title}</span></a>`)
      .join('') + appSettingsItem();
  }
  const btnMore = $('btnMore');
  if (btnMore) btnMore.addEventListener('click', () => openMore(true));
  const back = $('moreBack');
  if (back) back.addEventListener('click', (ev) => { if (ev.target === back) openMore(false); });
  if (more) more.addEventListener('click', (ev) => { if (ev.target.closest('a')) openMore(false); });
  if (more) more.addEventListener('click', (ev) => {
    if (!ev.target.closest('[data-app-settings]')) return;
    ev.preventDefault();
    try { window.ThermostatApp.openAppSettings(); } catch (e) { }
  });
}
function openMore(on) { const b = $('moreBack'); if (b) b.hidden = !on; }

function highlightNav(route) {
  document.querySelectorAll('[data-route]').forEach((a) => {
    a.classList.toggle('on', a.dataset.route === route);
  });
  const btnMore = $('btnMore');
  if (btnMore) btnMore.classList.toggle('on', !!(ROUTES[route] && ROUTES[route].more));
}

function currentRoute() {
  const h = (location.hash || '').replace(/^#\/?/, '').trim();
  return ROUTES[h] ? h : 'home';
}

const modulesLoaded = {};
const modulePromises = {};
function loadModule(name) {
  if (modulesLoaded[name]) return Promise.resolve();
  if (modulePromises[name]) return modulePromises[name];
  modulePromises[name] = new Promise((resolve, reject) => {
    const s = document.createElement('script');
    s.src = `/${name}.js?v=${UI_VERSION}`;
    s.async = true;
    s.onload = () => { modulesLoaded[name] = true; resolve(); };
    s.onerror = () => reject(new Error(
      `не удалось загрузить /${name}.js — вероятно, образ файловой системы устройства `
      + `старше этого UI. Обновите LittleFS (pio run -t uploadfs).`));
    document.head.appendChild(s);
  });
  return modulePromises[name];
}

const pages = {};
let currentPage = null;
let currentPageName = null;
let navToken = 0;

async function navigate(route, force) {
  const r = ROUTES[route] ? route : 'home';
  if (currentPageName === r && !force) { highlightNav(r); return; }
  const token = ++navToken;

  if (currentPage && currentPage.unmount) { try { currentPage.unmount(); } catch (e) { } }
  currentPage = null; currentPageName = null;

  const view = $('view');
  view.innerHTML = '';

  const def = ROUTES[r];
  let loadErr = null;
  try {
    if (!def.core && def.module && !pages[def.module]) await loadModule(def.module);
  } catch (e) {
    loadErr = e;
    toast(e.message, 'error');
  }
  if (token !== navToken) return;

  const page = def.core ? pages.home : pages[def.module];
  if (!page) {
    view.innerHTML = '<section class="card"><h2>Раздел недоступен</h2>'
      + `<p class="small">${loadErr ? esc(loadErr.message) : 'Модуль страницы не зарегистрировался.'}</p>`
      + '<p class="small">Прошивка и Web UI должны быть из одной сборки: '
      + 'после смены версии UI нужны <b>pio run -t upload</b> и <b>-t uploadfs</b>.</p>'
      + '<div class="row"><button class="btn" id="retryPage">Обновить страницу</button></div></section>';
    const rb = view.querySelector('#retryPage');
    if (rb) rb.addEventListener('click', () => location.reload());
    return;
  }
  currentPage = page; currentPageName = r;
  highlightNav(r);
  openMore(false);
  document.title = `${def.title} · Thermostat`;
  try { page.mount(view); } catch (e) { console.warn('mount', r, e); }
  if (page.live && state.last) { try { page.live(state.last); } catch (e) { } }
  applyLink();
  window.scrollTo(0, 0);
}

function onHashChange() { navigate(currentRoute()); }
function register(name, page) { pages[name] = page; }

// ===========================================================================
//  WebSocket + сторож молчания (BUG-063) + REST-поллинг
// ===========================================================================
const WS_SILENCE_LIMIT_MS = 10000;
function applyLink() {
  if (state.ws && state.ws.readyState === WebSocket.OPEN) setLink('ws');
  else if (state.httpAlive) setLink('poll');
  else setLink('offline');
}
function setLink(name) {
  const map = {
    ws: { dot: 'dot on', text: 'live' },
    poll: { dot: 'dot hb', text: 'polling' },
    offline: { dot: 'dot', text: 'offline' },
  };
  const m = map[name] || map.offline;
  const d = $('linkDot'), t = $('connText');
  if (d) d.className = m.dot;
  if (t) setText(t, m.text);
  const hd = document.querySelector('[data-role="hdot"]');
  const ht = document.querySelector('[data-role="hconn"]');
  if (hd) hd.className = m.dot;
  if (ht) setText(ht, m.text);
}
function connectWS() {
  if (state.ws && (state.ws.readyState === WebSocket.OPEN ||
                   state.ws.readyState === WebSocket.CONNECTING)) return;
  if (state.ws) {
    state.ws.onmessage = null; state.ws.onclose = null; state.ws.onerror = null;
    try { state.ws.close(); } catch (e) { }
    state.ws = null;
  }
  let ws;
  try { ws = new WebSocket(`ws://${location.hostname}:81/`); }
  catch (e) { applyLink(); scheduleReconnect(); return; }
  state.ws = ws;
  ws.onopen = () => {
    state.wsLastMsg = Date.now();
    state.wsRetry = 1000; state.wsFails = 0;
    applyLink(); stopPolling();
    refreshStatus();
  };
  ws.onmessage = (ev) => {
    state.wsLastMsg = Date.now();
    let d;
    try { d = JSON.parse(ev.data); } catch (e) { return; }
    if (d.snap) { state.httpAlive = true; refreshStatus(); return; }
    mergeLive(d);
  };
  ws.onclose = () => {
    if (ws !== state.ws) return;
    applyLink();
    state.wsFails = (state.wsFails || 0) + 1;
    if (state.otaBusy) return;
    startPolling();
    scheduleReconnect();
  };
  ws.onerror = () => { try { ws.close(); } catch (e) { } };
}
function scheduleReconnect() {
  if (state.wsPending) return;
  state.wsPending = true;
  const delay = state.wsRetry;
  state.wsRetry = Math.min(state.wsRetry * 2, 10000);
  clearTimeout(state.wsRetryTimer);
  state.wsRetryTimer = setTimeout(() => { state.wsPending = false; connectWS(); }, delay);
}

setInterval(() => {
  const ws = state.ws;
  if (!ws || ws.readyState !== WebSocket.OPEN) return;
  if (state.otaBusy) return;
  if (Date.now() - state.wsLastMsg <= WS_SILENCE_LIMIT_MS) return;
  state.ws = null;
  ws.onmessage = null; ws.onclose = null; ws.onerror = null;
  try { ws.close(); } catch (e) { }
  state.wsFails = (state.wsFails || 0) + 1;
  state.httpAlive = false;
  applyLink();
  startPolling();
  scheduleReconnect();
}, 2000);

function mergeLive(d) {
  const last = state.last;
  const merged = Object.assign({}, last || {}, {
    mode: d.m,
    temperature: d.t,
    temperatureValid: d.sa ? !!d.sl : (d.s0 || d.s1),
    filteredTemperature: d.tf,
    setpoint: d.sp,
    hysteresis: d.hy,
    k: d.k,
    relay: d.r,
    autoMode: d.am,
    currentCycleSeconds: d.cs,
    currentCycle: fmtDur(d.cs),
    lastHeating: fmtDur(d.lhv), lastHeatingSeconds: d.lhv,
    lastCooling: fmtDur(d.lcv), lastCoolingSeconds: d.lcv,
    recoverySamples: d.rs,
    recoveryInProgress: !!d.rc,
    backup: Object.assign({}, (last && last.backup) || {}, {
      phase: d.ph === 'H' ? 'HEATING' : 'COOLING',
      phaseDuration: fmtDur(d.pd), phaseElapsed: fmtDur(d.pe), phaseRemaining: fmtDur(d.pr),
      suspended: d.bs !== undefined ? !!d.bs : false,
      coldStart: d.bc !== undefined ? !!d.bc : false,
      lastTempValid: d.bv !== undefined ? !!d.bv : false,
      lastTempAgeMinutes: d.bl,
    }),
    system: last ? Object.assign({}, last.system, { uptimeSeconds: d.bt }) : undefined,
    wifi: last ? last.wifi : undefined,
    sensors: last ? last.sensors : undefined,
    interruptedCycleSeconds: last ? last.interruptedCycleSeconds : 0,
  });
  if (d.hf !== undefined) merged.liveHeapBytes = d.hf;
  if (merged.sensors) {
    merged.sensors.valid0 = !!d.s0; merged.sensors.valid1 = !!d.s1;
    merged.sensors.raw0 = d.s0t; merged.sensors.raw1 = d.s1t;
    merged.sensors.online0 = d.s0o !== undefined ? !!d.s0o : !!d.s0;
    merged.sensors.online1 = d.s1o !== undefined ? !!d.s1o : !!d.s1;
    if (d.s0f !== undefined) merged.sensors.failures0 = d.s0f;
    if (d.s1f !== undefined) merged.sensors.failures1 = d.s1f;
    if (d.sl0 !== undefined) merged.sensors.slot0 = d.sl0;
    if (d.crc0 !== undefined) merged.sensors.crc0 = d.crc0;
    if (d.loss0 !== undefined) merged.sensors.loss0 = d.loss0;
    if (d.crc1 !== undefined) merged.sensors.crc1 = d.crc1;
    if (d.loss1 !== undefined) merged.sensors.loss1 = d.loss1;
    if (d.sl1 !== undefined) merged.sensors.slot1 = d.sl1;
  }
  merged.sensor0 = !!d.s0; merged.sensor1 = !!d.s1;
  merged.s0o = d.s0o !== undefined ? !!d.s0o : !!d.s0;
  merged.s1o = d.s1o !== undefined ? !!d.s1o : !!d.s1;
  merged.relayForcedOff = !!d.fo;
  merged.otaLocked = !!d.ol;
  merged.divergenceSeconds = d.dv !== undefined ? d.dv : 0;
  merged.outlierChannel = d.do !== undefined ? d.do : -1;
  merged.lastReason = d.lr !== undefined ? d.lr : merged.lastReason;
  if (d.sa !== undefined) merged.sourceActiveBle = !!d.sa;
  if (d.sb !== undefined) merged.sourcePreferredBle = !!d.sb;
  if (d.sr !== undefined) merged.sourceReason = d.sr;
  if (d.sl !== undefined) merged.sourcePreferredLive = !!d.sl;
  merged.stuckVerifying = d.sv !== undefined ? !!d.sv : !!merged.stuckVerifying;
  if (d.cv !== undefined) merged.clockLiveValid = !!d.cv;
  if (d.ce !== undefined) merged.clockLiveEpoch = d.ce;
  if (d.as !== undefined) {
    const prevSched = (last && last.schedule) || {};
    merged.activeSetpoint = d.as;
    merged.schedule = Object.assign({}, prevSched, {
      activeSetpoint: d.as,
      state: d.sc === 0 ? 'off' : (d.sc === 2 ? 'no-time' : (d.sc === 3 ? 'unverified-time' : 'active')),
      enabled: d.se !== undefined ? !!d.se : prevSched.enabled,
    });
  }
  if (d.nc !== undefined) {
    merged.schedule = Object.assign({}, merged.schedule || (last && last.schedule) || {},
                                    { nextChange: d.nc });
  }
  if (merged.schedule && merged.schedule.activeSetpoint === undefined) {
    merged.schedule.activeSetpoint = merged.activeSetpoint;
  }
  state.last = merged;
  onState();
}

function onState() {
  const s = state.last;
  if (!s) return;
  if (s.clock) {
    state.clock.offsetMin = s.clock.utcOffsetMin || state.clock.offsetMin;
    state.clock.source = s.clock.source || 'none';
  }
  const cvalid = (s.clockLiveValid !== undefined) ? s.clockLiveValid
    : (s.clock ? s.clock.valid : state.clock.valid);
  const cepoch = (s.clockLiveEpoch !== undefined) ? s.clockLiveEpoch
    : (s.clock ? s.clock.epochUtc : state.clock.epoch);
  state.clock.valid = !!cvalid;
  state.clock.epoch = cvalid ? (cepoch || 0) : 0;
  renderGlobals(s);
  if (pages.home && currentPageName === 'home') { try { pages.home.live(s); } catch (e) { } }
  if (currentPage && currentPageName !== 'home' && currentPage.live) {
    try { currentPage.live(s); } catch (e) { }
  }
  applyLink();
}

function renderGlobals(s) {
  // Живая атмосфера всего интерфейса
  document.body.classList.toggle('is-heating', !!s.relay && s.mode !== 'SAFE MODE');
  document.body.classList.toggle('is-backup', s.mode === 'SENSOR BACKUP');
  document.body.classList.toggle('is-safe', s.mode === 'SAFE MODE');

  const badge = $('modeBadge');
  if (badge) {
    setText(badge, s.mode || 'BOOT');
    badge.className = 'badge ' + (
      s.mode === 'NORMAL' ? 'normal'
        : s.mode === 'SENSOR BACKUP' ? 'backup'
          : s.mode === 'SAFE MODE' ? 'safe' : 'boot');
  }

  const otaLock = !!s.otaLocked;
  const banner = $('otaLockBanner');
  if (banner) banner.hidden = !otaLock;
  if (otaLock && !state.warnedOtaLock) toast('Реле заблокировано: открыто обновление прошивки', 'warn');
  state.warnedOtaLock = otaLock;

  const sy = s.system || {};
  const bi = $('buildInfo');
  if (bi) setText(bi, `UI v${UI_VERSION} · прошивка ${sy.firmware || '—'} · собрана ${sy.buildTime || '—'}`);

  const prevMode = state.lastMode;
  if (prevMode !== undefined && prevMode !== s.mode) {
    clearTimeout(state.modeAlertTimer);
    state.modeAlertTimer = null;
    if (state.modeAlertMsg) {
      dismissSticky(state.modeAlertMsg);
      state.modeAlertMsg = null;
    }

    const reason = s.lastReason !== undefined ? s.lastReason : state.lastReason;
    if (s.mode === 'SAFE MODE') {
      const msg = reason === 4
        ? 'Датчик не реагирует на нагрев и охлаждение — отопление выключено'
        : (reason === 2 ? 'Нет измерений и нет истории циклов — отопление выключено'
                        : 'Оба датчика недоступны, отопление выключено');
      state.modeAlertMsg = msg;
      state.modeAlertTimer = setTimeout(() => {
        state.modeAlertTimer = null;
        if (state.lastMode === 'SAFE MODE') toast(msg, 'error');
      }, MODE_ERR_DELAY_MS);
    } else if (s.mode === 'SENSOR BACKUP') {
      toast('Оба датчика потеряны — работа по статистике циклов', 'warn');
    } else if (s.mode === 'NORMAL') {
      toast('Датчики восстановлены, режим NORMAL', 'ok');
    }
  }
  state.lastMode = s.mode;
  state.lastReason = s.lastReason;

  const sen = s.sensors || {};
  const online0 = s.s0o !== undefined ? s.s0o : !!sen.online0;
  const online1 = s.s1o !== undefined ? s.s1o : !!sen.online1;
  const anySensor = online0 || online1;
  if (state.sensorsOk === true && !anySensor) toast('Один из датчиков перестал отвечать — работаем на оставшемся', 'warn');
  else if (state.sensorsOk === false && anySensor) toast('Датчики снова на связи', 'ok');
  state.sensorsOk = anySensor;

  const latchedNoData = s.relayLatchedNoData !== undefined
    ? !!s.relayLatchedNoData
    : (!!s.relayForcedOff && (s.mode === 'SENSOR BACKUP' || s.mode === 'SAFE MODE'));
  if (latchedNoData && !state.warnedLatched) {
    toast('Реле выключено защитой: датчиков нет, автомат работает без данных — нужен осмотр датчиков', 'error');
  }
  state.warnedLatched = latchedNoData;

  if (s.relayForcedOff && !state.warnedForcedOff) {
    toast('Реле принудительно выключено контролем живости цикла', 'error');
  }
  state.warnedForcedOff = !!s.relayForcedOff;

  const STUCK_MSG = 'Нагрев отключен - проверка датчиков.';
  if (s.stuckVerifying && !state.warnedStuck) {
    stickyToast(STUCK_MSG, 'warn');
  } else if (!s.stuckVerifying && state.warnedStuck) {
    dismissSticky(STUCK_MSG);
  }
  state.warnedStuck = !!s.stuckVerifying;

  if (typeof sen.sensorRebinds === 'number') {
    if (state.lastRebinds === undefined) state.lastRebinds = sen.sensorRebinds;
    else if (sen.sensorRebinds > state.lastRebinds) {
      const roms = [sen.rom0, sen.rom1].filter(Boolean).join(' и ');
      toast('Датчик подключён: ' + (roms || 'новый адрес') + ' — канал занят', 'ok');
      state.lastRebinds = sen.sensorRebinds;
    }
  }
}

function startPolling() {
  if (state.pollTimer) return;
  state.pollTimer = setInterval(() => {
    getJSON('/api/status').then(applySnapshot)
      .catch(() => { state.httpAlive = false; applyLink(); });
  }, 5000);
}
function stopPolling() { if (state.pollTimer) { clearInterval(state.pollTimer); state.pollTimer = null; } }
function applySnapshot(s) {
  state.httpAlive = true;
  if (s && s.source) {
    if (s.sourceActiveBle === undefined) s.sourceActiveBle = s.source.active === 'ble';
    if (s.sourcePreferredBle === undefined) s.sourcePreferredBle = s.source.preferred === 'ble';
    if (s.sourcePreferredLive === undefined) s.sourcePreferredLive = !!s.source.preferredLive;
  }
  state.last = s; onState(); applyLink();
}
async function refreshStatus() {
  try { applySnapshot(await getJSON('/api/status')); }
  catch (e) { state.httpAlive = false; applyLink(); }
}

// ===========================================================================
//  Страница «Главная» — интерактивный циферблат + Bento-панель
// ===========================================================================
const DIAL = { cx: 130, cy: 130, r: 104, a0: 135, sweep: 270, vmin: 10, vmax: 30 };

function dialPolar(r, deg) {
  const a = deg * Math.PI / 180;
  return [DIAL.cx + r * Math.cos(a), DIAL.cy + r * Math.sin(a)];
}
function dialAngle(v) {
  const f = (v - DIAL.vmin) / (DIAL.vmax - DIAL.vmin);
  return DIAL.a0 + Math.min(1, Math.max(0, f)) * DIAL.sweep;
}
function dialArc(r, degFrom, degTo) {
  const [x0, y0] = dialPolar(r, degFrom);
  const [x1, y1] = dialPolar(r, degTo);
  const large = (degTo - degFrom) > 180 ? 1 : 0;
  return `M ${x0.toFixed(2)} ${y0.toFixed(2)} A ${r} ${r} 0 ${large} 1 ${x1.toFixed(2)} ${y1.toFixed(2)}`;
}

function buildDial(svg) {
  const NS = 'http://www.w3.org/2000/svg';
  const mk = (tag, attrs, parent) => {
    const el = document.createElementNS(NS, tag);
    for (const k in attrs) el.setAttribute(k, attrs[k]);
    (parent || svg).appendChild(el);
    return el;
  };

  const defs = mk('defs', {});
  const grad = mk('linearGradient', {
    id: 'gradArc', gradientUnits: 'userSpaceOnUse',
    x1: dialPolar(DIAL.r, DIAL.a0)[0], y1: dialPolar(DIAL.r, DIAL.a0)[1],
    x2: dialPolar(DIAL.r, DIAL.a0 + DIAL.sweep)[0], y2: dialPolar(DIAL.r, DIAL.a0 + DIAL.sweep)[1],
  }, defs);
  mk('stop', { offset: '0%', 'class': 'ga-cold' }, grad);
  mk('stop', { offset: '50%', 'class': 'ga-mid' }, grad);
  mk('stop', { offset: '100%', 'class': 'ga-heat' }, grad);

  const st = document.createElement('style');
  st.textContent = '.ga-cold{stop-color:var(--cold)}.ga-mid{stop-color:var(--accent)}.ga-heat{stop-color:var(--heat)}';
  svg.appendChild(st);

  mk('path', { 'class': 'dial-aura', d: dialArc(DIAL.r, DIAL.a0, DIAL.a0 + DIAL.sweep) });
  mk('path', { 'class': 'dial-glow-ring', d: dialArc(DIAL.r, DIAL.a0, DIAL.a0 + DIAL.sweep) });
  mk('path', { 'class': 'dial-track', d: dialArc(DIAL.r, DIAL.a0, DIAL.a0 + DIAL.sweep) });

  const ticks = mk('g', { 'class': 'dial-ticks' });
  const tickList = [];
  for (let v = DIAL.vmin; v <= DIAL.vmax; v += 1) {
    const a = dialAngle(v);
    const major = (v % 5 === 0);
    const [x0, y0] = dialPolar(major ? 81 : 88, a);
    const [x1, y1] = dialPolar(95, a);
    const el = mk('line', { x1: x0, y1: y0, x2: x1, y2: y1, 'class': major ? 'major' : '' }, ticks);
    tickList.push({ v, el });
  }

  const labels = mk('g', { 'class': 'dial-nums' });
  const stl = document.createElement('style');
  stl.textContent = '.dial-nums text{fill:var(--faint);font:600 10.5px var(--font);text-anchor:middle;pointer-events:none}';
  svg.appendChild(stl);
  for (const v of [10, 15, 20, 25, 30]) {
    const [x, y] = dialPolar(121, dialAngle(v));
    const t = mk('text', { x: x, y: y + 3.5 }, labels);
    t.textContent = String(v) + '°';
  }

  const hyst = mk('path', { 'class': 'dial-hyst', d: '', style: 'display:none' });
  const active = mk('path', { 'class': 'dial-active', d: '', style: 'display:none' });
  const sp = mk('g', { 'class': 'dial-sp', style: 'display:none' });
  mk('circle', { r: 16, 'class': 'knob-halo' }, sp);
  mk('circle', { r: 8.5, 'class': 'knob-dot' }, sp);

  return { hyst, active, sp, tickList, mk };
}

const spTxt = (v) => (typeof v === 'number' ? v.toFixed(2) + '°' : '—');

const dashboard = {
  mount(root) {
    root.innerHTML = `
      <div class="bento-home">
        <section class="card hero" id="cardHero">
          <div class="hero-head">
            <div>
              <div class="card-title">${icon('flame')}<span>Климат-контроль</span></div>
              <span class="hero-sub" data-role="hsub" style="font-size:0.82rem;color:var(--fg-secondary);display:block;margin-top:4px;">Автономный термостат</span>
            </div>
            <div class="hero-conn"><span class="dot" data-role="hdot"></span><span data-role="hconn">offline</span></div>
          </div>

          <div class="dialwrap" data-role="dialwrap" role="group" aria-label="Температура и уставка">
            <div class="dial-bezel" aria-hidden="true"></div>
            <svg class="dial" viewBox="-12 -12 284 284" data-role="dial" role="img"
                 aria-label="Шкала температуры"></svg>
            <div class="dial-center">
              <div class="dial-flame" data-role="flame">${icon('flame')}</div>
              <div class="dial-temp">
                <span class="temp-int" data-role="tempInt">--</span><span class="temp-frac" data-role="tempFrac">.--</span><span class="unit">°C</span>
              </div>
              <div class="dial-target">уставка <b data-role="target">--.--°</b></div>
            </div>
          </div>

          <div class="dial-ctl" data-role="dialCtl">
            <button type="button" class="stepper" data-role="spDown" aria-label="Уменьшить уставку на полградуса">${icon('minus')}</button>
            <span class="step-label">Уставка<br>± 0.5°</span>
            <button type="button" class="stepper" data-role="spUp" aria-label="Увеличить уставку на полградуса">${icon('plus')}</button>
          </div>

          <div class="hero-sched-banner" data-role="schedRow" hidden>
            <div class="hero-sched-content">
              <span class="hero-sched-ic" aria-hidden="true">${icon('schedule')}</span>
              <span class="hero-sched-text" data-role="schedSp"></span>
            </div>
            <a class="hero-sched-btn" href="#/schedule">Настроить</a>
          </div>

          <div class="hero-relay" data-role="relaybox">
            <span class="relay-state" data-role="relay">Ожидание</span>
            <span class="cycle tabular" data-role="cycle">00:00:00</span>
          </div>

          <div class="hero-meta tabular" data-role="meta"></div>

          <div class="row" data-role="manualRow" hidden style="justify-content:center">
            <a class="pill lost" href="#/climate">Регулирование выключено — реле удерживается OFF</a>
          </div>
        </section>

        <div class="bento-col">
          <section class="card">
            <div class="card-header">
              <h2 class="card-title">${icon('sensors')}<span>Датчики температуры</span></h2>
              <a href="#/sensors" class="btn sm ghost">Все →</a>
            </div>
            <div class="mini-grid">
              <div class="mini-tile">
                <span class="mt-k">DS18B20 · #1</span>
                <span class="mt-v tabular" data-role="s0">—</span>
              </div>
              <div class="mini-tile">
                <span class="mt-k">DS18B20 · #2</span>
                <span class="mt-v tabular" data-role="s1">—</span>
              </div>
            </div>
          </section>

          <section class="card">
            <div class="card-header">
              <h2 class="card-title">${icon('schedule')}<span>Расписание</span></h2>
              <a href="#/schedule" class="btn sm ghost">График →</a>
            </div>
            <div class="stat-row"><span class="k">Статус</span><span class="v" data-role="sched">—</span></div>
            <div class="stat-row"><span class="k">Следующая смена</span><span class="v tabular" data-role="next">—</span></div>
          </section>

          <section class="card">
            <div class="card-header">
              <h2 class="card-title">${icon('wifi')}<span>Связь и время</span></h2>
              <a href="#/system" class="btn sm ghost">Система →</a>
            </div>
            <div class="stat-row"><span class="k">Wi-Fi сеть</span><span class="v" data-role="wifi">—</span></div>
            <div class="stat-row"><span class="k">Системное время</span><span class="v tabular" data-role="time">—</span></div>
          </section>
        </div>
      </div>

      <section class="card backup" data-role="backupWarn" hidden>
        <div class="card-header">
          <h2 class="card-title" style="color:var(--warn)">${icon('alert')}<span>Датчики недоступны (Аварийный цикл)</span></h2>
        </div>
        <div class="small" data-role="backupWarnText"></div>
        <div class="row" style="margin-top:0.25rem"><a class="btn warn sm" href="#/sensors">Подробнее о фазе аварии →</a></div>
      </section>

      <section class="card danger" data-role="otaNote" hidden>
        <div class="card-header">
          <h2 class="card-title" style="color:var(--bad)">${icon('alert')}<span>Защитная блокировка реле</span></h2>
        </div>
        <div class="small">Реле принудительно выключено защитой. Перейдите в раздел <a href="#/system">«Система»</a> и проверьте журнал устройства.</div>
      </section>`;

    this.rootEl = root;
    this.dialRefs = buildDial(this.q('dial'));
    this.spEdit = null;
    this.spTimer = null;
    this.dragging = false;

    this.q('spUp').addEventListener('click', () => this.stepSp(+0.5));
    this.q('spDown').addEventListener('click', () => this.stepSp(-0.5));
    this.bindDialDrag();
  },

  unmount() {
    clearTimeout(this.spTimer);
    this.dragging = false;
    this.rootEl = null;
    this.dialRefs = null;
  },

  q(role) { return this.rootEl ? this.rootEl.querySelector(`[data-role="${role}"]`) : null; },

  // Общий планировщик отправки уставки (используется кнопками, свайпом и колесом)
  commitSp(v) {
    const s = state.last || {};
    const lim = state.limits || { setpointMin: 10, setpointMax: 30 };
    v = Math.round(v * 100) / 100;
    v = Math.min(lim.setpointMax, Math.max(lim.setpointMin, v));
    this.spEdit = v;
    setText(this.q('target'), v.toFixed(2) + '°');
    this.paintDial(s, v);
    clearTimeout(this.spTimer);
    const val = v;
    this.spTimer = setTimeout(async () => {
      if (this.spEdit !== val) return;
      try {
        await putJSON('/api/settings', { setpoint: val });
        if (this.spEdit === val) {
          this.spEdit = null;
          toast('Уставка: ' + (Math.round(val * 10) / 10) + '°', 'ok');
        }
      } catch (e) {
        if (this.spEdit === val) {
          this.spEdit = null;
          toast('Уставка не применена: ' + e.message, 'error');
          if (state.last) this.live(state.last);
        }
      }
    }, 600);
  },

  stepSp(delta) {
    if (scheduleOverrides(state.last)) {
      toast('Уставку задаёт расписание — ручная уставка не действует, пока расписание включено', 'warn');
      return;
    }
    const s = state.last || {};
    const base = (this.spEdit !== null) ? this.spEdit
      : (typeof s.setpoint === 'number' ? s.setpoint : 25);
    if (navigator.vibrate) try { navigator.vibrate(6); } catch (e) { }
    this.commitSp(base + delta);
  },

  bindDialDrag() {
    const svg = this.q('dial');
    const wrap = this.q('dialwrap');
    if (!svg || !wrap) return;

    const valueFromPointer = (ev) => {
      const rect = svg.getBoundingClientRect();
      const cx = rect.left + rect.width / 2;
      const cy = rect.top + rect.height / 2;
      const deg = (Math.atan2(ev.clientY - cy, ev.clientX - cx) * 180 / Math.PI + 360) % 360;
      let rel = (deg - DIAL.a0 + 360) % 360;
      if (rel > DIAL.sweep) {
        rel = rel > (DIAL.sweep + (360 - DIAL.sweep) / 2) ? 0 : DIAL.sweep;
      }
      const raw = DIAL.vmin + (rel / DIAL.sweep) * (DIAL.vmax - DIAL.vmin);
      const lim = state.limits || { setpointMin: 10, setpointMax: 30 };
      const snapped = Math.round(raw * 2) / 2;
      return Math.min(lim.setpointMax, Math.max(lim.setpointMin, snapped));
    };

    svg.addEventListener('pointerdown', (ev) => {
      if (scheduleOverrides(state.last)) return;
      this.dragging = true;
      svg.classList.add('dragging');
      wrap.classList.add('is-dragging');
      try { svg.setPointerCapture(ev.pointerId); } catch (e) { }
      const v = valueFromPointer(ev);
      if (v !== this.spEdit) {
        if (navigator.vibrate) try { navigator.vibrate(6); } catch (e) { }
        this.commitSp(v);
      }
    });

    svg.addEventListener('pointermove', (ev) => {
      if (!this.dragging) return;
      const v = valueFromPointer(ev);
      if (v !== this.spEdit) {
        if (navigator.vibrate) try { navigator.vibrate(6); } catch (e) { }
        this.commitSp(v);
      }
    });

    const endDrag = () => {
      if (!this.dragging) return;
      this.dragging = false;
      svg.classList.remove('dragging');
      wrap.classList.remove('is-dragging');
    };
    svg.addEventListener('pointerup', endDrag);
    svg.addEventListener('pointercancel', endDrag);

    svg.addEventListener('wheel', (ev) => {
      if (scheduleOverrides(state.last)) return;
      ev.preventDefault();
      this.stepSp(ev.deltaY < 0 ? +0.5 : -0.5);
    }, { passive: false });
  },

  paintDial(s, editSp) {
    const R = this.dialRefs;
    if (!R) return;
    const t = (s.temperatureValid && typeof s.temperature === 'number') ? s.temperature : null;
    const active = activeSetpointOf(s);
    const sp = (editSp !== null && editSp !== undefined) ? editSp
      : (active === null
        ? (typeof s.setpoint === 'number' ? s.setpoint : null)
        : active);

    if (t === null) {
      R.active.style.display = 'none';
    } else {
      R.active.style.display = '';
      R.active.setAttribute('d', dialArc(DIAL.r, DIAL.a0, Math.max(DIAL.a0 + 1.5, dialAngle(t))));
    }

    if (R.tickList) {
      for (const tk of R.tickList) {
        tk.el.classList.toggle('lit', !!s.relay && t !== null && tk.v <= t);
      }
    }

    const hy = (typeof s.hysteresis === 'number') ? s.hysteresis : 0;
    if (sp === null) {
      R.sp.style.display = 'none';
      R.hyst.style.display = 'none';
    } else {
      const [x, y] = dialPolar(DIAL.r, dialAngle(sp));
      R.sp.style.display = '';
      R.sp.setAttribute('transform', `translate(${x.toFixed(2)} ${y.toFixed(2)})`);
      if (hy > 0.01) {
        R.hyst.style.display = '';
        R.hyst.setAttribute('d', dialArc(DIAL.r + 10, dialAngle(sp - hy / 2), dialAngle(sp + hy / 2)));
      } else {
        R.hyst.style.display = 'none';
      }
    }

    const wrap = this.q('dialwrap');
    if (wrap) wrap.classList.toggle('heating', !!s.relay && s.mode !== 'SAFE MODE');

    const svg = this.q('dial');
    if (svg) {
      svg.classList.toggle('locked', scheduleOverrides(s));
      const tTxt = t === null ? 'нет данных' : t.toFixed(2) + ' градусов';
      const sTxt = sp === null ? '' : `, уставка ${sp.toFixed(2)} градусов`;
      svg.setAttribute('aria-label', `Температура ${tTxt}${sTxt}`);
    }
  },

  live(s) {
    if (!this.rootEl) return;
    const q = (r) => this.q(r);

    if (s.temperatureValid && typeof s.temperature === 'number') {
      const parts = s.temperature.toFixed(2).split('.');
      setText(q('tempInt'), parts[0]);
      setText(q('tempFrac'), '.' + parts[1]);
    } else {
      setText(q('tempInt'), '--');
      setText(q('tempFrac'), '.--');
    }

    const active = activeSetpointOf(s);
    const shownSp = (this.spEdit !== null) ? this.spEdit
      : (active === null ? s.setpoint : active);
    setText(q('target'), (typeof shownSp === 'number' ? shownSp.toFixed(2) : '--.--') + '°');

    const overrides = scheduleOverrides(s);
    const up = q('spUp'), dn = q('spDown');
    if (up) up.disabled = overrides;
    if (dn) dn.disabled = overrides;
    const ctl = q('dialCtl');
    if (ctl) ctl.classList.toggle('off', overrides);
    const schedRow = q('schedRow');
    if (schedRow) {
      schedRow.hidden = !overrides;
      if (overrides) {
        setText(q('schedSp'), `Расписание: действует ${spTxt(active)}, ручная выключена`);
      }
    }

    const manualRow = q('manualRow');
    if (manualRow) manualRow.hidden = s.autoMode !== false;

    const hsub = q('hsub');
    if (hsub) {
      let sub = bleActiveOf(s) ? 'Источник: BLE · Автоматический режим' : 'Автоматический климат-контроль';
      if (s.autoMode === false) sub = 'Ручной режим — нагрев выключен';
      else if (s.mode === 'SENSOR BACKUP') sub = 'Аварийный цикл по таймеру';
      else if (s.mode === 'SAFE MODE') sub = 'Аварийная остановка (SAFE MODE)';
      setText(hsub, sub);
    }

    this.paintDial(s, this.spEdit);

    const on = !!s.relay;
    const rs = q('relay');
    setText(rs, on ? 'Нагрев' : 'Ожидание');
    rs.className = 'relay-state' + (on ? ' on' : '');
    setText(q('cycle'), s.currentCycle || '00:00:00');

    const filtOk = s.temperatureValid && !bleActiveOf(s) && !s.skipFilters;
    setText(q('meta'),
      `сглаженная ${filtOk ? s.filteredTemperature.toFixed(2) : '--.--'}°`
      + ` · гистерезис ${(s.hysteresis || 0).toFixed(2)}° · k ${(s.k || 0).toFixed(2)}`);

    const sen = s.sensors || {};
    const paintS = (i) => {
      const valid = (i === 0) ? s.sensor0 : s.sensor1;
      const online = (i === 0)
        ? (s.s0o !== undefined ? s.s0o : !!sen.online0)
        : (s.s1o !== undefined ? s.s1o : !!sen.online1);
      const raw = (i === 0) ? sen.raw0 : sen.raw1;
      const el = q('s' + i);
      if (!el) return;
      const t = valid ? Number(raw).toFixed(2) + '°' : '--.--°';
      setText(el, t + (online ? ' ✓' : ' ✕'));
      el.className = 'mt-v tabular ' + (valid ? 'ok' : (online ? '' : 'bad'));
    };
    paintS(0); paintS(1);

    const sc = s.schedule || {};
    setText(q('sched'), s.scheduleEnabled === undefined
      ? (SCHED_STATE_SHORT[sc.state] || sc.state || '—')
      : (s.scheduleEnabled ? 'включено' : 'выключено'));
    if (sc.state === 'active' && sc.nextChange) {
      setText(q('next'), minStr(nextPointMinute(sc.nextChange)));
    } else {
      setText(q('next'), '—');
    }

    const wf = s.wifi || {};
    setText(q('wifi'), wf.connected ? `подключено (${wf.rssi} dBm)` : 'не подключено');

    const cl = s.clock || {};
    const liveValid = s.clockLiveValid;
    const liveEpoch = s.clockLiveEpoch;
    const valid = (liveValid !== undefined) ? liveValid : cl.valid;
    const epoch = (liveEpoch !== undefined) ? liveEpoch : cl.epochUtc;
    setText(q('time'), valid && epoch ? timeStr(epoch).slice(0, 8) : 'нет времени');

    const bw = q('backupWarn');
    const backupOn = s.mode === 'SENSOR BACKUP' || s.mode === 'SAFE MODE';
    bw.hidden = !backupOn;
    if (backupOn) {
      const b = s.backup || {};
      setText(q('backupWarnText'), b.suspended
        ? 'Регулирование выключено, нагрев приостановлен.'
        : `Фаза ${b.phase || '—'}, прошло ${b.phaseElapsed || '00:00:00'}, `
          + `осталось ${b.phaseRemaining || '—'}. Подробности — на странице «Датчики».`);
    }

    const otaNote = q('otaNote');
    const forced = !!s.relayForcedOff && !backupOn;
    otaNote.hidden = !forced;
  },
};

// ===========================================================================
//  Инициализация
// ===========================================================================
function init() {
  buildNav();
  applyTheme();
  register('home', dashboard);

  const tb = $('themeBtn');
  if (tb) { if (nativeHost()) tb.remove(); else tb.addEventListener('click', cycleTheme); }
  const unlock = $('btnOtaUnlock');
  if (unlock) unlock.addEventListener('click', async () => {
    try { await post('/api/update/confirm'); toast('Блокировка снята, отопление под управлением', 'ok'); }
    catch (e) { toast('Ошибка: ' + e.message, 'error'); }
  });

  window.addEventListener('hashchange', onHashChange);
  navigate(currentRoute(), true);

  refreshStatus();
  getJSON('/api/settings').then((s) => { state.limits = s.limits || null; }).catch(() => { });
  connectWS();
  setTimeout(() => {
    if (!state.ws || state.ws.readyState !== WebSocket.OPEN) { startPolling(); applyLink(); scheduleReconnect(); }
  }, 6000);

  setInterval(() => {
    if (state.otaBusy) return;
    refreshStatus();
    if (state.ws && state.ws.readyState === WebSocket.OPEN) stopPolling();
    else scheduleReconnect();
  }, 30000);

  document.addEventListener('visibilitychange', () => {
    if (document.visibilityState === 'visible') { connectWS(); refreshStatus(); }
  });

  if (window.matchMedia) {
    window.matchMedia('(prefers-color-scheme: dark)').addEventListener?.('change', () => {
      if (currentTheme() === 'system') applyTheme();
    });
  }
}

const TH = {
  UI_VERSION, state, pages, register, toast, askConfirm, askToken,
  getToken, setToken, authHeaders, getJSON, putJSON, post, fetchAuth, openHtmlModal,
  refreshStatus, bleActiveOf,
  activeSetpointOf, nextPointMinute, scheduleOverrides, minStr, parseMinStr, offsetStr,
  fmtDur, fmtMin, fmtUptime, dateStr, timeStr, dateTimeStr, esc, icon, setText,
  applyTheme,
  CLOCK_SOURCE_NAME, SCHED_STATE_TEXT, SCHED_STATE_SHORT,
  toastLevels: TOAST_TTL,
};
window.TH = TH;

document.addEventListener('DOMContentLoaded', init);