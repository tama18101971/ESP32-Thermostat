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

const UI_VERSION = '4.0.0';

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
// токеном; тело (FormData) при повторе переиспользуется — его можно
// передать повторно.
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
// [L-04] ОДИН ЗАПРОС ЗА РАЗ. Причина — не стиль, а предел платформы
// (ESP8266; на ESP32 data32/app.js очереди нет — там стек параллелен).
//
// Замер на стенде 11.10.2026 (ESP8266, 192.0.2.109): один GET /api/status
// за раз отдавался 10 раз из 10 целиком, куча держалась 6.0–7.5 КБ. Шесть
// одновременных запросов — ровно столько открывает браузер при обновлении
// страницы (статика + /api/*) — обрывали его на 50–2999 байтах из 3153:
// парные TCP-соединения удерживают буферы lwIP, куча уходит за пол
// TH_HTTP_STREAM_HEAP_FLOOR (3072 Б), и [AUD-030] рвёт поток на середине.
// Браузер получает заголовки 200 с недописанным chunked-телом и считает
// ответ успешным — данные просто не появляются, а кода ошибки нет.
//
// Поэтому все обращения к устройству выстроены в цепочку: следующий fetch
// уходит только после того, как предыдущий полностью завершился. Так
// одновременно открыт РОВНО один интерфейсный запрос, и куча остаётся
// высокой. Цена — запросы идут последовательно, а не толпой; для READ API
// это правильно: они мелкие, а устройство всё равно отвечает по одному.
//
// Исключение — OTA-загрузка (POST /api/update в openHtmlModal): она идёт
// напрямую, мимо очереди. Помещать тело 2 МБ в _reqChain значило бы держать
// очередь весь приём; вместо этого сессия OTA (state.otaBusy) глушит опросы,
// и очередь на время загрузки просто пуста.
//
// Ошибка следующего запроса не блокирует очередь: _reqChain гасится
// через catch, иначе один сорванный fetch остановил бы все остальные.
let _reqChain = Promise.resolve();
function enqueueReq(fn) {
  const run = _reqChain.then(fn, fn);
  _reqChain = run.then(() => { }, () => { });
  return run;
}
async function getJSON(url, timeoutMs = 12000) {
  return enqueueReq(async () => {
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
  });
}
async function errorDetail(r) {
  try {
    const b = await r.json();
    return b && typeof b.error === 'string' && b.error ? `, ${b.error}` : '';
  } catch (e) { return ''; }
}
async function putJSON(url, body, prompted) {
  // [L-04] Запись тоже через очередь, см. getJSON(): параллельный PUT с
  // читающим потоком — это то же лишнее соединение, из-за которого куча
  // уходит за пол и поток рвётся на середине.
  return enqueueReq(async () => {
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
  });
}
async function post(url, prompted) {
  // [L-04] То же правило, что и у putJSON(): одно обращение за раз.
  return enqueueReq(async () => {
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
  });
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
      const fd = new FormData();
      fd.append('firmware', input.files[0]);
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
            r = await fetchAuth(target, { method: 'POST', headers: authHeaders(), body: fd });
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
const THEME_COLORS = { dark: '#10141b', light: '#eef1f5' };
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
    btn.innerHTML = `<svg aria-hidden="true"><use href="#ic-${eff === 'dark' ? 'moon' : 'sun'}"></use></svg>`;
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

// [L-03] Загрузка страниц-модулей ОДНИМ файлом (ESP8266-адаптация; на ESP32
// data32/app.js грузит модули по одному — там стек параллелен).
//
// Платформа принимает ОДНО соединение за раз, а очередь lwIP вмещает 5
// SYN'ов. Шесть отдельных модулей + index.html + style.css + app.js — это
// девять одновременных запросов: седьмой и следующие в порт не доходят
// вовсе, и раздел интерфейса остаётся нерабочим. Поэтому все страницы лежат
// в одном /pages.js (?v= = UI_VERSION → immutable-кэш; serveFile выдаёт
// долгий кэш для версионных URL), который СОБИРАЕТСЯ ПРИ СБОРКЕ из модулей
// data32/ скриптом scripts/gzip_data.py — раздел грузится за одно соединение.
//
// Незагруженная страница — по-прежнему возможная ситуация, только причина
// у неё теперь одна: /pages.js не дошёл. «Обновить страницу» перезагрузит
// его целиком.
const modulesLoaded = {};
const modulePromises = {};
function loadModule(name) {
  if (modulesLoaded[name]) return Promise.resolve();
  if (modulePromises[name]) return modulePromises[name];
  modulePromises[name] = new Promise((resolve, reject) => {
    const finish = () => {
      if (pages[name]) { modulesLoaded[name] = true; resolve(); }
      else {
        modulePromises[name] = null;
        reject(new Error(`страница «${name}» не зарегистрировалась (pages.js устарел?)`));
      }
    };
    if (modulesLoaded.pages) { finish(); return; }

    // [L-03] Повтор до трёх раз с растущей паузой. Устройство отвечает на
    // одно соединение за раз, и пока идёт ответ на /api/status или на
    // предыдущий файл, наш запрос стоит в очереди lwIP. Отказ здесь означает
    // «не успели ответить», а не «файла нет». Без повтора один сбой очереди
    // убивал раздел экраном «Раздел недоступен», хотя файл на месте.
    // [BUG-064] Пауза 1.5/3 с, а не 0.5/1 с: замер 14.10 (COM10) — на
    // проваленной куче каждый повтор это новый поток через единственный
    // слот, и частые попытки сами держат кучу в провале (три запроса
    // /pages.js за 3 секунды, каждый срыв на «heap critical»). Разреженные
    // попытки успевают на восстановленной куче.
    let tries = 0;
    const attempt = () => {
      tries++;
      const s = document.createElement('script');
      s.src = `/pages.js?v=${UI_VERSION}`;
      s.async = true;
      s.onload = () => { modulesLoaded.pages = true; finish(); };
      s.onerror = () => {
        s.remove();
        if (tries >= 3) {
          modulePromises[name] = null;
          reject(new Error(
            `не удалось загрузить /pages.js — вероятно, образ файловой системы `
            + `устройства старше этого UI. Обновите LittleFS (pio run -t uploadfs).`));
          return;
        }
        setTimeout(attempt, 1500 * tries);
      };
      document.head.appendChild(s);
    };
    attempt();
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
  if (dial) dial.classList.toggle('heating', on);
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
    temperatureValid: d.tv ?? (d.s0 || d.s1),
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
    state.clock.offsetMin = s.clock.utcOffsetMin || state.clock.offsetMin;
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
function applySnapshot(s) { state.lastStateMs = Date.now(); state.httpAlive = true; state.last = s; onState(); applyLink(); }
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
  mk('stop', { offset: '55%', 'class': 'ga-mid' }, grad);
  mk('stop', { offset: '100%', 'class': 'ga-heat' }, grad);
  // Цвета остановок — из CSS-переменных, иначе тёмная/светлая темы разошлись
  // бы с палитрой (SVG-атрибуты не читают var(), читают CSS-классы).
  const st = document.createElement('style');
  st.textContent = '.ga-cold{stop-color:var(--cold)}.ga-mid{stop-color:var(--setp)}.ga-heat{stop-color:var(--heat)}';
  svg.appendChild(st);

  // Аура нагрева: широкая размытая дуга ПОД треком, видна только при .heating.
  const aura = mk('path', { 'class': 'dial-aura', d: dialArc(DIAL.r, DIAL.a0, DIAL.a0 + DIAL.sweep) });

  // Тонкое свечение-кольцо за треком (постоянное, тонирует при нагреве).
  mk('path', { 'class': 'dial-glow-ring', d: dialArc(DIAL.r, DIAL.a0, DIAL.a0 + DIAL.sweep) });

  // Неподвижная шкала: трек + штрихи.
  mk('path', { 'class': 'dial-track', d: dialArc(DIAL.r, DIAL.a0, DIAL.a0 + DIAL.sweep) });
  const ticks = mk('g', { 'class': 'dial-ticks' });
  for (let v = DIAL.vmin; v <= DIAL.vmax; v += 1) {
    const a = dialAngle(v);
    const major = (v % 5 === 0);
    const [x0, y0] = dialPolar(major ? 79 : 87, a);
    const [x1, y1] = dialPolar(96, a);
    mk('line', { x1: x0, y1: y0, x2: x1, y2: y1, 'class': major ? 'major' : '' }, ticks);
  }

  // Подписи каждые 5° — снаружи шкалы.
  const labels = mk('g', { 'class': 'dial-nums' });
  const stl = document.createElement('style');
  stl.textContent = '.dial-nums text{fill:var(--muted);font:600 11px var(--font);text-anchor:middle}';
  svg.appendChild(stl);
  for (const v of [10, 15, 20, 25, 30]) {
    const [x, y] = dialPolar(120, dialAngle(v));
    const t = mk('text', { x: x, y: y + 4 }, labels);
    t.textContent = String(v) + '°';
  }

  return {
    hyst: mk('path', { 'class': 'dial-hyst', d: '', style: 'display:none' }),
    active: mk('path', { 'class': 'dial-active', d: '', style: 'display:none' }),
    sp: mk('g', { 'class': 'dial-sp', style: 'display:none' }),
    mk,
  };
}

// Короткая запись уставки для плашек: «21.00°». Одно место, чтобы циферблат,
// плашка главной и заметка «Климата» не разошлись в формате числа.
const spTxt = (v) => (typeof v === 'number' ? v.toFixed(2) + '°' : '—');

const dashboard = {
  mount(root) {
    root.innerHTML = `
      <div class="grid">
        <section class="card hero span12" id="cardHero">
          <div class="hero-head">
            <div>
              <span class="label">Климат-контроль</span>
              <span class="hero-sub" data-role="hsub" style="font-size:0.75rem;color:var(--muted);display:block;margin-top:2px;">Автономный термостат</span>
            </div>
            <div class="hero-conn"><span class="dot" data-role="hdot"></span><span data-role="hconn">offline</span></div>
          </div>
          <div class="dialwrap" data-role="dialwrap" role="group" aria-label="Температура и уставка">
            <svg class="dial" viewBox="-30 -30 320 320" data-role="dial" role="img"
                 aria-label="Шкала температуры"></svg>
            <div class="dial-center">
              <div class="dial-flame" data-role="flame">${icon('flame')}</div>
              <div class="dial-temp"><span data-role="temp">--.--</span><span class="unit"> °C</span></div>
              <div class="dial-target">уставка <b data-role="target">--.--°</b></div>
            </div>
          </div>
          <div class="dial-ctl" data-role="dialCtl">
            <button type="button" class="stepper big" data-role="spDown" aria-label="Уменьшить уставку на полградуса">${icon('minus')}</button>
            <span class="step-label">Уставка<br>± 0.5°</span>
            <button type="button" class="stepper big" data-role="spUp" aria-label="Увеличить уставку на полградуса">${icon('plus')}</button>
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
          <div class="hero-meta" data-role="meta"></div>
          <div class="row" data-role="manualRow" hidden style="justify-content:center">
            <a class="pill lost" href="#/climate">Регулирование выключено — реле удерживается OFF</a>
          </div>
        </section>

        <section class="card span6">
          <div class="card-header">
            <h2 class="card-title">${icon('sensors')}<span>Датчики температуры</span></h2>
            <a href="#/sensors" class="btn sm ghost">Все датчики →</a>
          </div>
          <div class="stat-row"><span class="k">Датчик 1 (DS18B20)</span><span class="v tabular" data-role="s0">—</span></div>
          <div class="stat-row"><span class="k">Датчик 2 (DS18B20)</span><span class="v tabular" data-role="s1">—</span></div>
        </section>

        <section class="card span6">
          <div class="card-header">
            <h2 class="card-title">${icon('schedule')}<span>Расписание</span></h2>
            <a href="#/schedule" class="btn sm ghost">График →</a>
          </div>
          <div class="stat-row"><span class="k">Статус расписания</span><span class="v" data-role="sched">—</span></div>
          <div class="stat-row"><span class="k">Следующая смена</span><span class="v tabular" data-role="next">—</span></div>
        </section>

        <section class="card span12">
          <div class="card-header">
            <h2 class="card-title">${icon('system')}<span>Связь и системное время</span></h2>
            <a href="#/system" class="btn sm ghost">Система →</a>
          </div>
          <div class="stat-row"><span class="k">Wi-Fi сеть</span><span class="v" data-role="wifi">—</span></div>
          <div class="stat-row"><span class="k">Системное время</span><span class="v tabular" data-role="time">—</span></div>
        </section>

        <section class="card backup span12" data-role="backupWarn" hidden>
          <div class="card-header">
            <h2 class="card-title" style="color:var(--warn)">${icon('alert')}<span>Датчики недоступны (Аварийный цикл)</span></h2>
          </div>
          <div class="small" data-role="backupWarnText"></div>
          <div class="row" style="margin-top:0.5rem"><a class="btn warn sm" href="#/sensors">Подробнее о фазе аварии →</a></div>
        </section>

        <section class="card danger span12" data-role="otaNote" hidden>
          <div class="card-header">
            <h2 class="card-title" style="color:var(--bad)">${icon('alert')}<span>Защитная блокировка реле</span></h2>
          </div>
          <div class="small">Реле принудительно выключено защитой. Перейдите в раздел <a href="#/system">«Система»</a> и проверьте журнал устройства.</div>
        </section>
      </div>`;
    this.rootEl = root;
    this.dialRefs = buildDial(this.q('dial'));
    // Маркер уставки: точка на шкале, движется за значением.
    this.dialRefs.mk('circle', { r: 8 }, this.dialRefs.sp);

    this.spEdit = null;        // локальное (оптимистичное) значение при шагах
    this.spTimer = null;
    this.q('spUp').addEventListener('click', () => this.stepSp(+0.5));
    this.q('spDown').addEventListener('click', () => this.stepSp(-0.5));
  },
  unmount() {
    clearTimeout(this.spTimer);
    this.rootEl = null;
    this.dialRefs = null;
  },
  q(role) { return this.rootEl ? this.rootEl.querySelector(`[data-role="${role}"]`) : null; },

  // Оптимистичный шаг уставки: рисуем сразу, на устройство — через 600 мс
  // бездействия; при ошибке — откат к подтверждённому значению и тост.
  stepSp(delta) {
    // Страховка: disabled-кнопка клик не шлёт, но шаг могли вызвать таймером
    // или скриптом. Руководствуемся тем же признаком, что и disabled.
    if (scheduleOverrides(state.last)) {
      toast('Уставку задаёт расписание — ручная уставка не действует, пока расписание включено', 'warn');
      return;
    }
    const s = state.last || {};
    const lim = state.limits || { setpointMin: 10, setpointMax: 30 };
    const base = (this.spEdit !== null) ? this.spEdit
      : (typeof s.setpoint === 'number' ? s.setpoint : 25);
    let v = Math.round((base + delta) * 100) / 100;
    v = Math.min(lim.setpointMax, Math.max(lim.setpointMin, v));
    this.spEdit = v;
    this.paintDial(s, v);
    clearTimeout(this.spTimer);
    // val захватывается на момент планирования: гонка «тап во время PUT»
    // больше не читает обнулённый spEdit (раньше это давало {"setpoint":null}
    // и HTTP 400 no known fields).
    const val = v;
    this.spTimer = setTimeout(async () => {
      if (this.spEdit !== val) return;  // есть более новая правка — отправит её таймер
      try {
        await putJSON('/api/settings', { setpoint: val });
        if (this.spEdit === val) {
          this.spEdit = null;  // дальше значения подтвердит живой кадр
          toast('Уставка: ' + (Math.round(val * 10) / 10) + '°', 'ok');
        }
      } catch (e) {
        if (this.spEdit === val) {
          this.spEdit = null;
          toast('Уставка не применена: ' + e.message, 'error');
          if (state.last) this.live(state.last);   // откат на подтверждённое
        }
      }
    }, 600);
  },

  // Рисует дуги и маркер. editSp — локальное значение во время шагов.
  paintDial(s, editSp) {
    const R = this.dialRefs;
    if (!R) return;
    const t = (s.temperatureValid && typeof s.temperature === 'number') ? s.temperature : null;
    // Маркер — на ДЕЙСТВУЮЩЕЙ уставке: когда расписание ведёт уставку, ручная
    // на шкале показывала бы значение, которым прибор не пользуется.
    const active = activeSetpointOf(s);
    const sp = (editSp !== null && editSp !== undefined) ? editSp
      : (active === null
        ? (typeof s.setpoint === 'number' ? s.setpoint : null)
        : active);

    if (t === null) {
      R.active.style.display = 'none';
    } else {
      R.active.style.display = '';
      R.active.setAttribute('d', dialArc(DIAL.r, DIAL.a0, dialAngle(t)));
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
        // «Скобка окна» СНАРУЖИ дуги: при малом гистерезисе (0.5°) дуга на
        // самой шкале целиком пряталась бы под маркером уставки.
        R.hyst.style.display = '';
        R.hyst.setAttribute('d', dialArc(DIAL.r + 11, dialAngle(sp - hy / 2), dialAngle(sp + hy / 2)));
      } else {
        R.hyst.style.display = 'none';
      }
    }

    const wrap = this.q('dialwrap');
    if (wrap) wrap.classList.toggle('heating', hasFreshState() && !!s.relay);

    const svg = this.q('dial');
    if (svg) {
      const tTxt = t === null ? 'нет данных' : t.toFixed(2) + ' градусов';
      const spTxt = sp === null ? '' : `, уставка ${sp.toFixed(2)} градусов`;
      svg.setAttribute('aria-label', `Температура ${tTxt}${spTxt}`);
    }
  },

  live(s) {
    if (!this.rootEl) return;
    const q = (r) => this.q(r);
    setText(q('temp'), s.temperatureValid ? s.temperature.toFixed(2) : '--.--');
    const active = activeSetpointOf(s);
    const shownSp = (this.spEdit !== null) ? this.spEdit
      : (active === null ? s.setpoint : active);
    setText(q('target'), (typeof shownSp === 'number' ? shownSp.toFixed(2) : '--.--') + '°');

    // Расписание ведёт уставку — ручная не действует. Кнопки «±» выключаются,
    // а причина объясняется плашкой прямо под ними: иначе владелец жмёт «+»,
    // циферблат не меняется, и это выглядит как поломка прибора.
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
        setText(q('schedSp'),
          `Расписание: действует ${spTxt(active)}, ручная выключена`);
      }
    }

    const manualRow = q('manualRow');
    if (manualRow) manualRow.hidden = s.autoMode !== false;

    const hsub = q('hsub');
    if (hsub) {
      let sub = 'Автоматический климат-контроль';
      if (s.autoMode === false) sub = 'Ручной режим — нагрев выключен';
      else if (s.mode === 'SENSOR BACKUP') sub = 'Аварийный цикл по таймеру';
      else if (s.mode === 'SAFE MODE') sub = 'Аварийная остановка (SAFE MODE)';
      setText(hsub, sub);
    }

    this.paintDial(s, this.spEdit);

    updateRelayDisplay();
    setText(q('cycle'), s.currentCycle || '00:00:00');

    // [находка владельца 19.10.2026 + аудит RA-005] Подпись была английской
    // («filtered»), а при активном BLE-источнике и при прогреве фильтров
    // filteredTemperature равен 0 — строка показывала «filtered 0.00°» при
    // реальных 24 °C. Число показывается, только когда фильтр действительно
    // его даёт (на ESP8266 BLE-ветка всегда ложна, но правило общее).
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
      setText(el, t + (online ? '  ✓' : '  ✕'));
      el.className = 'v ' + (valid ? 'ok' : (online ? '' : 'bad'));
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
