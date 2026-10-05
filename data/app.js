/* app.js — логика Web UI термостата.
 *
 * ВАЖНО: этот файл НИКАК не влияет на Thermostat Core.
 * Он только читает /api/* и шлёт настройки через PUT /api/settings.
 * Управление реле выполняется исключительно прошивкой.
 *
 * Связь с устройством: WebSocket (живые данные раз в секунду).
 * При обрыве WebSocket — автоматическое переподключение с backoff.
 * Только если WebSocket недоступен — редкий опрос /api/status раз в 5 с.
 */
'use strict';

// ---------------------------------------------------------------- утилиты
const $ = (id) => document.getElementById(id);

// [DEBUG] Версия интерфейса. Менять при каждой правке app.js — в паре с
// параметром v= в теге <script>, который сбивает кеш. Убрать после отладки
// вместе с подвалом #buildInfo.
// 1.0.7 — [AUD-02]: признак «защёлка стоит, а данных нет» и его тост.
// 1.0.8 — строка диагностики датчиков читала несуществующий s.diagnostics и
//         всегда показывала нули.
// 1.0.9 — Service: кнопки разложены по две в ряд, «Обновить прошивку» стала
//         настоящей кнопкой вместо ссылки.
// 1.1.0 — [v3] Карточки «Время» и «Расписание», журнал циклов с календарными
//         датами, ось графика по реальному времени вместо «N ч назад».
// 1.1.1 — Убрана дублирующая строка источника в карточке «Время», размер
//         даты приведён к температуре датчиков, поля расписания переведены
//         на цвета темы, добавлен color-scheme для нативных виджетов и
//         исправлено мигание строки про действующую уставку.
// 1.1.2 — [телефон] Кнопка «Сохранить», строка датчиков сведена к «Исправно
//         N» (счётчики остаются, но только при ненулевых), колонки истории
//         циклов больше не складываются в одну на узких экранах.
// 1.1.8 — «Сохранить расписание» отвечала 400: уставка уходила на PUT в СОТЫХ,
//         а устройство ждёт ГРАДУСЫ (api.cpp умножает на 100) и отбрасывало
//         все точки как недопустимые. Ошибка теперь показывает причину из
//         тела ответа, а не голый статус. Чекбокс «Расписание включено» при
//         несохранённых правках больше не сбрасывается 30-секундным опросом.
const UI_VERSION = '1.1.8';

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
//
// Форматирование ВРЕМЕНИ УСТРОЙСТВА, а не времени браузера.
//
// Разница не косметическая: устройство может стоять в другом часовом поясе, а
// без RTC и без сети у него вообще нет времени. Если форматировать через
// Date(), интерфейс показал бы дату КОМПЬЮТЕРА рядом с уставкой, посчитанной
// по часам УСТРОЙСТВА, и в журнале циклов появились бы даты, которых не
// было. Здесь используется epoch + смещение, которые пришли от прошивки.
//
// epoch === 0 — это «времени нет», а не «полночь 1970 года». Во всех
// случаях наружу отдаётся «—»: правдоподобная дата там, где её нет, хуже
// отсутствующей, и владелец поверит первую.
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

/** Минуты суток -> "ЧЧ:ММ". */
function minStr(minute) {
  if (minute === undefined || minute === null || isNaN(minute)) return '—';
  const p = (n) => String(n).padStart(2, '0');
  return `${p(Math.floor(minute / 60) % 24)}:${p(minute % 60)}`;
}

/** "ЧЧ:ММ" -> минуты суток. null, если разобрать не удалось. */
function parseMinStr(text) {
  const m = /^(\d{1,2}):(\d{2})$/.exec(String(text || '').trim());
  if (!m) return null;
  const h = parseInt(m[1], 10), mi = parseInt(m[2], 10);
  if (h > 23 || mi > 59) return null;
  return h * 60 + mi;
}

/** Смещение в минутах -> "+03:00" (для показа в карточке часов). */
function offsetStr(min) {
  const sign = min < 0 ? '-' : '+';
  const a = Math.abs(min);
  const p = (n) => String(n).padStart(2, '0');
  return `UTC${sign}${p(Math.floor(a / 60))}:${p(a % 60)}`;
}

// ---------------------------------------------------------------- уведомления
//
// Единый механизм с уровнями. Раньше был один молчаливый toast() без
// уровня важности, и критичные события (потеря обоих датчиков, SAFE MODE)
// выглядели так же, как «данные обновлены» — то есть незаметно.
//
// Правила:
//   * error   — не скрывается сам, требует внимания пользователя;
//   * warn    — держится 8 с (режим работы изменился);
//   * ok/info — 3.5 с;
//   * повтор того же текста продлевает таймер, но не плодит дубликаты;
//   * не более MAX_VISIBLE одновременно, старые вытесняются.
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

  // Тот же текст — просто продлеваем время, без дубликата.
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

// ---------------------------------------------------------------- auth token
//
// [BUG-003] Устройство управляет отоплением, поэтому изменяющие запросы
// (PUT /api/settings, POST /api/reboot, /api/factory-reset,
// /api/update/confirm) требуют секрет в заголовке X-Auth-Token.
//
// Секрет НЕ выдаётся ни одним GET-маршрутом — иначе защита была бы
// бессмысленной. Пользователь вводит его один раз, и он сохраняется в
// localStorage этого браузера.
//
// Вводится вручную: значение напечатано в Serial-порту при первом
// запуске и повторно при подъёме аварийной точки доступа. localStorage —
// это удобство, а не средство защиты: секрет защищает не владельца
// устройства, а от постороннего клиента в локальной сети.
const TOKEN_KEY = 'th.auth.token';

function getToken() {
  try { return localStorage.getItem(TOKEN_KEY) || ''; } catch (e) { return ''; }
}

function setToken(v) {
  try { v ? localStorage.setItem(TOKEN_KEY, v) : localStorage.removeItem(TOKEN_KEY); }
  catch (e) { /* приватный режим: токен просто не запомнится */ }
}

function authHeaders(extra) {
  const h = Object.assign({}, extra || {});
  const t = getToken();
  if (t) h['X-Auth-Token'] = t;
  return h;
}

/**
 * Диалог ввода токена.
 *
 * Раньше здесь стоял prompt(). У него две беды на телефоне:
 *   * prompt() не позволяет задать autocapitalize/autocorrect/spellcheck,
 *     поэтому клавиатура подставляет заглавные буквы и «исправляет» hex —
 *     верный токен превращался в неверный, и ввод приходилось повторять;
 *   * вернуться из диалога нельзя было без «Отмены», а retry зацикливал
 *     повторный вызов, из-за чего окно открывалось снова и снова.
 *
 * Здесь обычный <input> с отключёнными автоправками, длиной 16 символов
 * (два блока по 8, разделитель ставится сам) и нормализация регистра.
 */
// Диалог ввода токена.
//
// Ввод разбит на два поля по 8 символов — как при активации Windows.
// Токен — строка из 16 hex-символов, и в одном поле он нечитаем: глаз
// теряет место, а опечатку не видно. Разделитель (дефис) вводить не нужно,
// он печатается в Serial для наглядности и отбрасывается на устройстве.
//
// Окно открывается ОДИН раз на все параллельные запросы: /api/settings
// вызывается и при движении слайдера, и при сохранении Wi-Fi, и оба могут
// получить 401 одновременно. Без этого на два диалога открывалось два окна
// друг над другом, и после нажатия ОК проявлялось второе.
let tokenAskPending = null;

/**
 * Диалог подтверждения опасного действия.
 *
 * Зачем он, а не confirm(): подтверждение обязано НАЗВАТЬ то, что удаляют.
 * Точек в расписании восемь, и «Удалить точку 06:00 → 24.0 °C» снимает вопрос
 * «какую именно», который при confirm('Удалить точку?') остаётся открытым и
 * приводит к тому, что человек жмёт «ОК» не глядя. Раньше кнопка удаления
 * вообще ничего не спрашивала: точка исчезала из списка молча, и заметить это
 * можно было только на графике уставки через полчаса.
 *
 * Почему не confirm(): он останавливает поток событий, в некоторых встроенных
 * обозревателях (в том числе в приложениях, открывающих эту страницу на
 * телефоне) подавляется вовсе, и тогда нажатие снова удалило бы точку молча —
 * то есть исчезает ровно то, ради чего диалог нужен.
 *
 * Возвращает Promise<boolean>. Пока диалог открыт, повторные запросы
 * отбрасываются: двойное нажатие «удалить» не должно открывать два окна и
 * удалять две соседние точки.
 */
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
    // Фокус на «Отмена»: действие по умолчанию должно быть безопасным, а
    // Enter на подсвеченной кнопке отменял бы удаление.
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

    // Диалог не считается закрытым, пока обе половины не введены: иначе
    // неполный токен ушёл бы на устройство и получил бы 401.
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

      // Вставка вида «XXXXXXXX-XXXXXXXX» раскладывается по полям целиком.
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
        // Заполнено 8 — переходим во второе поле сами.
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

    try { fields[0].input.focus(); } catch (e) { /* не все браузеры фокусируют сразу */ }
  });

  return tokenAskPending;
}

// Одно поле на 8 hex-символов. Автоправки выключены обязательно: мобильная
// клавиатура капитализирует ввод и «исправляет» его по словарю, после чего
// верный токен перестаёт совпадать.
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

/**
 * Разбор ошибки авторизации: спросить токен и повторить запрос один раз.
 *
 * Повтор ровно один: при неверном токене сервер продолжит отвечать 401, и
 * прежний код открывал окно заново бесконечно — выйти из цикла было
 * невозможно. Теперь при второй неудаче вызывающий получит понятную ошибку.
 */
async function authError(r, url) {
  if (r.status !== 401) return null;
  const v = await askToken();
  if (v === null) return new Error(`${url} — HTTP 401, токен не введён`);
  if (!v) return new Error(`${url} — HTTP 401, токен пуст`);
  setToken(v);
  return 'retry';   // вызывающий повторит запрос один раз
}

/**
 * Показать HTML-страницу в модальном окне (используется для /update).
 *
 * Форма внутри страницы прошивки — обычный multipart <form>, который
 * браузер отправит сам и без заголовка X-Auth-Token. Поэтому перехватываем
 * отправку и шлём файл через fetch с заголовком.
 *
 * Если title пустой, собственный заголовок не рисуется: у страницы /update
 * есть собственный <h1>, и вместе с заголовком модалки он давал удвоение
 * «Обновление прошивки» крупным шрифтом.
 */
function openHtmlModal(title, html) {
  const back = document.createElement('div');
  back.className = 'modal-back';
  const box = document.createElement('div');
  box.className = 'modal';

  const body = document.createElement('div');
  body.innerHTML = html;

  // [BUG-016] Идёт ли сейчас запись прошивки. Пока идёт, блокировку реле
  // снимать нельзя: loop() на устройстве занят стиранием и записью Flash,
  // и снятие блокировки вернуло бы управление нагревателем именно в тот
  // момент, ради которого она и ставится (BUG-002). Поэтому на время
  // записи «Закрыть» и клик по фону отключаются.
  let uploading = false;

  const closeBtn = document.createElement('button');
  closeBtn.className = 'btn';
  closeBtn.textContent = 'Закрыть';

  // Закрытие окна возвращает отопление в обычный режим. Раньше
  // блокировку снимал только POST /api/update/confirm, кнопки для которого
  // в интерфейсе не было: открыл страницу обновления, передумал, закрыл —
  // и нагрев оставался выключенным до перезагрузки питания.
  const closeModal = async () => {
    if (uploading) return;                 // нельзя рвать запись Flash
    back.remove();
    try {
      await fetch('/api/update/confirm', {
        method: 'POST',
        headers: authHeaders(),
        cache: 'no-store',
      });
    } catch (e) { /* устройство недоступно — блокировку снимет перезагрузка */ }
  };

  closeBtn.addEventListener('click', closeModal);

  // [A-H2] Страховка на случай закрытия ВКЛАДКИ.
  //
  // Кнопка «Закрыть» вызывает closeModal(), но вкладку можно закрыть и
  // крестиком, и увести в фон, и закрыть обозреватель. Ни один из этих
  // путей не вызывал POST /api/update/confirm, а блокировка реле держалась
  // до перезагрузки питания — то есть зимой до прихода человека.
  //
  // На устройстве есть и второй рубеж: срок TH_OTA_LOCK_TIMEOUT_MS. Здесь
  // блокировка снимается сразу, чтобы не ждать его зря.
  //
  // Именно fetch с keepalive, а не sendBeacon: снятие блокировки проходит
  // через requireAuth(), то есть требует заголовок X-Auth-Token, а
  // sendBeacon не умеет слать заголовки и получил бы 401. keepalive —
  // ровно тот режим, который предназначен для отправки при закрытии
  // страницы. Запись прошивки пропускаем: её нельзя рвать, и устройство
  // снимет блокировку по итогам загрузки.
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

  // Отправка прошивки с токеном.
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
      const fd = new FormData();
      fd.append('firmware', input.files[0]);
      uploading = true;
      if (btn) btn.disabled = true;
      closeBtn.disabled = true;
      status.textContent = 'Отправка… не закрывайте страницу';
      try {
        const r = await fetch('/api/update', { method: 'POST', headers: authHeaders(), body: fd });
        const txt = await r.text();
        status.innerHTML = r.ok
          ? 'Прошивка принята, устройство перезагружается.'
          : 'Ошибка: ' + (txt.replace(/<[^>]*>/g, ' ') || ('HTTP ' + r.status));
        // При отказе устройство блокировку снимает само, при успехе
        // перезагружается. Возвращаем возможность закрыть окно.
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
  // Клик по фону закрывает окно, но во время записи — нет.
  back.addEventListener('click', (e) => { if (e.target === back) closeModal(); });
  document.body.appendChild(back);
}

async function getJSON(url, timeoutMs = 12000) {
  // [BUG-040] Раньше был голый fetch без таймаута: «медленный» ответ занимал
  // соединение на неопределённое время, и при обрыве тела страница висела
  // молча. AbortController покрывает и заголовки, и чтение тела — то есть
  // ровно тот случай, когда устройство оборвало потоковый chunked-ответ.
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

// Причина отказа берётся ИЗ ТЕЛА ответа. «HTTP 400» сам по себе не говорит,
// что именно устройство не приняло (пустое тело, разные длины массивов,
// точки вне диапазона уставки), и владелец видит только непонятный статус.
// Тело читается ровно ОДИН РАЗ, поэтому читается здесь; не-JSON остаётся
// при прежнем сообщении со статусом.
async function errorDetail(r) {
  try {
    const b = await r.json();
    return b && typeof b.error === 'string' && b.error ? `, ${b.error}` : '';
  } catch (e) {
    return '';
  }
}

// `prompted` — уже спрашивали токен для этого запроса. Без этого флага
// неверный токен вызывал бесконечный цикл «401 -> окно -> 401 -> окно».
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

// ---------------------------------------------------------------- состояние
const state = {
  graph: [],        // [uptimeSec, raw*100, filt*100, setp*100, relay, mode]
  graphInterval: 300,
  // [BUG-040] Причина последнего провала выборки графика и агрегатов.
  // Раньше провал молчал (пустой catch), и отказ связи был неотличим от
  // «данных ещё нет»: график рисовал «накопление данных…» про устройство,
  // которое на самом деле отдавало 113 точек.
  graphError: null,
  hoursError: null,
  hours: [],        // [hourIdx, avg*100, min*100, max*100, relaySec, hasData]
  range: '24h',     // '24h' — точки из ОЗУ, '6d' — агрегаты из Flash
  last: null,       // последний снимок статуса
  cyc: { heating: 0, cooling: 0, weights: '—' },
  netChannels: {},        // ssid → канал (нужен для синхронизации AP/STA)
  ws: null,
  wsRetry: 1000,
  wsPending: false,        // [A-M5] уже запланировано одно переподключение
  wsRetryTimer: null,      // [A-M5] таймер переподключения (для отмены)
  wsFails: 0,              // [3.2] неудачных подключений подряд
  pollTimer: null,
  settingsDirtyLocal: false,
  // [A-M6] Поля, изменённые ЛОКАЛЬНО. PUT отправляет только их: присылать
  // весь набор целиком нельзя, потому что при живом WebSocket снимок
  // /api/status обновляется раз в 30 с, и правка на другом устройстве
  // затиралась бы устаревшим значением.
  localDirty: new Set(),

  // [v3] Время. Одно поле на всё: и подпись карточки, и ось графика, и
  // расписание берут время ОТСЮДА. Держать вторую копию (например, посчитанную
  // в браузере из Date) означало бы, что интерфейс может показать дату, которой
  // нет на устройстве, — то есть разойтись с ним на часовом поясе.
  //   epoch — 0, когда времени нет; тогда dateStr() честно отдаёт «—».
  //   offsetMin — смещение устройства (utcOffsetMin), применяется к epoch.
  clock: { epoch: 0, valid: false, offsetMin: 0, source: 'none' },

  // [v3] Расписание: точки приходят из GET /api/schedule и правятся здесь.
  // sched.dirty означает «есть несохранённые правки ЛОКАЛЬНО» — путать его с
  // deviceDirty (устройство приняло, но ещё не записало во Flash) нельзя:
  // это два разных состояния с двумя разными последствиями.
  sched: {
    points: [],      // [{minute, setpoint}]
    enabled: false,
    deviceState: 'off',
    nextChange: 0,
    dirty: false,
    deviceDirty: false,
    loaded: false,
  },
};

// ================================================================ РЕНДЕР
// Действующая уставка. КЛЮЧЕВОЕ МЕСТО, где живёт разница «ручная против
// действующей», поэтому и разбор источника здесь, а не в двух местах по
// раз.
//
// Раньше читалось только s.activeSetpoint — поле, которое есть лишь в
// объекте, собранном из живого кадра WebSocket. Полный снимок /api/status
// кладёт ту же величину в schedule.activeSetpoint. Отсюда мигание: раз в
// 30 с refreshStatus() заменял state.last снимком, величина становилась
// undefined, строка про действующую уставку скрывалась — а через секунду
// приходил кадр и строка возвращалась. Всё, что ниже строки, прыгало
// вместе с ней. Оба источника равноправны, поэтому берётся любой
// присутствующий.
function activeSetpointOf(s) {
  if (!s) return null;
  if (typeof s.activeSetpoint === 'number') return s.activeSetpoint;
  const sc = s.schedule;
  if (sc && typeof sc.activeSetpoint === 'number') return sc.activeSetpoint;
  return null;
}

function renderStatus(s) {
  state.last = s;

  // --- режим ---
  const badge = $('modeBadge');
  badge.textContent = s.mode;
  badge.className = 'badge ' + (
    s.mode === 'NORMAL' ? 'normal'
      : s.mode === 'SENSOR BACKUP' ? 'backup'
        : s.mode === 'SAFE MODE' ? 'safe' : 'boot');

  // --- температура ---
  $('curTemp').innerHTML = (s.temperatureValid ? s.temperature.toFixed(2) : '--.--')
    + '<span class="unit">°C</span>';
  $('curTempSub').textContent =
    // [A-L4] При недостоверной температуре filtered равно 0.00, и подпись
    // показывала «filtered: 0.00 °C» рядом с «--.--» — то есть рисовала
    // правдоподобное число там, где измерения нет.
    `filtered: ${s.temperatureValid ? s.filteredTemperature.toFixed(2) : '--.--'} °C` +
    ` · hysteresis ${s.hysteresis.toFixed(2)} °C · k ${s.k.toFixed(2)}`;

  // --- реле ---
  const rs = $('relayState');
  rs.textContent = s.relay ? 'ON' : 'OFF';
  rs.className = 'relay-state' + (s.relay ? ' on' : '');
  $('cardHero').querySelector('.hero-relay').classList.toggle('on', s.relay);
  $('cycleText').textContent = 'cycle ' + (s.currentCycle || '00:00:00');
  $('curCycle').textContent = s.currentCycle || '--';

  // [v3] Время и расписание. Вызывается здесь же, а не по setInterval:
  // карточка обязана обновляться с тем же источником, что и остальной
  // интерфейс, иначе после полуночи время в шапке разошлось бы с уставкой,
  // которая по нему же вычислена.
  renderClock(s.clock);
  renderSchedule(s.schedule);

  // [v3] Разница между ручной и действующей уставкой — под ползунком.
  // Правило простое: показываем строку ТОЛЬКО когда они разошлись, то есть
  // когда двигаешь ползунок и не видишь эффекта. Постоянная строка «действует
  // то же, что и на ползунке» была бы шумом.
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

  // --- датчики ---
  const sen = s.sensors || {};
  paintSensor(0, sen.online0, sen.valid0, sen.raw0, sen.rom0, sen.failures0,
              sen.slot0, sen.absentScans0);
  paintSensor(1, sen.online1, sen.valid1, sen.raw1, sen.rom1, sen.failures1,
              sen.slot1, sen.absentScans1);

  // [PLAN_SENSOR_HOTSWAP] Перепривязка — ровно то событие, ради которого всё
  // затевалось, и оно не должно требовать поиска глазами по таблице датчиков.
  // Счётчик перепривязок монотонный, поэтому по нему событие и ловится.
  if (typeof sen.sensorRebinds === 'number') {
    if (state.lastRebinds === undefined) state.lastRebinds = sen.sensorRebinds;
    else if (sen.sensorRebinds > state.lastRebinds) {
      const roms = [sen.rom0, sen.rom1].filter(Boolean).join(' и ');
      toast('Датчик подключён: ' + (roms || 'новый адрес') + ' — канал занят', 'ok');
      state.lastRebinds = sen.sensorRebinds;
    }
  }

  // [A-L2] Строка восстановления читает ВЕРХНЕУРОВНЕЕВОЕ поле, а не sensors{}.
  // Раньше здесь стояло s.recoverySamples, которого в /api/status нет: значение
  // жило только внутри sensors{}, и при живом WebSocket строка не показывалась
  // вовсе (видна была только на загрузке страницы и при опросе). Теперь
  // /api/status отдаёт поле на верхнем уровне, и оба источника совпадают.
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

  // [A-H1] Расхождение датчиков. Отклонённый канал исключён из усреднения,
  // отопление по нему не идёт — молчать об этом нельзя.
  //
  // Показываем по ЛЮБОМУ из двух признаков, а не только по расхождению.
  // Событие двухфазное: сначала расхождение копится (канал ещё в усреднении),
  // потом канал исключается. Одного признака недостаточно: на фазе ожидания
  // ещё нет исключённого, а после срабатывания отклонённый канал остаётся
  // отклонённым — и это как раз то состояние, о котором важнее всего знать.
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

  // --- настройки (обновляем только если пользователь не печатает) ---
  if (!state.settingsDirtyLocal) {
    setInput('setpoint', s.setpoint);
    setInput('hysteresis', s.hysteresis);
    setInput('k', s.k);
    $('autoMode').checked = !!s.autoMode;
  }

  // --- циклы ---
  $('lastHeating').textContent = s.lastHeating ? `${s.lastHeating} (${fmtMin(s.lastHeatingSeconds)})` : '—';
  $('lastCooling').textContent = s.lastCooling ? `${s.lastCooling} (${fmtMin(s.lastCoolingSeconds)})` : '—';

  // --- резервный режим ---
  const b = s.backup || {};
  const backupOn = s.mode === 'SENSOR BACKUP' || s.mode === 'SAFE MODE';
  $('backupCard').hidden = !backupOn;
  if (backupOn) {
    $('backupPhase').textContent = b.phase || '—';
    // [BUG-044] Замороженная фаза — не зависание. Показываем причину вместо
    // часов, которые стоят намертво и молчат о причине.
    if (b.suspended) {
      $('backupElapsed').textContent = 'нагрев приостановлен';
      $('backupRemaining').textContent = 'регулирование выключено';
      $('backupDuration').textContent = '';
    } else {
      $('backupElapsed').textContent = 'прошло ' + (b.phaseElapsed || '00:00:00');
      $('backupRemaining').textContent = b.phaseRemaining || '—';
      $('backupDuration').textContent = 'из ' + (b.phaseDuration || '00:00:00');
    }
    // [C-02] Причина, по которой фаза идёт без обратной связи, и основание
    // для её длительности. Раньше в резерве не показывалось ничего из этого:
    // карточка утверждала «ведётся по статистике завершённых циклов» даже на
    // холодном старте, где статистику не читали, и молчала о том, что
    // измерений нет уже вторые сутки. Оба утверждения ложны, и оба в том
    // состоянии, ради которого карточка и нужна.
    //
    // bv приходит из живого кадра в минутах (bl), из полного снимка — в
    // секундах. Порядок выбран один: сначала признак наличия измерения, и
    // только потом его возраст. Иначе «0 минут» читалось бы как «только что»,
    // а означает «измерения не было ни разу».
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

    // [C-02] Оценки нагрева и остывания остались в снимке как справочные
    // величины, но автомат их НЕ использует: он берёт ровно последний успешный
    // цикл. Подпись «Оценка нагрева» вводила бы в заблуждение, поэтому она
    // теперь говорит ровно то, чем является.
    $('backupCycles').textContent =
      `Справочно: взвешенная оценка нагрева ${b.estimatedHeating || '—'} · оценка остывания ${b.estimatedCooling || '—'}` +
      ` · доступных циклов: ${state.cyc.heating} нагрев / ${state.cyc.cooling} остывание` +
      ` · веса ${state.cyc.weights}`;
  }

  // --- прерванный цикл ---
  if (s.interruptedCycleSeconds > 0) {
    $('interrupted').hidden = false;
    $('interrupted').textContent =
      `Предыдущая сессия закончилась незавершённым циклом (${fmtDur(s.interruptedCycleSeconds)}). ` +
      `В историю он не записан — только завершённые циклы попадают в статистику.`;
  } else {
    $('interrupted').hidden = true;
  }

  // [8.3 п.6] Время, потерянное на аварийных переходах в ЭТОЙ сессии.
  // Раньше эти минуты просто исчезали: enterMode() обнулял seconds_ до
  // setRelay(), а тот пишет историю только в NORMAL. При повторяющихся
  // ложных трипах stuck-детектора (раз в 15 минут) статистика, на которой
  // работает SENSOR_BACKUP, постепенно переставала отражать реальность.
  // Это другая величина, чем interrupted выше: та — про прошлую сессию
  // и приходит из NVS, эта — про текущую и живёт в ОЗУ.
  if (s.lostCycleSeconds > 0) {
    $('lostCycles').hidden = false;
    $('lostCycles').textContent =
      `Аварийные отключения отняли у отопления ${fmtDur(s.lostCycleSeconds)} ` +
      `за текущую сессию. В историю это не записано (только завершённые ` +
      `циклы), но время показано, чтобы потери не были молчаливыми.`;
  } else {
    $('lostCycles').hidden = true;
  }

  // --- система ---
  const sy = s.system || {};
  const wf = s.wifi || {};
  $('firmware').textContent = sy.firmware || '—';
  $('uptime').textContent = fmtUptime(sy.uptimeSeconds || 0);
  // [M-03 п.4] Живое значение кучи приходит кадром в байтах (hf, кладётся в
  // merged как liveHeapBytes), снимок даёт то же самое в system.freeHeap. Живой
  // кадр важнее: из снимка показатель обновлялся бы раз в 30 с и выглядел
  // живым, а провал кучи виден только по соседним кадрам.
  const heapBytes = s.liveHeapBytes !== undefined ? s.liveHeapBytes : sy.freeHeap;
  $('heap').textContent = heapBytes ? `${(heapBytes / 1024).toFixed(1)} KB` : '—';
  $('nvsInfo').textContent = sy.nvsHealthy
    ? `${sy.nvsWrites} записей / ${sy.nvsErases} стираний`
    : 'NVS недоступна';

  // [8.3 п.4, п.7] Диагностика датчиков. Три счётчика неисправностей и три
  // stuck-детектора отвечают на разные вопросы, поэтому показываются все:
  //   crcErrors      — данные бьются (наводки, фронт, подтяжка, длина)
  //   busErrors      — нет presence (залипшая шина, обрыв, просадка питания)
  //   powerOnResets  — датчик перезапустился (85 °C вне стартового окна)
  //   stuckTrips     — залипание подтверждено (датчик не реагирует ни на что)
  //   stuckFalseAlarms — проверка охлаждением сняла тревогу: датчик живой,
  //                      а пороги слишком тугие
  //
  // ГДЕ ЛЕЖАТ ДАННЫЕ. Раньше здесь стояло `s.diagnostics`, и строка
  // ВСЕГДА показывала нули — независимо от состояния датчиков. В снимке
  // верхнего уровня ключа `diagnostics` нет вообще: эти поля лежат в
  // `s.system.diagnostics`, а crcErrors/busErrors продублированы ещё и в
  // `s.sensors`. Пустой объект + `?? 0` давали «всё хорошо» всегда, то есть
  // строка диагностики показывала нули даже при неисправности. Ровно тот
  // класс дефекта, что и с надписью «нет адреса» у датчиков: подстановка
  // значения по умолчанию вместо признака «данных нет».
  // [v3, телефон] Владельцу нужно одно: датчики работают или нет. Четыре
  // счётчика он не читает и пересказать не может, а строка из них занимала
  // половину экрана. Поэтому в обычном состоянии показывается «Исправно N».
  //
  // Счётчики НЕ УДАЛЕНЫ, а убраны в состояние, где они что-то значат: они
  // появляются, когда хотя бы один ненулевой. Обоснование не в том, что «цифры
  // красивее», а в том, что нули не несут информации, а ненулевые несут —
  // и молча спрятать их значило бы потерять единственный способ узнать, что
  // шина «дёргалась», из отчёта владельца. В /api/status.system.diagnostics
  // они лежат всегда.
  //
  // «Исправен» — ровно то же условие, по которому у датчика горит OK:
  // online && valid. Иначе строка в System могла бы говорить «Исправно 1» при
  // двух зелёных плашках OK над ней.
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
    // Снимок не пришёл или пришёл без датчиков. «Исправно 0» означало бы
    // «оба сломаны», а это не то же самое, что «данных нет».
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
  // Красным — только когда датчик не работает СЕЙЧАС: это то, с чем надо
  // действовать. Неповреждённый, но «дёргавшийся» датчик жёлтым не красится
  // иначе авария превращается в фоновый шум, который игнорируют.
  diagEl.classList.toggle('diag-bad', hasSen && healthy < 2);
  diagEl.classList.toggle('diag-none', !hasSen);

  $('wifiState').textContent = wf.connected ? `подключено (${wf.rssi} dBm)` : 'не подключено';

  // [DEBUG] Метка сборки, см. TH_BUILD_TIME в config.h. Убрать после отладки.
  // Показывает, какая прошивка стоит и какая версия интерфейса загружена:
  // вкладка, открытая до прошивки, держит в памяти прежний код.
  const bi = $('buildInfo');
  if (bi) {
    bi.textContent = `UI v${UI_VERSION} · прошивка ${sy.firmware || '—'} · собрана ${sy.buildTime || '—'} · на устройстве ${fmtUptime(sy.uptimeSeconds || 0)}`;
  }
  // Имя mDNS берём из того же ответа, но подстраховываемся: при отсутствии
  // значения показываем просто адрес. Раньше здесь печаталось
  // «http://undefined.local», потому что имя бралось из /api/wifi, а поле
  // заполнялось из блока wifi ответа /api/status, где mdns не отдавался.
  const mdns = wf.mdns || '';
  $('wifiNet').textContent = wf.connected
    ? `${wf.ip || '—'}${mdns ? ` · http://${mdns}.local` : ''}`
    : '—';

  // Резервная точка доступа: аварийный вход, если роутер недоступен.
  const apRow = $('apRow');
  if (wf.apActive) {
    apRow.hidden = false;
    // Стрелка задана escape-последовательностью (см. fillNetworks).
    $('apInfo').textContent = `${wf.apSsid} \u2192 ${wf.apIp}`;
  } else {
    apRow.hidden = true;
  }

  // [A-L13] Пароль точки доступа больше НЕ приходит в /api/status: там открытый
  // GET, и любой клиент в сети мог его прочитать. Раньше в разметке стояла
  // константа «thermostat» — та самая, что была выброшена из кода, когда
  // пароль сделали производной от chip ID, — и пользователь читал на экране
  // неверный пароль, не сумев войти в аварийную точку доступа.
  //
  // Теперь пароль приходит только оттуда, где клиент уже предъявил токен
  // (POST /api/ap/enable, см. changeWifi) и из Serial при подъёме точки.
  // Здесь — честная подсказка, где его взять, вместо правдоподобного вымысла.
  const apPassEl = $('apPass');
  if (apPassEl) {
    apPassEl.textContent = wf.apPassword || 'см. Serial-порт при запуске';
  }

  // [BUG-026] Карточка «Сеть Wi-Fi» нужна только тем, кто зашёл через точку
  // доступа. Пришли мы по роутеру — сеть уже настроена, и её видно в
  // строке состояния ниже; лишний блок с полями только мешает.
  //
  // Признак входа — адрес, по которому открыт сам браузер: у точки доступа
  // это её IP. Сверяем с apIp из ответа, а не пишем 192.168.4.1 в JS, чтобы
  // значение не разошлось с прошивкой.
  const wifiCard = $('wifiCard');
  if (wifiCard) {
    wifiCard.hidden = !(wf.apActive && location.hostname === wf.apIp);
  }

  // Живой статус подключения в карточке сети: пользователь должен в любой
  // момент видеть, подключён термостат или нет, а не только сразу после
  // нажатия «Сохранить».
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

  // --- уведомления о смене режима -------------------------------------
  // Отслеживаем ПЕРЕХОДЫ, а не состояние: иначе уведомление об аварии
  // появлялось бы на каждом обновлении (раз в секунду) и забивало экран.
  //
  // [8.3 п.5] Текст выбирается по ПРИЧИНЕ перехода (lastReason), а не по
  // самому режиму. Раньше стоял только режим, из-за чего ложный трип
  // stuck-детектора и реальный отказ шины показывались ОДНИМ и тем же
  // текстом «оба датчика недоступны». Именно это скрыло причину сбоя до
  // 30.09.2026: датчики были исправны, и SAFE вызывал их отказ.
  //
  // Причины (совпадают с ModeReason в thermostat.h):
  //   1 BOOT, 2 нет истории циклов, 3 потеряны измерения,
  //   4 датчик завис, 5 восстановление завершено.
  const prevMode = state.lastMode;
  if (prevMode !== undefined && prevMode !== s.mode) {
    // Причину читаем из полного снимка: в живом WS-кадре она есть (lr),
    // но при кэшированном состоянии важнее снимок.
    const reason = s.lastReason !== undefined ? s.lastReason : state.lastReason;
    if (s.mode === 'SAFE MODE') {
      if (reason === 4) {
        // Датчики отвечают — они просто не реагируют на нагрев. Отдельный
        // текст принципиально важен: «датчики недоступны» здесь ложно.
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

  // [8.3 п.7] Идёт принудительная проверка охлаждением: реле выключено
  // НЕ из-за аварии, а чтобы отличить инерционный нагрев от зависшего
  // датчика. Без отдельного сообщения пользователь увидит «отопление
  // выключено» без объяснения.
  if (s.stuckVerifying && !state.warnedStuckVerify) {
    toast('Проверка датчика: отопление временно выключено, ждём остывания',
          'info');
  }
  state.warnedStuckVerify = !!s.stuckVerifying;

  // Потеря одного датчика — предупреждение, но не авария.
  // [8.3 п.3] Признак берём из online, а не из valid. valid меняется каждый
  // тик, поэтому раньше один пропущенный тик давал пару тостов «перестал
  // отвечать» → «снова на связи». online идёт через TH_SENSOR_FAIL_THRESHOLD,
  // то есть устойчив.
  //
  // При опросе без WebSocket s0o нет вовсе, поэтому нужен фолбэк на
  // sensors.online0/1 из снимка, иначе признак всегда был бы «оба офлайн».
  // (Переменная sen объявлена выше, в блоке «датчики», — здесь другое имя.)
  const online0 = s.s0o !== undefined ? s.s0o : !!sen.online0;
  const online1 = s.s1o !== undefined ? s.s1o : !!sen.online1;
  const anySensor = online0 || online1;
  if (state.sensorsOk === true && !anySensor) {
    toast('Один из датчиков перестал отвечать — работаем на оставшемся', 'warn');
  } else if (state.sensorsOk === false && anySensor) {
    toast('Датчики снова на связи', 'ok');
  }
  state.sensorsOk = anySensor;

  // Реле, выключенное watchdog'ом, — самое важное для безопасности.
  //
  // [AUD-02] Отдельно различаем два состояния, которые раньше выглядели
  // одинаково: «защёлка стоит» и «защёлку сняли, идёт штатная фаза
  // охлаждения». Первое — авария, и раньше оно оставляло отопление
  // выключенным до перезагрузки питания, потому что снять защёлку было
  // некому: достоверных измерений в SENSOR_BACKUP не бывает по построению.
  //
  // relayLatchedNoData приходит из полного снимка. В ЖИВОМ WS-кадре такого
  // поля намеренно нет — буфер кадра на 384 байта и добавление кода означало
  // бы риск молча пропустить кадр целиком. В живом пути то же состояние
  // восстанавливается из fo (защёлка) и m (режим): оба значения в кадре уже
  // есть, а дублировать одно и то же двумя полями — значит завести второй
  // источник рассинхрона.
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

  // [A-H2] Реле заблокировано открытым обновлением прошивки. Поле otaLocked
  // отдавалось и раньше, но интерфейс его не читал: отопление выключено, а
  // причина не показана — выглядит как поломка. Баннер постоянный, пока
  // блокировка стоит, и снимает её кнопкой (тоже requireAuth, как и раньше).
  const otaLock = !!s.otaLocked;
  const otaBanner = $('otaLockBanner');
  if (otaBanner) otaBanner.hidden = !otaLock;
  if (otaLock && !state.warnedOtaLock) {
    toast('Реле заблокировано: открыто обновление прошивки', 'warn');
  }
  state.warnedOtaLock = otaLock;

  drawChart();
}

// Подпись под графиком: какой период и с каким шагом сейчас показан.
function updateGraphHint() {
  const el = $('graphHint');
  if (!el) return;
  // [BUG-040] Провал выборки показываем явно, до подробностей о периоде:
  // иначе подпись продолжала бы обещать «доступно 24.0 ч» при пустом графике.
  const fail = (state.range === '6d') ? state.hoursError : state.graphError;
  if (fail) {
    el.textContent = 'График не обновлён: не удалось получить данные с устройства — ' + fail;
    return;
  }
  if (state.range === '6d') {
    const n = (state.hours || []).length;
    el.textContent = `6 сут · агрегаты по часам из Flash · доступно ${n} ч · шаг 1 ч`;
  } else if (!state.graph.length) {
    // [AUD-05] Раньше при пустом массиве подставлялось «доступно 24.0 ч», и
    // только что перезагруженное устройство показывало будто бы сутки
    // истории, которых нет. Кольцо 24 ч живёт ТОЛЬКО в ОЗУ: восстановить
    // его после перезагрузки нечем, а агрегаты по часам лежат в Flash и
    // доступны на суточном периоде. Поэтому здесь честно «начало данных».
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

  // [8.3] rom === undefined означает, что поля rom просто НЕ БЫЛО в ответе,
  // то есть снимок /api/status не прочитан (обрыв, невалидный JSON, HTTP-ошибка).
  // rom === '' при этом означает, что устройство ответило, но адрес каналу не
  // назначило.
  //
  // Раньше обе ситуации попадали в одну ветку и обе показывали «нет адреса».
  // Это не просто неточность: при нечитаемом снимке интерфейс РАПОРТОВАЛ о
  // неисправности датчиков, которой нет. Наблюдалось 30.09.2026: сломанный
  // /api/status показывал «нет адреса» у обоих датчиков ~7 минут, и это
  // выглядело как поломка железа, хотя оба датчика работали.
  //
  // [BUG-043] Свободный канал (slot === -1) проверяется ПЕРВЫМ и делает rom
  // недействительным. Иначе вердикт зависел бы от адреса из снимка, который
  // отстаёт на 30 секунд: у только что освобождённого канала адрес ещё есть, и
  // карточка писала бы «нет адреса» вместо «вставьте датчик». И наоборот —
  // снимок мог ещё показывать пустой rom у канала, который уже подключён, и
  // тогда рядом с ЖИВОЙ температурой появлялось «вставьте датчик».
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
// Источник времени показывается рядом с самой датой и всегда: «NTP» без даты
// последней синхронизации означает «когда-то», а владелец ищет ответ именно
// здесь, когда часы ушли. Отсутствие времени — это ПРОБЛЕМА, и она обязана
// быть видна сразу, а не прятаться в общем списке.
const CLOCK_SOURCE_NAME = {
  rtc: 'RTC DS3231',
  sntp: 'NTP (сеть)',
  none: 'нет',
};

function renderClock(c) {
  if (!c) return;
  // Смещение берём из того же ответа: брать его из браузера нельзя, тогда
  // подпись «время устройства» была бы посчитана по часам компьютера.
  state.clock.offsetMin = c.utcOffsetMin || 0;
  state.clock.source = c.source || 'none';

  // cv/ce приходят ЖИВЫМ кадром (buildWsMessage), а блок clock — из снимка.
  // Живое значение важнее: снимок обновляется раз в 30 с, и после полуночи
  // дата в шапке на полминуты отставала бы от уставки, которая уже сменилась.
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

  // Дата последней синхронизации — только если она была. Ноль означает
  // «не было», и подставлять вместо него текущее время значило бы выдумать
  // событие, которого не было.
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

  // Предупреждение о времени. Показывается по СОСТОЯНИЮ, а не по отсутствию
  // поля: «устройство не прислало clock» и «времени нет» — разные вещи, и
  // второе требует действия владельца (починить часы или сеть).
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
//
// Четыре состояния показываются ЧЕТЫРЬМЯ РАЗНЫМИ словами, а не
// «включено/выключено»: «времени нет», «время есть, но не подтверждено» и
// «расписание выключено» требуют от владельца противоположных действий, и
// свести их к одному слову значит оставить его без подсказки.
const SCHED_STATE_TEXT = {
  off: 'Расписание выключено — действует ручная уставка.',
  active: 'Расписание действует: уставка меняется по точкам ниже.',
  'no-time': 'Расписание включено, но ВРЕМЕНИ НЕТ: действует ручная уставка. ' +
             'Расписание заработает само, как только появятся часы (RTC или сеть).',
  // [D-02] Время есть, но часы стояли без батарейки: дата правдоподобна и
  // потому опасна — по ней расписание выбрало бы точку от неверной минуты.
  // Отличать это от «времени нет» обязательно: лечатся случаи
  // противоположно, в первом нужен NTP, во втором — батарейка в RTC.
  'unverified-time': 'Время НЕ ПОДТВЕРЖДЕНО: RTC работал без батарейки, дата ' +
                     'правдоподобна, но часы стояли. Действует ручная уставка. ' +
                     'Поставьте батарейку в DS3231 или дождитесь синхронизации ' +
                     'по сети — расписание заработает само.',
};

function renderSchedule(sc) {
  if (!sc) return;
  // Точки правятся локально и НЕ затираются каждым снимком: иначе правка,
  // до которой пользователь не добрался, исчезла бы через 30 с. Полость
  // устройства подтягивается отдельно, через loadSchedule().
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

// Минута суток ближайшей точки по её epoch. Точка стоит в начале минуты, так
// что минуты достаточно — секунды в сутках не различаются.
function nextPointMinute(epoch) {
  if (!epoch) return 0;
  return Math.floor(((epoch + state.clock.offsetMin * 60) % 86400) / 60);
}

// --- редактор точек ---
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
    // Локальные несохранённые правки не затираются ответом: иначе ответ на
    // 30-секундный опрос уничтожил бы то, что пользователь набирает.
    if (!state.sched.dirty) {
      state.sched.points = (r.points || []).map((p) => ({
        minute: p.minute, setpoint: p.setpoint,
      }));
      state.sched.enabled = !!r.enabled;
    }
    state.sched.loaded = true;
    const en = $('schedEnabled');
    // Чекбокс защищён ОТ той же угрозы, что и точки, — иначе 30-секундный
    // такт возвращал его к состоянию устройства посреди правки: пользователь
    // включал расписание, а на момент «Сохранить» стояло выключенное, и
    // уходил выключенный флаг. Пока есть локальные правки, ответ опроса —
    // не указание; после успешного сохранения (dirty=false) он читается
    // заново, как и положено каноническому состоянию.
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

// Кнопка сохранения. Один PUT на всю серию правок: устройство запишет в Flash
// одну запись через 5 с, а не по одной на каждое нажатие.
async function saveSchedule() {
  const minutes = [];
  const setpoints = [];
  for (const p of state.sched.points) {
    if (p.minute === null || p.minute === undefined) {
      toast('У одной из точек не задано время', 'error');
      return;
    }
    minutes.push(p.minute);
    // ЕДИНИЦЫ. Интерфейс хранит уставку в сотых (так её отдаёт GET
    // /api/schedule), а PUT принимает ГРАДУСЫ: parseScheduleJson() в
    // src/thermostat/api.cpp умножает присланные значения на 100.
    // Отправлять p.setpoint как есть — это 2100 * 100 = 210000, что для
    // int16_t переполнение: normalize() отбрасывает все точки как
    // недопустимые, и устройство отвечает 400 «no valid points», то есть
    // кнопка «Сохранить» не работает.
    setpoints.push(p.setpoint / 100);
  }
  try {
    const res = await putJSON('/api/schedule', {
      enabled: $('schedEnabled').checked,
      minutes: minutes,
      setpoints: setpoints,
    });
    state.sched.dirty = false;
    // Перечитываем с устройства: ответ сообщает, что запрос ПРИНЯТ и сколько
    // точек пережило нормализацию, а каноническое состояние — то, что вернул
    // GET. Раньше отсюда бралась и действующая уставка из ответа, но применение
    // настройки теперь происходит из loop() следующим проходом, то есть в ответе
    // её ещё нет. Показывать старую значило бы писать «Применено: уставка
    // 22.99 °C» сразу после того, как пользователь поставил 24.00. Значение
    // берётся из loadSchedule() ниже.
    await loadSchedule();
    $('schedSaveState').textContent =
      `Принято: точек ${res.count}. Устройство запишет во Flash через 5 с без изменений.`;
    toast('Расписание сохранено', 'ok');
  } catch (e) {
    $('schedSaveState').textContent = 'Ошибка сохранения: ' + e.message;
    toast('Ошибка сохранения расписания: ' + e.message, 'error');
  }
}

// ================================================================ ГРАФИК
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

  // Точки для отрисовки приводятся к общему виду
  //   [ось X, raw, filt, setp, relay, mode]
  // Для суточного режима это часовые агрегаты из /api/graph/history:
  //   [hourIdx, avg, min, max, relaySec, hasData]
  //
  // [v3] Ось X — РЕАЛЬНОЕ ВРЕМЯ, когда оно известно, и uptime, когда нет.
  //
  // Раньше ось всегда была в uptime, и подписи говорили «−3 ч». Это правда,
  // но не та правда, которую ищут: «во сколько было 22 градуса» из uptime не
  // следует вообще, а с RTC и NTP следует точно. Преобразование делается
  // ЗДЕСЬ, на клиенте, и обоснование конкретное:
  //   * кольцо на 24 ч живёт в ОЗУ и всегда относится к текущей сессии, то
  //     есть к одному непрерывному отрезку uptime, — привязка к календарю
  //     через одну точку (сейчас) точна;
  //   * часовые агрегаты в Flash уже привязаны к календарю на устройстве
  //     (baseEpochHour), и hourIdx переживает перезагрузку — поэтому после
  //     перезагрузки график НЕ начинается заново с нуля.
  // Второй источник истины здесь не появляется: epoch берётся из ответа
  // прошивки, а не считается в браузере.
  let pts;
  let useEpoch = false;   // ось в Unix-времени (true) или в uptime (false)
  if (state.range === '6d') {
    const n = state.hours || [];
    if (!n.length) {
      g.fillStyle = C('--fg-dim'); g.font = '12px system-ui'; g.textAlign = 'center';
      g.fillText('история ещё не накоплена (нужен 1 час работы)', w / 2, h / 2);
      return;
    }
    const baseHour = (state.last && state.last.graphBaseEpochHour) || 0;
    // [D-03] Признак привязки от устройства, а не догадка «есть время — значит
    // есть и календарная база»: между появлением времени и первой привязкой
    // (или при смене часового пояса до перепривязки) эти два утверждения
    // расходятся, и подпись оси молча уехала бы на час.
    useEpoch = !!(state.clock.valid && state.last && state.last.graphTimeKnown && baseHour);
    // Календарный час МЕСТНЫЙ (baseEpochHour считается из локального времени
    // в clock.cpp), поэтому для подписи и для оси epoch одинаков: смещение
    // прибавляется только при печати времени, см. timeStr().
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
    // Живая точка справа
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
    // [BUG-040] Раньше здесь всегда было «накопление данных…» — то есть
    // одинаковый текст для двух разных вещей: «данных ещё нет» и «данные
    // есть, но не пришли». Второе вводило в заблуждение и об устройстве,
    // и о самой проблеме.
    const fail = (state.range === '6d') ? state.hoursError : state.graphError;
    g.fillText(fail ? 'не удалось получить график' : 'накопление данных…', w / 2, h / 2);
    return;
  }

  // --- шкалы ---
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

  // --- сетка и подписи оси Y ---
  // Точки приходят в СОТЫХ градуса (raw*100), и вся шкала выше считается
  // в тех же единицах — так дешевле по трафику. Но подпись обязана делить на
  // 100: без этого ось печатала «2575.0» вместо «25.8», и график выглядел
  // сломанным, хотя построение линии было верным.
  g.strokeStyle = C('--line'); g.lineWidth = 1;
  g.fillStyle = C('--fg-dim'); g.font = '10px system-ui'; g.textAlign = 'right'; g.textBaseline = 'middle';
  // Разрядность подписи — по шагу сетки. На узком диапазоне (например
  // 25.0…25.3 °C) шаг меньше 0.1, и одна десятая давала повторы вида
  // «25.1, 25.1, 25.1». Считаем от фактического шага, а не на глаз.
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
  // неизвестном — прежние «N ч назад». Второй вариант НЕ выбрасывается: без
  // RTC и без сети абсолютного времени не существует, и подставлять время
  // браузера означало бы показать дату, которой у устройства нет.
  if (useEpoch) {
    g.fillText(timeStr(t0).slice(0, 5), padL, h - padB + 4);
    g.fillText(timeStr(t1).slice(0, 5), w - padR, h - padB + 4);
    // Дата в середине: за окно в 24 часа смена суток проходит один раз, и
    // без неё «23:30 → 00:30» читается как 30 минут, а не как сутки.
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

  // --- полосы реле (фоном) ---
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

  line(3, C('--setp'), 1.5);          // setpoint
  line(1, C('--raw'), 1.5);           // сырая температура
  line(2, C('--filt'), 2.2);          // filtered

  // --- маркер последней точки ---
  const last = pts[pts.length - 1];
  g.fillStyle = last[4] ? C('--bad') : C('--filt');
  g.beginPath(); g.arc(X(last[0]), Y(last[2]), 3.2, 0, Math.PI * 2); g.fill();
}

function hoursLabel(t) {
  // [A-L1] Подпись считается от ТЕКУЩЕГО времени работы устройства, а не от
  // ширины окна. Раньше аргумент t вообще не использовался: обе подписи оси X
  // получались одинаковыми («−1 дн» слева и «−1 дн» справа), хотя означали
  // разное.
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
    // [BUG-040] Раньше здесь стоял пустой catch с комментарием «график не
    // критичен». Из-за него отказ выборки был неотличим от отсутствия
    // данных: state.graph оставался пустым, график рисовал «накопление
    // данных…», и нигде не было видно, что устройство ответить не смогло.
    state.graphError = (e && e.message) ? e.message : String(e);
    console.warn('График: не удалось получить /api/graph —', state.graphError);
    updateGraphHint();
    drawChart();
  }
}

// [A-L11] Ось X графика — uptime, который переполнялся каждые 49,7 суток
// (millis() — 32-битный счётчик). На переходе через переполнение время
// прыгает с ~4,3 млн секунд в ноль, и линия соединяла конец истории с её
// началом: график выглядел сломанным даже при нормальных данных.
//
// Точки перезагрузки разрывают такой ряд. Отбрасываем всё до последнего
// перехода — то есть оставляем честный фрагмент текущей работы устройства.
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

// Часовые агрегаты из Flash [SPEC §13]. Загружаются только когда выбран
// суточный период: лишний запрос каждую секунду не нужен.
async function loadGraphHistory() {
  try {
    const h = await getJSON('/api/graph/history');
    const hrs = h.hours || [];
    // [A-M2] Страховка на стороне браузера: устройство теперь отдаёт часовые
    // агрегаты по возрастанию hourIdx, но сортировка на клиенте стоит одну
    // строку и снимает зависимость от порядка в ответе — иначе регрессия
    // была бы видна только как «график с зигзагом».
    state.hours = hrs.slice().sort((a, b) => a[0] - b[0]);
    state.hoursError = null;
  } catch (e) {
    state.hours = [];
    // [BUG-040] Как и для суточного кольца: пустой массив здесь означал бы
    // «истории ещё нет», хотя на деле запрос не прошёл.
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
    // запрос означал бы второе место, где живёт история циклов, и возможность
    // показать в таблице не то, что в списках выше.
    state.clock.offsetMin = h.utcOffsetMin || state.clock.offsetMin;
    fillCycleTable(h);
    if (state.last) renderStatus(state.last);
  } catch (e) { /* не критично */ }
}

// [v3] Heating/Cooling history рисуются ТАБЛИЦЕЙ в стиле журнала циклов:
// те же разделители, те же моноширинные цифры. Список с буллитами требовал
// второго оформления, которое со временем разошлось бы с журналом, хотя
// данные одни и те же.
//
// Время показано без даты: колонка на телефоне шириной около 158 px, и
// «02.10 19:56:43» в неё не влезает. Полная дата с секундами уходит в
// подсказку строки, а даты подробно стоят в журнале ниже.
//
// Цикл БЕЗ времени (устройство работало без RTC и без сети) показывается
// прочерком, а не нулевой датой: нулевая дата — это 01.01.1970, то есть
// правдоподобное и неверное значение одновременно.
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
//
// Порядок — от свежих к старым, чередуя нагрев и остывание. Раздельно по
// типам (как в списках выше) время не читается: журнал отвечает на вопрос
// «что происходило вечером», а не «сколько обычно длится нагрев».
//
// Цикл БЕЗ времени (устройство работало без RTC и без сети) показывается с
// прочерками, а не с нулевой датой: нулевая дата — это 01.01.1970, то есть
// правдоподобное и неверное значение одновременно.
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
      // Длительность берётся из `seconds`, а не из строки `duration`
      // устройства: там целые минуты, и цикл 170 секунд показывался как
      // «2 min» — то есть на минуту короче того, что длился на самом деле.
      // С секундами расхождения быть не может: это тот же источник, из
      // которого SENSOR_BACKUP берёт длительность фазы.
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

  // Почему часть строк без даты — показываем, а не прячем: иначе выглядело бы
  // так, будто циклов было меньше, чем на самом деле.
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

// ================================================================ НАСТРОЙКИ
function setInput(name, value) {
  const r = $(name), n = $(`${name}Num`);
  if (r && document.activeElement !== r) r.value = value;
  if (n && document.activeElement !== n) n.value = Number(value).toFixed(2);
}

let saveTimer = null;
function scheduleSave(field) {
  // [A-M6] Запоминаем, ЧТО именно изменено локально. Раньше doSave()
  // отправлял {setpoint, hysteresis, k, autoMode} целиком — из локального,
  // то есть потенциально устаревшего вида. При живом WebSocket окно
  // рассинхронизации около секунды, в деградированном режиме (опрос) — до
  // 30 с, и изменение, сделанное на другом устройстве, затиралось молча.
  state.localDirty.add(field);
  state.settingsDirtyLocal = true;
  $('saveState').textContent = 'Изменение ожидает сохранения…';
  clearTimeout(saveTimer);
  saveTimer = setTimeout(doSave, 500);   // клиентский debounce 0.5 с
}

async function doSave() {
  // [A-M6] Тело формируется ТОЛЬКО из локально изменённых полей.
  // autoMode входит в список, только если его реально переключали: иначе
  // приведение всех полей к целым здесь же затирало бы правку флажка.
  const body = {};
  if (state.localDirty.has('setpoint'))   body.setpoint = parseFloat($('setpoint').value);
  if (state.localDirty.has('hysteresis')) body.hysteresis = parseFloat($('hysteresis').value);
  if (state.localDirty.has('k'))          body.k = parseFloat($('k').value);
  if (state.localDirty.has('autoMode'))   body.autoMode = $('autoMode').checked;

  if (!Object.keys(body).length) {         // нечего отправлять
    state.settingsDirtyLocal = false;
    return;
  }

  try {
    const res = await putJSON('/api/settings', body);
    state.settingsDirtyLocal = false;
    // [A-M6] Поля, принятые устройством, больше не «локально изменённые»:
    // иначе следующая правка любого поля отправила бы и их повторно.
    state.localDirty.clear();
    const cur = `${res.settings.setpoint} / ${res.settings.hysteresis} / ${res.settings.k}`;
    // [BUG-004] Раньше здесь стояло «Сохранено. Запись во Flash произойдёт
    // через 5 с…» — то есть само себе противоречие: сказано, что
    // сохранено, и тут же, что ещё не записано. Настройки в этот момент
    // уже действуют (реле ими управляет), но ещё не пережили перезагрузку.
    //
    // Теперь разделяем эти два состояния и подтверждаем запись фактом:
    // ждём 5 с плюс запас и спрашиваем у устройства, сбросился ли флаг
    // settingsDirty. Только после этого говорим «сохранено».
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

  // --- экспорт данных ---
  // Ссылка, а не fetch: браузер сам сохранит файл, и не нужно держать
  // в памяти большой JSON. Подсказка обновляется, чтобы пользователь
  // знал, что файл действительно ушёл.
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

  // --- период графика ---
  $('range24').addEventListener('click', () => setRange('24h'));
  $('range6d').addEventListener('click', () => setRange('6d'));

  // [v3] Расписание. Правка полей идёт в state.sched.points и НИКУДА не
  // отправляется, пока пользователь не нажмёт «Сохранить»: PUT отправляет всю
  // серию одним запросом, и устройство делает одну запись в Flash. Автосохранение
  // по каждому нажатию клавиши означало бы запись на каждый символ.
  $('schedPoints').addEventListener('input', (ev) => {
    const row = ev.target.closest('.sched-pt');
    if (!row) return;
    const i = parseInt(row.dataset.i, 10);
    if (isNaN(i) || !state.sched.points[i]) return;
    if (ev.target.classList.contains('sp-min')) {
      // Неверное время (пусто или «ab:cd») даёт null, и точка помечается
      // min: null: сохранение её не пропустит, а поле покажет «--:--».
      // Молча игнорировать нельзя — точка выпала бы из расписания незаметно.
      state.sched.points[i].minute = parseMinStr(ev.target.value);
    } else if (ev.target.classList.contains('sp-val')) {
      state.sched.points[i].setpoint = Math.round(parseFloat(ev.target.value) * 100);
    }
    markScheduleDirty();
  });
  // Удаление точки. Спрашиваем, и спрашиваем с указанием КАКОЙ именно точки:
  // восемь похожих строк, и вопрос без названия приводит к нажатию «ОК» не
  // глядя. Двойное нажатие не удалит две соседние точки — askConfirm()
  // возвращает тот же промис, пока окно открыто.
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

  // [A-H2] Снятие OTA-блокировки из баннера. Отдельная кнопка нужна
  // потому, что баннер виден и после перезагрузки страницы — то есть
  // когда модальное окно обновления уже закрыто, а блокировка по таймауту
  // ещё не истекла.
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
    // [A-M6] При загрузке страницы локальных правок ещё нет — сбрасываем
    // и список, иначе первый же пустой doSave() отправил бы старые поля.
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
  } catch (e) { /* не критично */ }
}

// ================================================================ WEBSOCKET
// [BUG-034] Состояние связи выводится из ДВУХ независимых признаков:
// открыт ли живой канал (WebSocket) и отвечает ли устройство по HTTP.
//
// Раньше «offline» ставился по любому из них, и это давало ложь в обе
// стороны. Наблюдалось: устройство живо, данные передаются, ползунок
// меняется на всех вкладках — а индикатор писал «offline». Причина была
// в том, что устройство не могло выдать все 4 слота WebSocket и отвечало
// новым клиентам «503», что браузер выглядит так же, как обрыв сети.
//
// Теперь «offline» означает ровно «устройство не отвечает», а «polling» —
// «отвечает, но живого канала нет». Второе и было у вас на телефоне.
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
  //
  // Раньше connectWS() безусловно создавал новый сокет, а вызывалась она при
  // каждом выходе вкладки из сна, по каждому onclose и при старте. Старый
  // сокет при этом не закрывался: state.ws перезаписывался, а onmessage и
  // onclose оставались живыми. «Призраки» занимали слоты ESP (их 8) и
  // дублировали кадры; девятый клиент получал 503 и выглядел для браузера
  // как обрыв сети.
  if (state.ws && (state.ws.readyState === WebSocket.OPEN ||
                   state.ws.readyState === WebSocket.CONNECTING)) return;

  // Старый закрытый/умерший сокет убираем целиком, иначе его обработчики
  // продолжат жить и плодить переподключения.
  if (state.ws) {
    state.ws.onmessage = null;
    state.ws.onclose = null;
    state.ws.onerror = null;
    try { state.ws.close(); } catch (e) { /* ignore */ }
    state.ws = null;
  }

  let ws;
  try {
    ws = new WebSocket(`ws://${location.hostname}:81/`);
  } catch (e) {
    applyLink();          // [BUG-034] решение принимает applyLink()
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
    // [5.1] Сразу после рукопожатия устройство присылает короткий кадр
    // {"snap":1,"refetch":1} — просьбу обновить полный снимок.
    //
    // Раньше снимок ждал либо refreshAll() (гонка с открытием сокета:
    // ответ приходил до первого кадра, и интерфейс оставался пустым), либо
    // первого 30-секундного опроса. Запрос уходит строго после
    // рукопожатия, и любой живой кадр, пришедший раньше ответа, будет
    // перезаписан свежим документом — гонки не остаётся.
    if (d.snap) { httpAlive = true; refreshStatus(); return; }
    applyLive(d);
  };

  ws.onclose = () => {
    // Закрытие «призрака» (не нашего сокета) не должно плодить reconnect.
    if (ws !== state.ws) return;
    applyLink();
    // [3.2] Возврат к опросу при обрыве живого канала. startPolling() раньше
    // вызывался только из init() через 6 с, то есть ровно в первые секунды
    // после загрузки страницы. Обрыв на десятой минуте оставлял интерфейс без
    // единого обновления до следующего полного снимка — и окно устаревания
    // состояния реле и уставки растягивалось до 30 с.
    state.wsFails = (state.wsFails || 0) + 1;
    startPolling();
    scheduleReconnect();
  };
  ws.onerror = () => { try { ws.close(); } catch (e) { /* ignore */ } };
}

function scheduleReconnect() {
  // [A-M5] Один запланированный перезапуск на всю очередь: без флага
  // два параллельных onclose (сокет и его «призрак») планировали бы по
  // отдельному таймеру и плодили сокеты.
  if (state.wsPending) return;
  state.wsPending = true;
  const delay = state.wsRetry;                       // backoff 1с → 2с → 4с … 10с
  state.wsRetry = Math.min(state.wsRetry * 2, 10000);
  clearTimeout(state.wsRetryTimer);
  state.wsRetryTimer = setTimeout(() => {
    state.wsPending = false;
    connectWS();
  }, delay);
}

function applyLive(d) {
  // Живые данные приходят компактными ключами (см. buildWsMessage в web.cpp).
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
    // [BUG-036] Длительности последних циклов приходят живьём. Раньше они
    // тянулись из кэшированного снимка /api/status, который при живом
    // WebSocket не обновляется, — блок «Циклы» перерисовывался каждую
    // секунду одним и тем же устаревшим числом и менялся только после
    // перезагрузки страницы.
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
      // [BUG-044] Признак замороженной фазы приходит ЖИВЫМ: из снимка он
      // отставал бы на 30 с, а именно здесь пользователь смотрит на часы,
      // которые не идут.
      suspended: d.bs !== undefined ? !!d.bs : false,
      // [C-02] Три поля причины. Из снимка они отставали бы на 30 с, а при
      // живом WebSocket снимок не обновляется вовсе — показание «последнее
      // измерение 5 минут назад» застыло бы на моменте загрузки страницы и
      // выдавало бы себя за живое.
      coldStart: d.bc !== undefined ? !!d.bc : false,
      lastTempValid: d.bv !== undefined ? !!d.bv : false,
      // В кадре возраст в минутах (экономим байты: в резерве он растёт
      // сутками). Секунды из снимка не подменяем: смешивать две единицы в
      // одном поле означало бы показать «0 минут» вместо «31 секунда» без
      // единого признака, откуда взято число.
      lastTempAgeMinutes: d.bl,
    },
    // [DEBUG] uptimeSeconds берём из кадра (bt), а не из кэша снимка:
    // при живом WebSocket снимок /api/status не обновляется, и без этого
    // метка сборки в подвале показывала бы время на момент загрузки
    // страницы — то есть выглядела бы «зависшей».
    system: last ? { ...last.system, uptimeSeconds: d.bt } : undefined,
    // [M-03 п.4] Куча живым кадром (hf, байты). Раньше она бралась из снимка и
    // обновлялась раз в 30 с, то есть выглядела живой, будучи устаревшей.
    ...(d.hf !== undefined ? { liveHeapBytes: d.hf } : {}),
    wifi: last ? last.wifi : undefined,
    sensors: last ? last.sensors : undefined,
    interruptedCycleSeconds: last ? last.interruptedCycleSeconds : 0,
  };

  // Показания датчиков обновляем, когда их нет в полном снимке.
  // [BUG-037] Раньше отсюда брались только признаки достоверности, а сами
  // температуры датчиков оставались в кэшированном снимке /api/status и не
  // менялись при живом WebSocket — блоки «Датчик 1/2» показывали число на
  // момент загрузки страницы. Теперь s0t/s1t приходят в каждом кадре.
  // [A-L3] s0/s1 — это «на этом тике есть достоверное значение», а s0o/s1o —
  // «канал назначен и в сети». Раньше online выводился из valid, из-за
  // чего состояние «нет данных» было недостижимо, а счётчик отказов
  // застывал до 30-секундного снимка.
  if (merged.sensors) {
    merged.sensors.valid0  = !!d.s0;
    merged.sensors.valid1  = !!d.s1;
    merged.sensors.raw0    = d.s0t;
    merged.sensors.raw1    = d.s1t;
    merged.sensors.online0 = d.s0o !== undefined ? !!d.s0o : !!d.s0;
    merged.sensors.online1 = d.s1o !== undefined ? !!d.s1o : !!d.s1;
    if (d.s0f !== undefined) merged.sensors.failures0 = d.s0f;
    if (d.s1f !== undefined) merged.sensors.failures1 = d.s1f;
    // [BUG-043] Занятость канала приходит ЖИВЫМ кадром. Раньше она бралась
    // только из 30-секундного снимка, и карточка датчика смешивала живые
    // температуры с устаревшим снимком: получалось «26.38 °C» рядом с «вставьте
    // датчик». Вердикт карточки строится на этом поле, поэтому расхождение
    // больше невозможно.
    if (d.sl0 !== undefined) merged.sensors.slot0 = d.sl0;
    if (d.sl1 !== undefined) merged.sensors.slot1 = d.sl1;
  }
  // ВАЖНО: обновляем и верхнеуровневые sensor0/sensor1. Раньше они брались
  // только из /api/status, то есть в режиме WebSocket (раз в секунду) не
  // обновлялись вовсе — уведомление о потере датчика не сработало бы
  // именно тогда, когда оно нужнее всего.
  merged.sensor0 = !!d.s0;
  merged.sensor1 = !!d.s1;
  // [8.3 п.3] Живые признаки «канал в сети» отдельными верхнеуровневыми
  // полями: на них смотрит уведомление о потере датчика, и раньше оно
  // опиралось на valid, который меняется каждый тик.
  merged.s0o = d.s0o !== undefined ? !!d.s0o : !!d.s0;
  merged.s1o = d.s1o !== undefined ? !!d.s1o : !!d.s1;
  // [A-L5] Причины принудительного выключения реле теперь приходят в живом
  // кадре (fo/ol), а не только в 30-секундном снимке: иначе при живом
  // WebSocket до 30 секунд не было видно, ПОЧЕМУ реле выключено.
  merged.relayForcedOff = !!d.fo;
  merged.otaLocked      = !!d.ol;
  // [A-H1] Расхождение датчиков.
  merged.divergenceSeconds = d.dv !== undefined ? d.dv : 0;
  merged.outlierChannel    = d.do !== undefined ? d.do : -1;
  // [8.3 п.5] Причина перехода между режимами в живом кадре (lr). Без неё
  // тост выбирался по самому режиму, и ложный трип stuck-детектора был
  // неотличим от отказа шины.
  merged.lastReason = d.lr !== undefined ? d.lr : merged.lastReason;
  // [8.3 п.7] Принудительная проверка охлаждением (sv). Приходит живым,
  // потому что это длится 15 минут — из 30-секундного снимка заметить
  // момент начала и конца нельзя.
  merged.stuckVerifying = d.sv !== undefined ? !!d.sv : !!merged.stuckVerifying;

  // [v3] Время и расписание — живым кадром.
  //
  // Время (cv/ce) обязано быть живым: после полуночи или после смены уставки
  // по расписанию снимок раз в 30 с показывал бы вчерашнюю дату рядом с
  // сегодняшним решением регулятора. Источник времени (строка «NTP»/«RTC») в
  // кадре не помещается по разумной цене и меняется раз в полгода, поэтому он
  // остаётся в снимке — это осознанный разный ритм, а не забывчивость.
  if (d.cv !== undefined) merged.clockLiveValid = !!d.cv;
  if (d.ce !== undefined) merged.clockLiveEpoch = d.ce;

  // Расписание: as — действующая уставка (sp остаётся ручной), sc — состояние,
  // nc — ближайшая смена. Расписание меняет уставку по часам, и из снимка
  // раз в 30 с карточка показывала бы «следующая смена 08:00» ещё полминуты
  // после того, как уставка уже сменилась.
  if (d.as !== undefined) {
    merged.activeSetpoint = d.as;
    merged.schedule = {
      ...((last && last.schedule) || {}),
      activeSetpoint: d.as,
      // [D-02] sc = 3 — время есть, но не подтверждено (RTC стоял без
      // батарейки). Раньше всё, что не 0 и не 2, попадало в 'active', и
      // интерфейс показывал действующее расписание при негодном времени.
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

// ================================================================ РЕЗЕРВНЫЙ ОПРОС
function startPolling() {
  if (state.pollTimer) return;
  state.pollTimer = setInterval(() => {
    getJSON('/api/status').then(renderStatus).catch(() => {});
  }, 5000);
}
function stopPolling() {
  if (state.pollTimer) { clearInterval(state.pollTimer); state.pollTimer = null; }
}

// [BUG-038] Раз в 30 секунд обновляем ПОЛНЫЙ снимок статуса даже при живом
// WebSocket. Раньше он обновлялся только на загрузке страницы, а при живом
// сокете refreshAll() не вызывается вовсе. Из-за этого поля, которых нет в
// живом сообщении, молча тянулись из кэша и застывали, хотя блоки
// перерисовывались каждый кадр: уже найдено так у «Циклов» [BUG-036] и
// «Датчиков» [BUG-037], а по тому же пути идут relayForcedOff, счётчики
// NVS, freeHeap, RSSI и состояние сети.
//
// Один запрос раз в 30 с вместо остановки обновлений вовсе: при живом
// WebSocket он несёт ровно те поля, которых в кадре нет.
async function refreshStatus() {
  try {
    const s = await getJSON('/api/status');
    httpAlive = true;
    state.last = s;          // чтобы applyLive() мержил от свежего снимка
    renderStatus(s);
    drawChart();             // живая точка графика считается от uptime
    applyLink();
  } catch (e) {
    httpAlive = false;
    applyLink();
  }
}

async function refreshAll() {
  try {
    const [s, g] = await Promise.all([getJSON('/api/status'), getJSON('/api/graph')]);
    httpAlive = true;   // [BUG-034] устройство отвечает
    state.graphInterval = g.intervalSec || 300;
    // [BUG-040] dropWrapped() обязателен и здесь. refreshAll() зовётся при
    // загрузке страницы и переподключении сокета — то есть сразу после
    // перезагрузки устройства, когда uptime начинается с нуля. Раньше этот
    // путь срез пропускал, и линия соединяла конец истории с её началом.
    state.graph = dropWrapped(g.points || []);
    state.graphError = null;
    renderStatus(s);
    loadHistory();
    applyLink();       // [BUG-034] признак «отвечает» обновлён выше
  } catch (e) {
    // [BUG-034] Признак «устройство отвечает» обновляется здесь же, и
    // индикатор считается из обоих сигналов целиком. Раньше при ошибке
    // запроса безусловно ставился «offline», даже когда WebSocket был
    // открыт и только что прислал живые данные.
    httpAlive = false;
    // [BUG-040] Причина провала показывается, а не теряется. Заметим честно
    // ограничение этого места: Promise.all общий, поэтому провал одного
    // запроса (/api/status) отменяет и запись графика, даже если /api/graph
    // пришёл целиком. Через 30 с это чинит loadGraph(); здесь только
    // устраняем молчание.
    state.graphError = (e && e.message) ? e.message : String(e);
    console.warn('Снимок: не удалось получить /api/status + /api/graph —', state.graphError);
    updateGraphHint();
    applyLink();
  }
}

// ================================================================ СЕТЬ
// После сохранения настроек Wi-Fi устройство может подключаться до 30 с.
// Пользователь должен видеть ход дела, иначе кажется, что кнопка не сработала.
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
        // Перечитываем форму: там теперь реальный SSID.
        loadWifiForm();
        return;
      }
      box.textContent = `Подключение к «${w.ssid}»… ${Math.round(waited / 1000)} с ` +
                        `(${(w.state || '').toLowerCase()})`;
      if (w.fails > 0 && w.wlStatus && w.wlStatus !== 'IDLE' && w.wlStatus !== 'скан завершён') {
        box.textContent += ` — последняя ошибка: ${w.wlStatus} (попыток: ${w.fails})`;
      }
    } catch (e) {
      // Устройство пересоздаёт сетевой стек при смене режима, и на пару
      // секунд пропадает. Это НЕ признак неудачи: если сеть уже включена,
      // страница просто недоступна по адресу точки доступа.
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
  // Опрос: скан на ESP асинхронный, поэтому ответ может прийти не сразу.
  // Во время сканирования точка доступа почти не отвечает (чип перебирает
  // каналы), поэтому потерянные опросы — норма, а не ошибка: продолжаем.
  for (let attempt = 0; attempt < 20; attempt++) {
    try {
      const r = await getJSON('/api/wifi/scan');
      if (!r.scanning) {
        fillNetworks(r.networks || []);
        // «scan failed» — это НЕ «сети нет»: чип отказал запускать скан
        // (например, занятая точка доступа). Формулировка не должна
        // подталкивать искать несуществующую сеть.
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
  // Сеть может иметь одинаковое имя на разных каналах — оставляем
  // только лучшую по сигналу.
  const best = new Map();
  for (const n of list) {
    const prev = best.get(n.ssid);
    if (!prev || n.rssi > prev.rssi) best.set(n.ssid, n);
  }
  const items = [...best.values()].sort((a, b) => b.rssi - a.rssi);

  // datalist: значение в поле остаётся тем, что ввёл пользователь,
  // а подсказки показывают найденные сети с уровнем сигнала.
  box.innerHTML = items.map((n) => {
    // Символы заданы escape-последовательностями: в исходнике они были
    // UTF-8 литералами, и любая неаккуратная перекодировка файла ломала
    // подсказку списка сетей. Unicode escape переживает любой редактор.
    const lock = n.secure ? '\u{1F512}' : '';            // 🔒
    const bars = n.rssi > -60 ? '\u2582\u2584\u2586'     // ▂▄▆
                : (n.rssi > -75 ? '\u2582\u2584'          // ▂▄
                                : '\u2582');              // ▂
    return `<option value="${n.ssid}">${lock} ${bars} ${n.rssi} dBm, канал ${n.channel}</option>`;
  }).join('');

  // Запоминаем канал каждой сети: его нужно передать при сохранении,
  // чтобы ESP8266 держал точку доступа и STA на одном канале.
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
  // Канал выбранной сети: ESP8266 не может держать точку доступа и
  // подключение к роутеру на разных каналах — при расхождении связь рвётся.
  const body = { ssid, hostname: host };
  if (state.netChannels && state.netChannels[ssid]) {
    body.staChannel = state.netChannels[ssid];
  }
  // Ключ password шлём ТОЛЬКО если поле непустое или это явно открытая сеть.
  // Иначе устройство сохранит прежний пароль: показывать его в форме нельзя,
  // и пустая строка затирала бы рабочий пароль (устройство переставало
  // подключаться после сохранения без ввода пароля).
  if (pass) {
    body.password = pass;
  } else if ($('wifiOpen').checked) {
    body.password = '';
  }
  st.textContent = 'Сохранение…';
  try {
    await putJSON('/api/settings', body);
    // Разделяем «сохранено» и «подключено»: это разные события, и раньше
    // пользователь не мог понять, какое из них произошло.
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
    // Показываем, сохранён ли пароль, и подсказываем, что пустое поле
    // означает «оставить прежний», а не «стереть».
    $('passHint').textContent = w.hasPassword
      ? 'Пароль сохранён. Оставьте поле пустым, чтобы не менять его.'
      : 'Пароль не задан. Введите его или отметьте «сеть без пароля».';
  } catch (e) { /* не критично */ }
}

// ================================================================ СМЕНА СЕТИ
// [BUG-026] Кнопка «Изменить сеть» в карточке Service.
//
// Карточка «Сеть Wi-Fi» скрыта, пока пользователь зашёл через роутер, а
// точка доступа в этом случае погашена. Этот обработчик возвращает её:
// устройство поднимает точку, а мы показываем адрес и пароль, потому что
// после смены адреса браузер потеряет связь с интерфейсом.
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

// ================================================================ ПАРОЛЬ
// Кнопка «Показать» переключает видимость символов. Без неё ввод пароля
// на телефоне приходится проверять вслепую, а опечатка даёт лишь
// «ошибка входа» спустя десятки секунд.
// Возвращаем фокус в поле: на мобильных смена типа input сбрасывает
// клавиатуру, и продолжать ввод без неё невозможно.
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
    inp.setSelectionRange(n, n);   // курсор в конец, а не в начало
  } catch (e) { /* не все браузеры поддерживают для password */ }
}

// ================================================================ СТАРТ
function init() {
  bindSettings();
  loadSettings();
  // [v3] Расписание грузится один раз при старте и дальше обновляется тем же
  // 30-секундным тактом. Отдельного таймера нет намеренно: два таймера на
  // один и тот же ресурс — это два места, где может разойтись состояние.
  loadSchedule();
  refreshAll();

  $('btnScan').addEventListener('click', scanWifi);
  $('btnWifiSave').addEventListener('click', saveWifi);
  $('btnShowPass').addEventListener('click', togglePassVisibility);
  $('btnChangeWifi').addEventListener('click', changeWifi);

  // [BUG-003] Страница обновления ведёт на GET /update, который теперь тоже
  // требует токена. Обычный переход не умеет слать заголовок, поэтому
  // запрашиваем страницу через fetch и показываем в модальном окне: токен не
  // попадает в URL и в историю браузера.
  //
  // Элемент — кнопка, а не ссылка: переход всё равно отменяется, а ссылка
  // отличалась подчёркиванием и читалась как отдельный элемент, а не как
  // часть блока Service. preventDefault() оставлен на случай возврата href.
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

  loadWifiForm();
  connectWS();

  // Если WebSocket так и не поднялся — переходим на резервный опрос,
  // чтобы интерфейс оставался живым. Состояние показываем через
  // applyLink(): устройство-то отвечает, значит «offline» здесь неправда.
  //
  // [A-M5/3.2] Дополнительно гарантируем переподключение: сокет может
  // остаться в состоянии CONNECTING навсегда (порт закрыт брандмауэром,
  // но TCP-молчание не прерывается), и onclose тогда не сработает вовсе.
  setTimeout(() => {
    if (!state.ws || state.ws.readyState !== WebSocket.OPEN) {
      startPolling();
      applyLink();
      scheduleReconnect();
    }
  }, 6000);

  // Перерисовка при изменении размера окна / темы
  let rt = null;
  window.addEventListener('resize', () => {
    clearTimeout(rt); rt = setTimeout(drawChart, 120);
  });
  if (window.matchMedia) {
    window.matchMedia('(prefers-color-scheme: dark)').addEventListener?.('change', () => drawChart());
  }

  // Периодическое обновление редких блоков
  // [BUG-038] refreshStatus() добавлен сюда же, а не отдельным таймером:
  // один такт в 30 с вместо трёх, и он совпадает с обновлением истории.
  setInterval(() => {
    loadHistory();
    loadGraph();
    loadSchedule();
    refreshStatus();
    // [A-M5/3.2] Страховка переподключения раз в такт. Сокет, застрявший в
    // CONNECTING, не вызывает onclose, поэтому без этого он мог бы
    // «зависнуть» навсегда и интерфейс остался бы на резервном опросе.
    if (state.ws && state.ws.readyState === WebSocket.OPEN) stopPolling();
    else scheduleReconnect();
  }, 30000);

  // Не даём странице «засыпать» на мобильных
  document.addEventListener('visibilitychange', () => {
    if (document.visibilityState === 'visible') { connectWS(); refreshAll(); }
  });
}

document.addEventListener('DOMContentLoaded', init);

