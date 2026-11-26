'use strict';

// ===========================================================================
//  Thermostat UI 3.x — ядро (для ESP32 / ESP32-C3, каталог data32/).
//
//  Слои: утилиты → тосты → авторизация → HTTP → модалки → тема → состояние →
//  роутер → WebSocket → страница «Главная» (циферблат).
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
//  Изменяющие запросы требуют заголовок X-Auth-Token (16 hex из Serial-лога).
//  Живой кадр и снимок — РАЗНЫЕ имена полей: кадр компактный (t, sp, m, …),
//  слияние делает mergeLive(). Ничего не выдумывать: см. buildWsMessage()
//  в src/web/web.cpp.
// ===========================================================================

const UI_VERSION = '4.2.0';

const $ = (id) => document.getElementById(id);
const esc = (s) => String(s == null ? '' : s)
  .replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;')
  .replace(/"/g, '&quot;').replace(/'/g, '&#39;');

// Пишет текст, только если он изменился: живой кадр приходит раз в секунду,
// и без этой защиты DOM дёргался бы даже на неизменных значениях.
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
// error не скрывается сам: потерянная ошибка отопления — это отопление,
// о котором владелец не узнал.
const TOAST_TTL = { error: 0, warn: 8000, ok: 3500, info: 3500 };
const MAX_VISIBLE = 3;
// [BUG-062] Задержка показа error-тоста входа в SAFE MODE. Прошивка коротко
// уходит в SAFE в конце 15-минутной проверки охлаждением, если падение
// температуры не подтвердилось на границе фазы, и через 6-9 секунд сама
// возвращается в NORMAL (handleRecovery: 5 тиков + проверка стабильности).
// Показывать «отопление выключено» на эти секунды — ложная тревога для
// владельца. Реальная авария от этого не теряется: показ просто откладывается,
// а уже показанный тост снимается при следующей смене режима.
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

// Вытеснение по счётчику MAX_VISIBLE. Висячие тосты (dataset.sticky) не
// трогаем: их снимает смена состояния, а не нехватка места, иначе
// предупреждение о проверке датчиков исчезло бы под очередью сообщений.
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

// Висячее сообщение: жёлтое (level), БЕЗ таймера — висит, пока состояние
// не сменится, — с крестиком для ручного закрытия. Снимается явно через
// dismissSticky(). Нужно фазе проверки охлаждением (stuckVerifying):
// реле принудительно погашено на 15 минут, и без объяснения это выглядит
// как «котёл внезапно погас».
function stickyToast(msg, level = 'warn') {
  const box = toastEl();
  for (const n of box.children) {
    if (n.dataset.msg === msg) return n;   // уже висит — не дублируем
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

// Снять висячее сообщение по смене состояния. Если пользователь успел
// закрыть его сам — тихо выходим.
function dismissSticky(msg) {
  const box = document.getElementById('toasts');
  if (!box) return;
  for (const n of Array.from(box.children)) {
    if (n.dataset.msg === msg) n.remove();
  }
}

// ---------------------------------------------------------- авторизация
// Токен — общий секрет из NVS, печатается в Serial при старте и при подъёме
// AP. GET-маршруты открыты, изменяющие требуют X-Auth-Token.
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

// Запрос, который сам разбирается с 401.
//
// [AUD-014] Токен в браузере мог устареть: секрет устройства меняется при
// обновлении прошивки (с 2.2.1 он случайный и не выводится из MAC-адреса),
// и прежний токен перестаёт работать. Раньше новый токен спрашивали только
// putJSON()/post(), а окно OTA (GET /update) и сама отправка образа отвечали
// голым «Ошибка: HTTP 401» — пользователь не понимал, что нужно ввести новый
// токен, и решал, что «кнопка не работает».
//
// Заголовки пересобираются на каждой попытке, чтобы повтор ушёл с новым
// токеном; тело (File/FormData) при повторе переиспользуется — это Blob,
// его можно передать повторно.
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
    back.append(box);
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
// Форма приходит от устройства с data-platform/data-fssize; успех
// определяется ТЕКСТОМ ответа, а не HTTP-кодом (устройство отвечает 200 и на
// неудачу). Логика вынесена в ядро: она не зависит от страницы открытия.
// [BUG-064] Конец сессии OTA: окно закрыто или образ принят. Возвращает
// интерфейсу право опрашивать и переподключаться — во время сессии они
// молчат, потому что устройство отдало WS-клиентов куче загрузчика и закрыло
// их (см. ws.onclose и otaPrepare в web.cpp).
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
  // innerHTML НЕ выполняет инлайн-скрипты — а форма /update получает
  // data-platform/data-fssize/data-upload ровно таким скриптом. Без ручного
  // запуска атрибуты молча пусты: предпроверка размера littlefs ([BUG-059])
  // не срабатывала вовсе, и выбор raw-транспорта ([шаг 7]) падал бы на
  // multipart. Скрипты пересоздаём — так их исполняет браузер.
  body.querySelectorAll('script').forEach((s) => {
    const n = document.createElement('script');
    if (s.src) n.src = s.src;
    else n.textContent = s.textContent;
    s.replaceWith(n);
  });
  let uploading = false;
  // [BUG-064] Сессия OTA начинается с ОТКРЫТИЯ окна, а не с отправки файла:
  // устройство уже закрыло WS-клиентов (otaPrepare), и до закрытия окна
  // интерфейс не должен ни переподключаться, ни опрашивать /api/status —
  // иначе память, отданная загрузчику, уходит обратно в сокеты ровно перед
  // приёмом образа.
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
      // [Шаг 7] Транспорт выбирает прошивка (data-upload формы): raw — файл
      // голым телом, его размер устройство знает ДО первой записи и отвергает
      // негодный образ без стирания Flash; multipart — прежний FormData-путь,
      // оставлен запасным. Имя файла — только для журнала, поэтому режется до
      // ASCII: заголовок с кириллицей браузер отвергает целиком (ByteString).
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
      // [BUG-064] Сессия OTA (state.otaBusy) выставлена при открытии окна
      // (openHtmlModal) — здесь только страховка от опросов на время отправки.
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
            // [BUG-064] Обрыв соединения — не приговор: отказ по куче/обрыв
            // канала раньше выглядел как «Ошибка сети: Failed to fetch» и
            // убивал попытку навсегда. Теперь обрыв повторяется теми же
            // паузами, что и «устройство занято».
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
          // [BUG-064] При успехе сессия кончилась сама; при отказе окно
          // остаётся открытым для повтора, WS-клиенты — отданными куче.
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
  last: null,              // последний снимок, слитый с живыми кадрами
  lastMode: undefined,
  lastReason: undefined,
  clock: { epoch: 0, valid: false, offsetMin: 0, source: 'none' },
  ws: null, wsRetry: 1000, wsPending: false, wsRetryTimer: null, wsFails: 0,
  // [BUG-063] Момент последнего кадра WS — для сторожа молчания.
  wsLastMsg: 0,
  lastStateMs: 0,
  pollTimer: null,
  httpAlive: false,
  warnedOtaLock: false, warnedLatched: false, warnedForcedOff: false,
  warnedStuck: false, sensorsOk: undefined, lastRebinds: undefined,
  // [BUG-062] Взведённый показ error-тоста входа в SAFE MODE (таймер + текст).
  modeAlertTimer: null, modeAlertMsg: null,
  cyc: { heating: 0, cooling: 0, weights: '—' },
  limits: null,            // границы уставки из GET /api/settings (fallback 10..30)
};

const CLOCK_SOURCE_NAME = { rtc: 'RTC DS3231', sntp: 'NTP (сеть)', none: 'нет' };
// sc живого кадра: 0 off, 1 active, 2 no-time, 3 unverified-time.
// Обязаны совпадать с scheduleStateName() в прошивке.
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

// activeSetpoint лежит в ДВУХ местах (живой кадр — верхний уровень, снимок —
// schedule.activeSetpoint). Чтение только одного давало мигание раз в 30 с,
// поэтому единственная точка чтения — эта функция.
function activeSetpointOf(s) {
  if (!s) return null;
  if (typeof s.activeSetpoint === 'number') return s.activeSetpoint;
  const sc = s.schedule;
  if (sc && typeof sc.activeSetpoint === 'number') return sc.activeSetpoint;
  return null;
}
// Расписание ЗАХВАТЫВАЕТ уставку ровно в состоянии active: регулятор получает
// точку расписания, и ручная уставка не действует вообще. Состояния off
// (выключено/пусто), no-time и unverified-time отдают ручную уставку
// (schedule.cpp, ScheduleManager::activeSetpoint()), и гасить там кнопки
// значило бы врать: ручная уставка в этих состояниях работает.
// Отсюда и текст сообщений, и disabled у кнопок «±» и ползунка «Климата».
function scheduleOverrides(s) {
  return !!(s && s.schedule && s.schedule.state === 'active');
}
// Активный источник — BLE? Поле sourceActiveBle приходит живым кадром (sa) и
// обновляется каждую секунду; блок source остаётся от 30-секундного снимка и
// может отставать. На сборках без BLE (ESP8266) поля нет вовсе — тогда false.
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

// ------------------------------------------------------------- оболочка
// Признак того, что WEB UI открыт в Android-оболочке, а не в браузере:
// объект ThermostatApp внедряет WebView через addJavascriptInterface до
// загрузки документа. Держится при любой навигации — интерфейс один
// документ с hash-роутером, объект переживает и смену страницы, и reload.
// НЕ признак аутентификации: решает только, показывать ли пункт меню.
function nativeHost() {
  try {
    const b = window.ThermostatApp;
    return !!b && typeof b.openAppSettings === 'function';
  } catch (e) { return false; }
}

// Пункт «Настройки приложения» в меню «Ещё». Это действие, а не маршрут,
// поэтому он НЕ входит в ROUTES: иначе попал бы в верхнюю навигацию и
// highlightNav() подсвечивал бы его как активную страницу.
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
      { label: 'Устройство', keys: ['system'] }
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
  // Пункт настроек оболочки: не маршрут, поэтому href="#" с preventDefault() —
  // hash не меняется, страница не перерисовывается. Обработчик делегированный.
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

// Загрузка страницы-модуля ровно один раз. ?v= = UI_VERSION → на устройстве
// serveFile выдаёт долгий immutable-кэш для версионных URL.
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

const pages = {};                  // зарегистрированные страницы
let currentPage = null;
let currentPageName = null;
let navToken = 0;                  // защита от гонок при быстром переключении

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
  if (token !== navToken) return;          // пользователь уже ушёл на другую вкладку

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
  applyLink();                     // свежая точка связи сразу после монтирования
  window.scrollTo(0, 0);
}

function onHashChange() { navigate(currentRoute()); }

// Регистрация страницы модулем (или ядром). Модуль вызывает это синхронно
// при исполнении <script>; navigate() ждёт loadModule() и затем берёт pages[].
function register(name, page) { pages[name] = page; }

// ===========================================================================
//  WebSocket: живой кадр раз в секунду; REST — снимок раз в 30 с.
// ===========================================================================
// [BUG-063] Лимит молчания живого кадра. Прошивка шлёт кадр каждую секунду
// (TH_WS_PUSH_INTERVAL_MS, web.cpp), поэтому тишина дольше 10 с — это не
// «устройство спокойно», а мёртвый сокет: при отключении питания FIN не
// приходит, readyState остаётся OPEN часами, а опрос выключен (stopPolling
// на onopen) — индикатор врал «live» вечно. Сторож рвёт такой сокет сам
// и запускает обычный путь обрыва: опрос, offline, переподключение.
const WS_SILENCE_LIMIT_MS = 10000;
function hasFreshState() {
  return state.lastStateMs > 0 && Date.now() - state.lastStateMs <= WS_SILENCE_LIMIT_MS
    && (state.httpAlive || state.ws?.readyState === WebSocket.OPEN);
}
function updateRelayDisplay() {
  const relay = document.querySelector('[data-role="relay"]');
  const dial = document.querySelector('[data-role="dialwrap"]');
  const fresh = hasFreshState() && typeof state.last?.relay === 'boolean';
  const on = fresh && state.last.relay;
  const mode = fresh ? state.last.mode : null;
  document.body.classList.toggle('is-heating', on);
  document.body.classList.toggle('is-backup', mode === 'SENSOR BACKUP');
  document.body.classList.toggle('is-safe', mode === 'SAFE MODE');
  if (dial) {
    dial.classList.toggle('heating', on);
    if (!on) dial.querySelectorAll('.lit').forEach((tick) => tick.classList.remove('lit'));
  }
  dashboard.updateSetpointControls();
  setText(dashboard.q('cycle'), fresh ? (state.last.currentCycle || '—') : '—');
  if (relay) {
    setText(relay, !fresh ? 'Состояние реле неизвестно' : (on ? 'Нагрев' : 'Ожидание'));
    relay.className = 'relay-state' + (on ? ' on' : '');
  }
}
function applyLink() {
  if (state.ws && state.ws.readyState === WebSocket.OPEN) setLink('ws');
  else if (state.httpAlive) setLink('poll');
  else setLink('offline');
}
// Единый индикатор связи: и верхняя панель, и точка на карточке «Главная».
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
  updateRelayDisplay();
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
    let d;
    try { d = JSON.parse(ev.data); } catch (e) { return; }
    if (!d) return;
    if (d.snap) { refreshStatus(); return; }
    if (typeof d?.seq !== 'number' || typeof d.r !== 'boolean') return;
    state.wsLastMsg = state.lastStateMs = Date.now();
    mergeLive(d);
  };
  ws.onclose = () => {
    if (ws !== state.ws) return;
    state.httpAlive = false;
    applyLink();
    state.wsFails = (state.wsFails || 0) + 1;
    // [BUG-064] Во время сессии OTA устройство ЗАКРЫВАЕТ WS-клиентов
    // сознательно (kStart отдаёт их куче загрузчику). Это не обрыв: ни
    // опросов, ни переподключений, пока окно открыто. Возобновление —
    // endOtaSession().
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

// [BUG-063] Сторож молчания, см. WS_SILENCE_LIMIT_MS. Проверка раз в 2 с —
// обрыв ловится за 10-12 с. Хэндлеры снимаются ДО close(), чтобы поздний
// onclose прошёл мимо (guard ws !== state.ws) и не задублировал очистку;
// httpAlive сбрасывается — последний успех HTTP относится к началу WS-сессии
// и про живое устройство ничего не говорит.
setInterval(() => {
  updateRelayDisplay();
  const ws = state.ws;
  if (!ws || ws.readyState !== WebSocket.OPEN) return;
  // [BUG-064] Во время сессии OTA молчание WS — норма (см. ws.onclose).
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

// Слияние живого кадра со снимком. Имена полей кадра — buildWsMessage()
// в src/web/web.cpp; поля снимка — streamStatusStep(). Оба источника
// авторитетны в своих полях; блок UI не должен смешивать в одном вердикте
// живое поле и поле 30-секундного снимка (BUG-043).
function mergeLive(d) {
  const last = state.last;
  const merged = Object.assign({}, last || {}, {
    mode: d.m,
    temperature: d.t,
    // D2: t — активный источник. При BLE достоверность определяется его
    // свежестью (sl), а не DS18B20 (s0/s1): иначе живой BLE при мёртвом
    // DS18B20 показывался бы как «--.--».
    temperatureValid: d.tv ?? (d.sa ? !!d.sl : (d.s0 || d.s1)),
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
      // Флаг «включено» — ЖИВОЙ (d.se из кадра WS): без него он ждал
      // 30-секундного снимка, и галочка в «Расписании» отставала/откатывалась.
      enabled: d.se !== undefined ? !!d.se : prevSched.enabled,
    });
  }
  if (d.nc !== undefined) {
    // База — merged.schedule (его уже собрал блок d.as выше), а НЕ last.schedule:
    // иначе пересборка из СТАРОГО состояния затирала бы только что проставленные
    // enabled/state/activeSetpoint, и галочка «Расписание включено» не обновлялась.
    merged.schedule = Object.assign({}, merged.schedule || (last && last.schedule) || {},
                                    { nextChange: d.nc });
  }
  if (merged.schedule && merged.schedule.activeSetpoint === undefined) {
    merged.schedule.activeSetpoint = merged.activeSetpoint;
  }
  state.last = merged;
  onState();
}

// Единая точка обновления после любого источника данных.
function onState() {
  const s = state.last;
  if (!s) return;
  if (s.clock) {
    state.clock.offsetMin = s.clock.utcOffsetMin ?? state.clock.offsetMin;
    state.clock.source = s.clock.source || 'none';
  }
  // Часы обновляются в ЯДРЕ, а не только на странице «Система»: от них зависят
  // ось времени графика и даты в журнале.
  const cvalid = (s.clockLiveValid !== undefined) ? s.clockLiveValid
    : (s.clock ? s.clock.valid : state.clock.valid);
  const cepoch = (s.clockLiveEpoch !== undefined) ? s.clockLiveEpoch
    : (s.clock ? s.clock.epochUtc : state.clock.epoch);
  state.clock.valid = !!cvalid;
  state.clock.epoch = cvalid ? (cepoch || 0) : 0;
  renderGlobals(s);
  paintAtmosphere(s);
  if (pages.home && currentPageName === 'home') { try { pages.home.live(s); } catch (e) { } }
  if (currentPage && currentPageName !== 'home' && currentPage.live) {
    try { currentPage.live(s); } catch (e) { }
  }
  applyLink();
}

// Глобальные элементы: режим, баннер OTA-замка, footer, связь, тосты смены режима.
function renderGlobals(s) {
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

  // Подвал сайдбара (десктоп): то же, что и строка внизу страницы на телефоне.
  const sfFw = $('sfFw');
  if (sfFw) {
    setText(sfFw, sy.firmware || '—');
    sfFw.title = sy.buildTime ? 'собрана ' + sy.buildTime : '';
    setText($('sfUi'), 'v' + UI_VERSION);
    const wf = s.wifi || {};
    setText($('sfIp'), wf.ip || (wf.apActive && wf.apIp) || '—');
    setText($('sfUp'), Number.isFinite(sy.uptimeSeconds) ? fmtUptime(sy.uptimeSeconds) : '—');
  }

  // Смена режима — важное событие, показываем из любого раздела.
  // lr: 2 = нет измерений и нет истории, 4 = stuck-детектор (см. прошивку).
  const prevMode = state.lastMode;
  if (prevMode !== undefined && prevMode !== s.mode) {
    // [BUG-062] Любая смена режима гасит и взведённый, и уже показанный
    // error-тост входа в SAFE: текст «отопление выключено» описывает состояние,
    // которого после выхода из SAFE больше нет, и висеть ему нечем.
    clearTimeout(state.modeAlertTimer);
    state.modeAlertTimer = null;
    if (state.modeAlertMsg) {
      dismissSticky(state.modeAlertMsg);
      state.modeAlertMsg = null;
    }

    const reason = s.lastReason !== undefined ? s.lastReason : state.lastReason;
    if (s.mode === 'SAFE MODE') {
      // [BUG-062] Показ отложен: короткий флажок SAFE→NORMAL (ложный трип
      // stuck-детектора в конце проверки охлаждением) не должен показывать
      // «отопление выключено». Настоящий SAFE держится дольше
      // MODE_ERR_DELAY_MS — тост появится на 15 секунд позже, ничего не теряется.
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

  // relayLatchedNoData в живой кадр не выводится (AUD-02): состояние
  // восстанавливается из fo + mode, которые в кадре уже есть.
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

  // Фаза проверки охлаждением (stuckVerifying): реле принудительно погашено
  // на 15 минут — для владельца котёл внезапно погас без объяснения.
  // Висячее жёлтое сообщение держится ВСЮ фазу (без таймера), снимается
  // только при смене состояния (проверка закончилась: ложная тревога — нагрев
  // продолжился, или подтверждение — уходим в SAFE MODE с error-тостом,
  // отложенным на MODE_ERR_DELAY_MS [BUG-062]).
  // Закрыть крестиком можно вручную — повторно не показывается, пока
  // состояние то же (edge через state.warnedStuck).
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

// --------------------------------------------------- REST-поллинг снимка
function startPolling() {
  if (state.pollTimer) return;
  state.pollTimer = setInterval(() => {
    getJSON('/api/status').then(applySnapshot)
      .catch(() => { state.httpAlive = false; applyLink(); });
  }, 5000);
}
function stopPolling() { if (state.pollTimer) { clearInterval(state.pollTimer); state.pollTimer = null; } }
function applySnapshot(s) {
  state.lastStateMs = Date.now();
  state.httpAlive = true;
  // /api/status отдаёт источник блоком source, а живой кадр — полями
  // sa/sb/sl. Без переноса 30-секундный снимок заменяет state.last и на один
  // живой кадр теряет sourceActiveBle: подпись «Регулятор (BLE)» мигает.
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
//  Страница «Главная» (ядро) — циферблат «Прибор».
//
//  Шкала SVG: дуга 270° (зазор внизу), штрихи каждый градус, крупные — каждые
//  пять. Поверх: активная дуга (минимум → текущая), полоса гистерезиса вокруг
//  уставки, маркер уставки. Центр — HTML-оверлей: крупная текущая температура
//  (читается с расстояния), действующая уставка, пламя при нагреве.
//  Геометрию рисует JS: так разметка index.html не тащит координаты, а пределы
//  шкалы можно перестроить по limits из /api/settings.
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

// ===========================================================================
//  UI 4.1 — «живой прибор»: цифры-барабаны и тёплая/холодная атмосфера.
// ===========================================================================
// Цифры не «прыгают», а прокручиваются как в одометре. Не-цифры (точка, «--»)
// остаются обычным текстом; колонки пересобираются только при смене шаблона.
function odoSet(el, text) {
  if (!el) return;
  const key = text.replace(/\d/g, '#');
  if (el._odoKey !== key) {
    el._odoKey = key;
    el.textContent = '';
    el._odoCols = [];
    if (/\d/.test(text)) {
      for (const ch of text) {
        if (/\d/.test(ch)) {
          const dg = document.createElement('span');
          dg.className = 'dg';
          const st = document.createElement('span');
          st.className = 'st';
          st.innerHTML = '<s>0</s><s>1</s><s>2</s><s>3</s><s>4</s><s>5</s><s>6</s><s>7</s><s>8</s><s>9</s>';
          dg.appendChild(st);
          el.appendChild(dg);
          el._odoCols.push(st);
        } else {
          el.appendChild(document.createTextNode(ch));
          el._odoCols.push(null);
        }
      }
      void el.offsetHeight; // зафиксировать нулевое положение: первый показ прокручивается
    } else {
      el.textContent = text;
    }
  }
  if (!el._odoCols) return;
  let i = 0;
  for (const ch of text) {
    const st = el._odoCols[i++];
    if (st) st.style.transform = `translateY(${-Number(ch)}em)`;
  }
}

// Фон плавно переходит от холодного к тёплому по реальной температуре
// (CSS читает --tmix: 0 = ≤14°, 1 = ≥26°).
let atmoMix = -1;
function paintAtmosphere(s) {
  const ok = s && s.temperatureValid && typeof s.temperature === 'number';
  const mix = ok ? Math.min(1, Math.max(0, (s.temperature - 14) / 12)) : 0.35;
  if (Math.abs(mix - atmoMix) < 0.01) return;
  atmoMix = mix;
  document.body.style.setProperty('--tmix', mix.toFixed(2));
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
            <div class="dial-ripple" data-role="ripple" aria-hidden="true"></div>
            <svg class="dial" viewBox="-12 -12 284 284" data-role="dial" role="img"
                 aria-label="Шкала температуры"></svg>
            <canvas class="dial-fx" data-role="fx" aria-hidden="true"></canvas>
            <div class="dial-center">
              <div class="dial-flame" data-role="flame">${icon('flame')}</div>
              <div class="dial-temp" aria-hidden="true">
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

          <div class="hero-eta tabular" data-role="eta"></div>

          <div class="hero-sched-banner" data-role="schedRow" hidden>
            <div class="hero-sched-content">
              <span class="hero-sched-ic" aria-hidden="true">${icon('schedule')}</span>
              <span class="hero-sched-text" data-role="schedSp"></span>
            </div>
            <a class="hero-sched-btn" href="#/schedule">Настроить</a>
          </div>

          <div class="hero-relay" data-role="relaybox">
            <span class="relay-state" data-role="relay">Состояние реле неизвестно</span>
            <span class="cycle tabular" data-role="cycle">—</span>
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

      <section class="card chart24" data-role="heatCard">
        <div class="card-header">
          <h2 class="card-title">${icon('flame')}<span>Температура и нагрев</span></h2>
          <span class="small tabular" data-role="heatSum"></span>
        </div>
        <div class="c24-legend" aria-hidden="true">
          <span><i class="lg t"></i>температура</span><span><i class="lg s"></i>уставка</span><span><i class="lg h"></i>нагрев</span>
        </div>
        <div class="c24-body" data-role="c24Body">
          <canvas data-role="c24" role="img" aria-label="График температуры, уставки и нагрева за последние часы"></canvas>
          <i class="c24-vline" data-role="c24Line" hidden></i>
          <i class="c24-now" data-role="c24Now" hidden></i>
          <div class="c24-tip" data-role="c24Tip" hidden></div>
          <div class="c24-empty" data-role="c24Empty">Загрузка графика…</div>
        </div>
      </section>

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
    this.dragPointer = null;

    this.q('spUp').addEventListener('click', () => this.stepSp(+0.5));
    this.q('spDown').addEventListener('click', () => this.stepSp(-0.5));
    this.bindDialDrag();
    this.fxInit();
    this.bindTilt();
    this.heatInit();
    this.updateSetpointControls();
  },

  unmount() {
    this.fxDestroy();
    this.heatDestroy();
    clearTimeout(this.spTimer);
    this.dragPointer = null;
    this.rootEl = null;
    this.dialRefs = null;
  },

  q(role) { return this.rootEl ? this.rootEl.querySelector(`[data-role="${role}"]`) : null; },

  canEditSetpoint() {
    return hasFreshState() && Number.isFinite(state.last?.setpoint) && !scheduleOverrides(state.last);
  },

  updateSetpointControls() {
    if (!this.rootEl) return;
    const locked = !this.canEditSetpoint();
    this.q('spUp').disabled = this.q('spDown').disabled = locked;
    this.q('dialCtl').classList.toggle('off', locked);
    this.q('dial').classList.toggle('locked', locked);
    if (!locked || this.spEdit === null) return;
    clearTimeout(this.spTimer);
    this.spEdit = null;
    const s = state.last;
    setText(this.q('target'), spTxt(activeSetpointOf(s) ?? s?.setpoint));
    if (s) this.paintDial(s, null);
  },

  previewSetpoint(value) {
    const lim = state.limits || { setpointMin: 10, setpointMax: 30 };
    const prevEdit = this.spEdit;
    this.spEdit = Math.min(lim.setpointMax, Math.max(lim.setpointMin, Math.round(value * 100) / 100));
    // Тактильный «щелчок» на каждом новом шаге (Android; iOS Safari игнорирует).
    if (prevEdit !== this.spEdit && navigator.vibrate) { try { navigator.vibrate(6); } catch (e) { } }
    setText(this.q('target'), spTxt(this.spEdit));
    this.paintDial(state.last, this.spEdit);
  },

  saveSetpoint(delay) {
    clearTimeout(this.spTimer);
    const val = this.spEdit;
    const root = this.rootEl;
    this.spTimer = setTimeout(async () => {
      if (this.spEdit !== val || !this.canEditSetpoint()) return;
      try {
        await putJSON('/api/settings', { setpoint: val });
        toast('Уставка: ' + spTxt(val), 'ok');
      } catch (e) {
        toast('Уставка не применена: ' + e.message, 'error');
        if (root === this.rootEl && this.spEdit === val && this.dragPointer === null) {
          this.spEdit = null;
          this.live(state.last);
        }
      }
    }, delay);
  },

  stepSp(delta) {
    if (!this.canEditSetpoint() || this.dragPointer !== null) return;
    this.previewSetpoint((this.spEdit ?? state.last.setpoint) + delta);
    this.saveSetpoint(600);
  },

  bindDialDrag() {
    const svg = this.q('dial');
    const wrap = this.q('dialwrap');
    const position = (ev) => {
      const p = new DOMPoint(ev.clientX, ev.clientY).matrixTransform(svg.getScreenCTM().inverse());
      return [p.x - DIAL.cx, p.y - DIAL.cy];
    };
    const valueAt = (x, y) => {
      const deg = Math.atan2(y, x) * 180 / Math.PI;
      let rel = (deg - DIAL.a0 + 720) % 360;
      if (rel > DIAL.sweep) rel = rel > (DIAL.sweep + 360) / 2 ? 0 : DIAL.sweep;
      return Math.round((DIAL.vmin + rel / DIAL.sweep * (DIAL.vmax - DIAL.vmin)) * 2) / 2;
    };

    svg.addEventListener('pointerdown', (ev) => {
      if (ev.button !== 0 || this.dragPointer !== null || !this.canEditSetpoint()) return;
      const [x, y] = position(ev);
      if (Math.abs(Math.hypot(x, y) - DIAL.r) > 24) return;
      clearTimeout(this.spTimer);
      this.tiltReset();
      this.dragPointer = ev.pointerId;
      svg.setPointerCapture(ev.pointerId);
      svg.classList.add('dragging');
      wrap.classList.add('is-dragging');
      this.previewSetpoint(valueAt(x, y));
    });
    svg.addEventListener('pointermove', (ev) => {
      if (ev.pointerId !== this.dragPointer || !this.canEditSetpoint()) return;
      const [x, y] = position(ev);
      if (Math.hypot(x, y) < DIAL.r / 2) return;
      this.previewSetpoint(valueAt(x, y));
    });
    const endDrag = (ev) => {
      if (ev.pointerId !== this.dragPointer) return;
      this.dragPointer = null;
      svg.classList.remove('dragging');
      wrap.classList.remove('is-dragging');
      if (ev.type === 'pointerup' && this.spEdit !== null && this.canEditSetpoint()) {
        this.saveSetpoint(0);
      } else {
        this.spEdit = null;
        if (state.last) this.live(state.last);
      }
    };
    for (const event of ['pointerup', 'pointercancel', 'lostpointercapture']) {
      svg.addEventListener(event, endDrag);
    }

    // Обычная прокрутка над шкалой не должна менять уставку.
    svg.addEventListener('wheel', (ev) => {
      const delta = ev.deltaY || ev.deltaX;
      if (!ev.shiftKey || ev.ctrlKey || !delta || !this.canEditSetpoint()) return;
      ev.preventDefault();
      this.stepSp(delta < 0 ? 0.5 : -0.5);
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
        tk.el.classList.toggle('lit', hasFreshState() && s.relay === true && t !== null && tk.v <= t);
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

    const svg = this.q('dial');
    if (svg) {
      const tTxt = t === null ? 'нет данных' : t.toFixed(2) + ' градусов';
      const sTxt = sp === null ? '' : `, уставка ${sp.toFixed(2)} градусов`;
      svg.setAttribute('aria-label', `Температура ${tTxt}${sTxt}`);
    }
  },

  // ------------------------------------------------------------------------
  //  UI 4.1: искры вдоль дуги, «зажигание», прогноз, тепловая лента, наклон.
  //  Всё необязательное: при ошибке canvas/сети остальной интерфейс работает.
  // ------------------------------------------------------------------------
  fxInit() {
    const cv = this.q('fx');
    const g = cv && cv.getContext ? cv.getContext('2d') : null;
    this.fxS = {
      cv, g, P: [], raf: 0, last: 0, S: 0, dpr: 1, prevRelay: undefined,
      rm: !!(window.matchMedia && window.matchMedia('(prefers-reduced-motion: reduce)').matches),
    };
    if (!g) return;
    this.fxResize = () => this.fxSize();
    window.addEventListener('resize', this.fxResize);
    this.fxSize();
  },
  fxDestroy() {
    const F = this.fxS;
    if (F && F.raf) cancelAnimationFrame(F.raf);
    if (this.fxResize) window.removeEventListener('resize', this.fxResize);
    this.fxS = null; this.fxResize = null; this.etaBuf = null;
  },
  fxSize() {
    const F = this.fxS, w = this.q('dialwrap');
    if (!F || !F.g || !w) return;
    F.S = w.clientWidth;
    F.dpr = Math.min(2, window.devicePixelRatio || 1);
    const px = Math.max(1, Math.round(F.S * 1.3 * F.dpr));
    F.cv.width = px; F.cv.height = px;
  },
  fxSpawn(n) {
    const F = this.fxS, s = state.last;
    if (!F || !F.g || F.rm || !F.S || !s || !s.temperatureValid || typeof s.temperature !== 'number') return;
    const a1 = dialAngle(s.temperature), k = F.S / 284, o = F.S * 0.15, sc = F.S / 310;
    for (let i = 0; i < n && F.P.length < 80; i++) {
      const a = DIAL.a0 + Math.random() * Math.max(1, a1 - DIAL.a0);
      const [x, y] = dialPolar(DIAL.r + (Math.random() - 0.5) * 6, a);
      const rad = a * Math.PI / 180;
      F.P.push({
        x: o + (x + 12) * k, y: o + (y + 12) * k,
        vx: (Math.cos(rad) * (0.15 + Math.random() * 0.5) + (Math.random() - 0.5) * 0.3) * sc,
        vy: (Math.sin(rad) * (0.1 + Math.random() * 0.3) - (0.35 + Math.random() * 0.9)) * sc,
        l: 1, d: 0.01 + Math.random() * 0.018, r: (0.6 + Math.random() * 1.3) * 3.2 * sc,
        h: 14 + Math.random() * 30,
      });
    }
    this.fxKick();
  },
  fxKick() {
    const F = this.fxS;
    if (F && F.g && !F.raf) { F.last = 0; F.raf = requestAnimationFrame((t) => this.fxFrame(t)); }
  },
  fxFrame(now) {
    const F = this.fxS;
    if (!F) return;
    F.raf = 0;
    const dt = Math.min(2.5, F.last ? (now - F.last) / 16.7 : 1);
    F.last = now;
    const s = state.last;
    const heating = hasFreshState() && !!s && s.relay === true;
    if (heating && !F.rm && Math.random() < 0.9 * dt) this.fxSpawn(1);
    const g = F.g, W = F.S * 1.3, light = effectiveTheme() === 'light';
    g.setTransform(F.dpr, 0, 0, F.dpr, 0, 0);
    g.clearRect(0, 0, W, W);
    g.globalCompositeOperation = light ? 'source-over' : 'lighter';
    for (let i = F.P.length - 1; i >= 0; i--) {
      const p = F.P[i];
      p.x += p.vx * dt; p.y += p.vy * dt; p.vy -= 0.004 * dt; p.l -= p.d * dt;
      if (p.l <= 0) { F.P.splice(i, 1); continue; }
      const gr = g.createRadialGradient(p.x, p.y, 0, p.x, p.y, p.r);
      gr.addColorStop(0, `hsla(${p.h | 0},100%,${light ? 50 : 62}%,${(p.l * (light ? 0.55 : 0.8)).toFixed(2)})`);
      gr.addColorStop(1, `hsla(${p.h | 0},100%,50%,0)`);
      g.fillStyle = gr;
      g.beginPath(); g.arc(p.x, p.y, p.r, 0, 6.283); g.fill();
    }
    // Цикл живёт, только пока есть что рисовать: в простое CPU и батарея не тратятся.
    if ((F.P.length || heating) && !F.raf) F.raf = requestAnimationFrame((t) => this.fxFrame(t));
  },
  fxSync(s) {
    const F = this.fxS;
    if (!F) return;
    const cur = (hasFreshState() && typeof s.relay === 'boolean') ? s.relay : undefined;
    // «Зажигание» — только на реальном переходе OFF → ON, не при открытии страницы.
    if (F.prevRelay === false && cur === true) this.ignite();
    F.prevRelay = cur;
    if (cur === true) this.fxKick();
    this.etaSync(s, cur);
    const dot = this.q('c24Now');
    if (dot) dot.classList.toggle('hot', cur === true);
  },
  ignite() {
    const r = this.q('ripple');
    if (r) { r.classList.remove('go'); void r.offsetWidth; r.classList.add('go'); }
    this.fxSpawn(46);
  },

  // Прогноз «до уставки»: наклон температуры за последние минуты нагрева
  // (линейная регрессия). Считается на клиенте, прошивка не меняется.
  etaSync(s, on) {
    const el = this.q('eta');
    if (!el) return;
    const tOk = s.temperatureValid && typeof s.temperature === 'number';
    let html = '';
    if (on === true && tOk) {
      const now = Date.now();
      const b = this.etaBuf || (this.etaBuf = []);
      if (!b.length || now - b[b.length - 1][0] >= 5000) b.push([now, s.temperature]);
      while (b.length && now - b[0][0] > 360000) b.shift();
      const sp = activeSetpointOf(s) ?? s.setpoint;
      if (b.length >= 4 && b[b.length - 1][0] - b[0][0] >= 90000
          && typeof sp === 'number' && sp - s.temperature > 0.05) {
        const n = b.length, x0 = b[0][0];
        let sx = 0, sy = 0, sxx = 0, sxy = 0;
        for (const [x, y] of b) { const xs = (x - x0) / 1000; sx += xs; sy += y; sxx += xs * xs; sxy += xs * y; }
        const den = n * sxx - sx * sx;
        const slope = den > 0 ? (n * sxy - sx * sy) / den : 0; // °C/с
        if (slope > 0.0004) {
          const m = Math.round((sp - s.temperature) / slope / 60);
          if (m >= 1 && m <= 600) {
            html = 'до уставки ≈ <b>' + (m < 60 ? m + ' мин' : Math.floor(m / 60) + ' ч ' + (m % 60) + ' мин') + '</b>';
          }
        }
      }
    } else {
      this.etaBuf = [];
    }
    if (el._v !== html) { el._v = html; el.innerHTML = html; }
  },

  // График за 24 часа: температура, уставка и нагрев. Источник — тот же /api/graph,
  // что и у страницы «График» (до 288 точек, шаг 5 мин). Рисуется на canvas и
  // растягивается по высоте окна; при пропусках данных линия рвётся, а не врёт.
  heatInit() {
    this.c24 = { P: null, interval: 300, tEnd: 0, tStart: 0, e0: 0, off: 0, hasClock: false, geo: null };
    const body = this.q('c24Body');
    if (!body) return;
    if (typeof ResizeObserver === 'function') {
      this.c24RO = new ResizeObserver(() => this.c24Draw());
      this.c24RO.observe(body);
    }
    if (typeof MutationObserver === 'function') {
      this.c24MO = new MutationObserver(() => this.c24Draw());
      this.c24MO.observe(document.documentElement, { attributes: true, attributeFilter: ['data-theme', 'class'] });
    }
    body.addEventListener('pointermove', (e) => this.c24Hover(e));
    body.addEventListener('pointerleave', () => this.c24Hover(null));
    this.heatTO = setTimeout(() => this.heatLoad(), 900);
  },
  heatDestroy() {
    clearTimeout(this.heatTO); this.heatTO = null;
    if (this.c24RO) { this.c24RO.disconnect(); this.c24RO = null; }
    if (this.c24MO) { this.c24MO.disconnect(); this.c24MO = null; }
    this.c24 = null;
  },
  async heatLoad() {
    const root = this.rootEl;
    try {
      const g = await getJSON('/api/graph');
      if (root !== this.rootEl) return;
      this.heatPaint(g.points || [], g.intervalSec || 300);
    } catch (e) {
      if (root === this.rootEl && !(this.c24 && this.c24.P)) setText(this.q('c24Empty'), 'График сейчас недоступен');
    }
    if (root === this.rootEl) this.heatTO = setTimeout(() => this.heatLoad(), 300000);
  },
  heatPaint(pts, interval) {
    const D = this.c24;
    if (!D) return;
    let i0 = 0; // после переполнения uptime берём только последний монотонный отрезок
    for (let i = 1; i < pts.length; i++) if (pts[i][0] < pts[i - 1][0]) i0 = i;
    pts = pts.slice(i0);
    const P = [];
    let onN = 0;
    for (const p of pts) {
      if (p[5] === 2) continue;
      const t = p[1] > -1000 ? p[1] : (p[2] > -1000 ? p[2] : NaN);
      P.push({ u: p[0], t: t / 100, sp: p[3] > -1000 ? p[3] / 100 : NaN, r: !!p[4] });
      if (p[4]) onN++;
    }
    if (P.length < 2) { setText(this.q('c24Empty'), 'Данные накапливаются — график появится через несколько минут'); return; }
    const tEnd = P[P.length - 1].u;
    const span = Math.min(86400, Math.max(1800, tEnd - P[0].u));
    D.P = P; D.interval = interval; D.tEnd = tEnd; D.tStart = tEnd - span;
    // Подписи оси — по часам устройства, если время известно и график свежий.
    const up = (state.last && state.last.system) ? state.last.system.uptimeSeconds : NaN;
    D.hasClock = !!(state.clock.valid && state.clock.epoch && Number.isFinite(up) && up >= tEnd && up - tEnd < 3600);
    D.e0 = D.hasClock ? state.clock.epoch - (up - tEnd) : 0;
    D.off = state.clock.offsetMin * 60;
    const hrs = span / 3600;
    const range = span >= 85000 ? '24 ч' : (hrs >= 1.5 ? Math.round(hrs) + ' ч' : Math.max(1, Math.round(span / 60)) + ' мин');
    setText(this.q('heatSum'), range + ' · ' + (onN * interval / 3600).toFixed(1).replace('.', ',') + ' ч нагрева');
    const em = this.q('c24Empty');
    if (em) em.hidden = true;
    this.c24Draw();
  },
  c24Draw() {
    const D = this.c24, cv = this.q('c24'), body = this.q('c24Body');
    if (!D || !D.P || !cv || !body) return;
    const W = body.clientWidth, H = body.clientHeight;
    if (W < 80 || H < 80) return;
    const dpr = Math.min(2, window.devicePixelRatio || 1);
    if (cv.width !== Math.round(W * dpr) || cv.height !== Math.round(H * dpr)) {
      cv.width = Math.round(W * dpr); cv.height = Math.round(H * dpr);
    }
    const g = cv.getContext('2d');
    if (!g) return;
    g.setTransform(dpr, 0, 0, dpr, 0, 0);
    g.clearRect(0, 0, W, H);
    const cs = getComputedStyle(document.documentElement);
    const C = (n) => cs.getPropertyValue(n).trim() || '#888';
    const cHeat = C('--heat'), cCold = C('--cold'), cAcc = C('--accent'), cGrid = C('--line-strong'), cTxt = C('--muted');
    const font = '11px ' + (getComputedStyle(document.body).fontFamily || 'sans-serif');

    const padL = 38, padR = 12, padT = 12, padB = 26;
    const pw = W - padL - padR, ph = H - padT - padB;
    const P = D.P, xs = D.tStart, xe = D.tEnd, iv = D.interval;
    let lo = Infinity, hi = -Infinity;
    for (const p of P) {
      if (p.u < xs) continue;
      if (Number.isFinite(p.t)) { lo = Math.min(lo, p.t); hi = Math.max(hi, p.t); }
      if (Number.isFinite(p.sp)) { lo = Math.min(lo, p.sp); hi = Math.max(hi, p.sp); }
    }
    if (!Number.isFinite(lo)) return;
    let step = 0.5;
    for (const s of [0.5, 1, 2, 5, 10]) { step = s; if ((hi - lo + 0.6) / s <= Math.max(3, ph / 55)) break; }
    const ymin = Math.floor((lo - 0.2) / step) * step;
    const ymax = Math.max(ymin + step * 2, Math.ceil((hi + 0.2) / step) * step);
    const X = (u) => padL + (u - xs) / (xe - xs) * pw;
    const Y = (v) => padT + (1 - (v - ymin) / (ymax - ymin)) * ph;
    D.geo = { W, H, padL, padR, padT, ph, pw, xs, xe };

    // Сетка и подписи температуры
    g.font = font; g.textBaseline = 'middle'; g.textAlign = 'right';
    g.lineWidth = 1;
    for (let v = ymin; v <= ymax + 1e-6; v += step) {
      const y = Math.round(Y(v)) + 0.5;
      g.globalAlpha = 0.55; g.strokeStyle = cGrid;
      g.beginPath(); g.moveTo(padL, y); g.lineTo(W - padR, y); g.stroke();
      g.globalAlpha = 1; g.fillStyle = cTxt;
      g.fillText(v.toFixed(step < 1 ? 1 : 0) + '°', padL - 8, y);
    }

    // Подписи времени
    const span = xe - xs, p2 = (n) => String(n).padStart(2, '0');
    const maxTicks = Math.max(3, Math.floor(pw / 82));
    let xstep = 900;
    for (const s of [900, 1800, 3600, 7200, 10800, 14400, 21600, 43200]) { xstep = s; if (span / s <= maxTicks) break; }
    const ticks = [];
    if (D.hasClock) {
      const base = D.e0 + D.off; // местное время (сек) на правом краю
      for (let loc = Math.ceil((base - span) / xstep) * xstep; loc <= base; loc += xstep) {
        const d = new Date(loc * 1000);
        ticks.push({ u: xe - (base - loc), s: p2(d.getUTCHours()) + ':' + p2(d.getUTCMinutes()) });
      }
    } else {
      for (let k = 0; k * xstep <= span; k++) {
        ticks.push({ u: xe - k * xstep, s: k === 0 ? 'сейчас' : '−' + (xstep >= 3600 ? (k * xstep / 3600) + ' ч' : (k * xstep / 60) + ' мин') });
      }
    }
    g.textAlign = 'center'; g.textBaseline = 'alphabetic';
    let lastLabelX = -1e9;
    for (const t of ticks) {
      const x = X(t.u);
      if (x < padL || x > W - padR + 1) continue;
      g.globalAlpha = 0.3; g.strokeStyle = cGrid;
      g.beginPath(); g.moveTo(Math.round(x) + 0.5, padT); g.lineTo(Math.round(x) + 0.5, padT + ph); g.stroke();
      if (x - lastLabelX >= 52) { g.globalAlpha = 1; g.fillStyle = cTxt; g.fillText(t.s, Math.min(Math.max(x, padL + 14), W - padR - 14), H - 7); lastLabelX = x; }
    }
    g.globalAlpha = 1;

    // Нагрев: полосы на всю высоту + светящаяся дорожка у оси
    const runs = [];
    let ra = null, rb = null;
    const flush = () => { if (ra !== null) runs.push([Math.max(xs, ra - iv / 2), Math.min(xe, rb + iv / 2)]); ra = rb = null; };
    for (const p of P) {
      if (p.r && ra !== null && p.u - rb <= iv * 1.5) rb = p.u;
      else { flush(); if (p.r) { ra = rb = p.u; } }
    }
    flush();
    g.fillStyle = cHeat;
    for (const [a0, b0] of runs) { g.globalAlpha = 0.1; g.fillRect(X(a0), padT, Math.max(1, X(b0) - X(a0)), ph); }
    g.save(); g.shadowColor = cHeat; g.shadowBlur = 8; g.globalAlpha = 0.95;
    for (const [a0, b0] of runs) g.fillRect(X(a0), padT + ph - 4, Math.max(2, X(b0) - X(a0)), 4);
    g.restore(); g.globalAlpha = 1;

    // Температура: плавная кривая с градиентом холод → тепло
    const segs = []; let cur = [];
    for (const p of P) {
      if (!Number.isFinite(p.t)) { if (cur.length) segs.push(cur); cur = []; continue; }
      if (cur.length && p.u - cur[cur.length - 1].u > iv * 3) { segs.push(cur); cur = []; }
      cur.push(p);
    }
    if (cur.length) segs.push(cur);
    const grad = g.createLinearGradient(0, padT + ph, 0, padT);
    grad.addColorStop(0, cCold); grad.addColorStop(0.5, cAcc); grad.addColorStop(1, cHeat);
    const trace = (s) => {
      g.moveTo(X(s[0].u), Y(s[0].t));
      for (let i = 1; i < s.length - 1; i++) {
        g.quadraticCurveTo(X(s[i].u), Y(s[i].t), (X(s[i].u) + X(s[i + 1].u)) / 2, (Y(s[i].t) + Y(s[i + 1].t)) / 2);
      }
      if (s.length > 1) g.lineTo(X(s[s.length - 1].u), Y(s[s.length - 1].t));
    };
    g.fillStyle = grad; g.globalAlpha = 0.14;
    for (const s of segs) {
      if (s.length < 2) continue;
      g.beginPath(); trace(s);
      g.lineTo(X(s[s.length - 1].u), padT + ph); g.lineTo(X(s[0].u), padT + ph); g.closePath(); g.fill();
    }
    g.globalAlpha = 1; g.strokeStyle = grad; g.lineWidth = 2.4; g.lineJoin = 'round'; g.lineCap = 'round';
    for (const s of segs) { if (s.length < 2) continue; g.beginPath(); trace(s); g.stroke(); }

    // Уставка: ступенчатая пунктирная линия
    g.save(); g.setLineDash([5, 4]); g.strokeStyle = cAcc; g.lineWidth = 1.5; g.globalAlpha = 0.9; g.lineJoin = 'miter';
    g.beginPath();
    let on = false, py = 0;
    for (let i = 0; i < P.length; i++) {
      const p = P[i];
      if (!Number.isFinite(p.sp)) { on = false; continue; }
      if (i && p.u - P[i - 1].u > iv * 3) on = false;
      const x = X(p.u), y = Y(p.sp);
      if (!on) { g.moveTo(x, y); on = true; } else { g.lineTo(x, py); g.lineTo(x, y); }
      py = y;
    }
    g.stroke(); g.restore();

    // Маркер «сейчас» на конце кривой
    const dot = this.q('c24Now');
    let last = null;
    for (let i = P.length - 1; i >= 0; i--) if (Number.isFinite(P[i].t)) { last = P[i]; break; }
    if (dot && last) {
      dot.style.left = X(last.u) + 'px'; dot.style.top = Y(last.t) + 'px'; dot.hidden = false;
      dot.classList.toggle('hot', hasFreshState() && !!state.last && state.last.relay === true);
    }
  },
  c24Hover(e) {
    const D = this.c24, line = this.q('c24Line'), tip = this.q('c24Tip'), body = this.q('c24Body');
    if (!D || !D.geo || !line || !tip || !body) return;
    const hide = () => { line.hidden = true; tip.hidden = true; };
    if (!e) { hide(); return; }
    const G = D.geo, px = e.clientX - body.getBoundingClientRect().left;
    if (px < G.padL || px > G.W - G.padR) { hide(); return; }
    const u = G.xs + (px - G.padL) / G.pw * (G.xe - G.xs);
    let best = null, bd = Infinity;
    for (const p of D.P) { const d = Math.abs(p.u - u); if (d < bd) { bd = d; best = p; } }
    if (!best || bd > D.interval * 1.5 || best.u < G.xs - D.interval) { hide(); return; }
    const x = G.padL + (best.u - G.xs) / (G.xe - G.xs) * G.pw;
    const p2 = (n) => String(n).padStart(2, '0');
    let when;
    if (D.hasClock) {
      const d = new Date((D.e0 + D.off - (D.tEnd - best.u)) * 1000);
      when = p2(d.getUTCHours()) + ':' + p2(d.getUTCMinutes());
    } else {
      const m = Math.round((D.tEnd - best.u) / 60);
      when = m <= 0 ? 'сейчас' : (m < 90 ? m + ' мин назад' : (m / 60).toFixed(1).replace('.', ',') + ' ч назад');
    }
    const f = (v) => (Number.isFinite(v) ? v.toFixed(2) + '°' : '—');
    tip.innerHTML = `<b>${when}</b><span>${f(best.t)}</span><span>уставка ${f(best.sp)}</span>`
      + `<span class="${best.r ? 'hot' : ''}">${best.r ? 'нагрев' : 'пауза'}</span>`;
    line.style.left = x + 'px'; line.hidden = false; tip.hidden = false;
    const tw = tip.offsetWidth;
    tip.style.left = Math.max(4, Math.min(x + 12 > G.W - tw - 4 ? x - tw - 12 : x + 12, G.W - tw - 4)) + 'px';
  },

  // Лёгкий 3D-наклон и блик под курсором (только мышь; на тач не включается).
  bindTilt() {
    const w = this.q('dialwrap');
    if (!w || (this.fxS && this.fxS.rm)) return;
    const bz = w.querySelector('.dial-bezel');
    let rect = null;
    w.addEventListener('pointerenter', (e) => { if (e.pointerType === 'mouse') rect = w.getBoundingClientRect(); });
    w.addEventListener('pointermove', (e) => {
      if (e.pointerType !== 'mouse' || this.dragPointer !== null || !rect) return;
      const x = (e.clientX - rect.left) / rect.width * 2 - 1;
      const y = (e.clientY - rect.top) / rect.height * 2 - 1;
      w.style.transform = `perspective(900px) rotateX(${(-y * 5).toFixed(2)}deg) rotateY(${(x * 5).toFixed(2)}deg)`;
      if (bz) { bz.style.setProperty('--mx', (50 + x * 38).toFixed(0) + '%'); bz.style.setProperty('--my', (50 + y * 38).toFixed(0) + '%'); }
    });
    w.addEventListener('pointerleave', () => { rect = null; if (this.dragPointer === null) w.style.transform = ''; });
  },
  // Перед перетаскиванием ручки наклон снимается мгновенно: координаты считаются по плоскому SVG.
  tiltReset() {
    const w = this.q('dialwrap');
    if (!w) return;
    w.style.transition = 'none';
    w.style.transform = '';
    requestAnimationFrame(() => { w.style.transition = ''; });
  },

  live(s) {
    if (!this.rootEl) return;
    const q = (r) => this.q(r);

    if (s.temperatureValid && typeof s.temperature === 'number') {
      const parts = s.temperature.toFixed(2).split('.');
      odoSet(q('tempInt'), parts[0]);
      odoSet(q('tempFrac'), '.' + parts[1]);
    } else {
      odoSet(q('tempInt'), '--');
      odoSet(q('tempFrac'), '.--');
    }

    if (this.dragPointer === null && this.spEdit === s.setpoint) this.spEdit = null;
    const active = activeSetpointOf(s);
    const shownSp = (this.spEdit !== null) ? this.spEdit
      : (active === null ? s.setpoint : active);
    setText(q('target'), (typeof shownSp === 'number' ? shownSp.toFixed(2) : '--.--') + '°');

    const overrides = scheduleOverrides(s);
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

    updateRelayDisplay();
    this.fxSync(s);

    const filtOk = s.temperatureValid && !bleActiveOf(s) && !s.skipFilters;
    setText(q('meta'),
      `сглаженная ${filtOk && Number.isFinite(s.filteredTemperature) ? s.filteredTemperature.toFixed(2) : '--.--'}°`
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
  // В оболочке тема — одна настройка (Настройки приложения). Кнопка в топбаре
  // писала бы в тот же localStorage['th.theme'] и конфликтовала с ней, поэтому
  // в режиме приложения её убираем. В браузере всё как было.
  if (tb) { if (nativeHost()) tb.remove(); else tb.addEventListener('click', cycleTheme); }
  const unlock = $('btnOtaUnlock');
  if (unlock) unlock.addEventListener('click', async () => {
    try { await post('/api/update/confirm'); toast('Блокировка снята, отопление под управлением', 'ok'); }
    catch (e) { toast('Ошибка: ' + e.message, 'error'); }
  });

  window.addEventListener('hashchange', onHashChange);
  navigate(currentRoute(), true);

  refreshStatus();
  // Границы уставки для шагеров главной (нужны один раз за сессию).
  getJSON('/api/settings').then((s) => { state.limits = s.limits || null; }).catch(() => { });
  connectWS();
  setTimeout(() => {
    if (!state.ws || state.ws.readyState !== WebSocket.OPEN) { startPolling(); applyLink(); scheduleReconnect(); }
  }, 6000);

  // Снимок раз в 30 с: поля, которых нет в живом кадре (сеть, часы, диагностика).
  setInterval(() => {
    // [BUG-064] Во время сессии OTA — тишина: опрос встанет в очередь за
    // телом загрузки, а переподключение гоняло бы WS-рукопожатия посреди
    // приёма. См. ws.onclose.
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

// Публичный API для страниц-модулей.
const TH = {
  UI_VERSION, state, pages, register, toast, askConfirm, askToken,
  getToken, setToken, authHeaders, getJSON, putJSON, post, fetchAuth, openHtmlModal,
  refreshStatus, bleActiveOf, hasFreshState,
  activeSetpointOf, nextPointMinute, scheduleOverrides, minStr, parseMinStr, offsetStr,
  fmtDur, fmtMin, fmtUptime, dateStr, timeStr, dateTimeStr, esc, icon, setText,
  // Оболочка пишет th.theme через evaluateJavascript и зовёт applyTheme(),
  // чтобы вслед за localStorage обновились #themeColor и подпись кнопки —
  // без этого status-бар и топбар остались бы от старой темы.
  applyTheme,
  CLOCK_SOURCE_NAME, SCHED_STATE_TEXT, SCHED_STATE_SHORT,
  toastLevels: TOAST_TTL,
};
window.TH = TH;

document.addEventListener('DOMContentLoaded', init);
