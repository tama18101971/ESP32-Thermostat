'use strict';
// [L-03] Все страницы-модули одним файлом. СОБИРАЕТСЯ АВТОМАТИЧЕСКИ из
// data32/{climate,graph,history,schedule,sensors,system}.js скриптом
// scripts/gzip_data.py при каждой сборке образа FS (и вручную:
// python scripts/gzip_data.py). НЕ РЕДАКТИРОВАТЬ — правится источник
// в data32/, этот файл перезаписывается.
//
// ЗАЧЕМ ОДИН ФАЙЛ. ESP8266 принимает ОДНО соединение за раз, и очередь
// lwIP вмещает 5 SYN'ов. Шесть отдельных модулей + index.html + style.css
// + app.js — это девять одновременных запросов: седьмой и следующие в порт
// не доходят вовсе, и раздел интерфейса остаётся нерабочим. Одним файлом
// страницы запрашиваются одним соединением, а не шестью.
//
// ПОВЕДЕНИЕ НЕ МЕНЯЕТСЯ. Каждый модуль — IIFE, который вызывает
// TH.register(): ни один не оставляет имён в общей области, поэтому
// склейка безопасна.

// ---- climate.js ----
'use strict';
// Страница «Климат» (UI 3.x): ручная уставка, гистерезис, K, регулирование.
// Показывает РУЧНУЮ и ДЕЙСТВУЮЩУЮ уставки раздельно: если расписание меняет
// уставку, ползунок всё равно остаётся ручным, и это должно быть видно.
// Контракт: PUT /api/settings {setpoint|hysteresis|k|autoMode} — частичный,
// ответ содержит применённые значения; запись во Flash — через 5 с без правок.
(function () {
  const T = window.TH;
  let root = null;
  let saveTimer = null;
  const localDirty = new Set();
  let settingsDirtyLocal = false;
  let limits = null;

  const q = (id) => root && root.querySelector('#' + id);

  function setInput(name, value) {
    const r = q(name), n = q(name + 'Num');
    if (r && document.activeElement !== r) r.value = value;
    if (n && document.activeElement !== n) n.value = Number(value).toFixed(2);
  }

  function markSave() { settingsDirtyLocal = true; if (q('saveState')) T.setText(q('saveState'), 'Изменение ожидает сохранения…'); }

  function scheduleSave(field) {
    localDirty.add(field);
    markSave();
    clearTimeout(saveTimer);
    saveTimer = setTimeout(doSave, 500);
  }

  async function doSave() {
    const body = {};
    if (localDirty.has('setpoint')) body.setpoint = parseFloat(q('setpoint').value);
    if (localDirty.has('hysteresis')) body.hysteresis = parseFloat(q('hysteresis').value);
    if (localDirty.has('k')) body.k = parseFloat(q('k').value);
    if (localDirty.has('autoMode')) body.autoMode = q('autoMode').checked;
    if (!Object.keys(body).length) { settingsDirtyLocal = false; return; }
    try {
      const res = await T.putJSON('/api/settings', body);
      settingsDirtyLocal = false;
      localDirty.clear();
      const cur = `${res.settings.setpoint} / ${res.settings.hysteresis} / ${res.settings.k}`;
      T.setText(q('saveState'), `Применено (${cur}). Запись во Flash через 5 с…`);
      setTimeout(async () => {
        try {
          const st = await T.getJSON('/api/status');
          T.setText(q('saveState'), st.system.settingsDirty
            ? `Не записано во Flash (устройство сообщает об отказе; ${cur}). Смотрите журнал.`
            : `Сохранено во Flash (${cur}).`);
        } catch (e) {
          T.setText(q('saveState'), `Применено (${cur}). Состояние записи проверить не удалось.`);
        }
      }, 6500);
    } catch (e) {
      T.setText(q('saveState'), 'Ошибка сохранения: ' + e.message);
    }
  }

  function applyLimits() {
    if (!limits) return;
    T.setText(q('setpointHint'), `${limits.setpointMin} … ${limits.setpointMax} °C`);
    T.setText(q('hysteresisHint'), `${limits.hysteresisMin} … ${limits.hysteresisMax} °C`);
    T.setText(q('kHint'), `${limits.kMin.toFixed(2)} … ${limits.kMax.toFixed(2)}`);
  }

  function bindRange(name) {
    const r = q(name), n = q(name + 'Num');
    const onChange = (v) => {
      const clamped = Math.min(parseFloat(r.max), Math.max(parseFloat(r.min), v));
      if (!isNaN(clamped)) { r.value = clamped; n.value = clamped.toFixed(2); scheduleSave(name); }
    };
    r.addEventListener('input', () => { n.value = parseFloat(r.value).toFixed(2); scheduleSave(name); });
    n.addEventListener('input', () => { const v = parseFloat(n.value); if (!isNaN(v)) { r.value = v; scheduleSave(name); } });
    r.addEventListener('change', () => onChange(parseFloat(r.value)));
    n.addEventListener('change', () => onChange(parseFloat(n.value)));
  }

  function activeNote(s) {
    const manual = (typeof s.setpoint === 'number') ? s.setpoint : null;
    const active = T.activeSetpointOf(s);
    // Расписание ведёт уставку (sc = active) — ручная уставка не действует, и
    // ползунок с полом выключаются, а причина объясняется под ними. Иначе
    // ползунок двигается, значение в поле меняется, в ответ — тишина: ручная
    // уставка применена, но её перебивает расписание.
    const off = T.scheduleOverrides(s);
    const note = q('setpointActiveNote');
    if (note) {
      if (off && manual !== null && active !== null) {
        note.hidden = false;
        note.innerHTML = `Расписание ведёт уставку: сейчас действует `
          + `<b>${active.toFixed(2)} °C</b>, ручная <b>${manual.toFixed(2)} °C</b> `
          + `не применяется — ползунок и поле отключены до выключения расписания. `
          + `<a href="#/schedule">Расписание →</a>`;
      } else {
        note.hidden = true;
      }
    }
    const r = q('setpoint'), n = q('setpointNum');
    if (r) r.disabled = off;
    if (n) n.disabled = off;
    const act = q('activeSp');
    if (act) T.setText(act, (active === null ? '—' : active.toFixed(2) + ' °C'));
  }

  function mount(el) {
    root = el;
    root.innerHTML = `
      <section class="card span2" id="climateCard">
        <h2>Управление отоплением</h2>

        <div class="ctrl switch">
          <label for="autoMode">Регулирование (автоматический режим)</label>
          <input type="checkbox" id="autoMode" class="toggle" role="switch" checked>
        </div>
        <div class="row small">Выкл — реле удерживается выключенным, фазы резервного
          режима замораживаются. Это «ручной OFF», а не пауза одного цикла.</div>

        <div class="ctrl">
          <label for="setpoint">Ручная уставка <span class="hint" id="setpointHint">10 … 30 °C</span></label>
          <div class="ctrl-row">
            <input type="range" id="setpoint" min="10" max="30" step="0.01" value="25" aria-label="Ручная уставка, ползунок">
            <input type="number" id="setpointNum" min="10" max="30" step="0.01" value="25.00" aria-label="Ручная уставка, значение">
          </div>
        </div>

        <div class="stat-row"><span class="k">Действующая уставка</span><span class="v" id="activeSp">—</span></div>
        <div class="row small" id="setpointActiveNote" hidden></div>

        <div class="ctrl">
          <label for="hysteresis">Гистерезис <span class="hint" id="hysteresisHint">0.10 … 2.00 °C</span></label>
          <div class="ctrl-row">
            <input type="range" id="hysteresis" min="0.1" max="2" step="0.01" value="0.5" aria-label="Гистерезис, ползунок">
            <input type="number" id="hysteresisNum" min="0.1" max="2" step="0.01" value="0.50" aria-label="Гистерезис, значение">
          </div>
        </div>

        <div class="ctrl">
          <label for="k">K — скорость изменения <span class="hint" id="kHint">0.00 … 1.00</span></label>
          <div class="ctrl-row">
            <input type="range" id="k" min="0" max="1" step="0.01" value="0.5" aria-label="K, ползунок">
            <input type="number" id="kNum" min="0" max="1" step="0.01" value="0.50" aria-label="K, значение">
          </div>
        </div>

        <div class="row small" id="saveState">Изменения сохраняются в Flash через 5 с после последнего изменения.</div>
      </section>`;

    bindRange('setpoint');
    bindRange('hysteresis');
    bindRange('k');
    q('autoMode').addEventListener('change', () => scheduleSave('autoMode'));

    if (T.state.last) live(T.state.last);
    loadSettings();
  }

  async function loadSettings() {
    try {
      const s = await T.getJSON('/api/settings');
      settingsDirtyLocal = false;
      localDirty.clear();
      setInput('setpoint', s.setpoint);
      setInput('hysteresis', s.hysteresis);
      setInput('k', s.k);
      if (q('autoMode')) q('autoMode').checked = !!s.autoMode;
      limits = s.limits || null;
      T.state.limits = limits;
      applyLimits();
    } catch (e) { }
  }

  function live(s) {
    if (!root) return;
    activeNote(s);
    if (!settingsDirtyLocal) {
      setInput('setpoint', s.setpoint);
      setInput('hysteresis', s.hysteresis);
      setInput('k', s.k);
      if (q('autoMode') && document.activeElement !== q('autoMode')) q('autoMode').checked = !!s.autoMode;
    }
  }

  function unmount() { clearTimeout(saveTimer); root = null; }

  T.register('climate', { mount, unmount, live });
})();

// ---- graph.js ----
'use strict';
// Страница «График» (UI 3.x). Данные грузятся ТОЛЬКО при открытии страницы
// (/api/graph — 5-минутные точки из ОЗУ, /api/graph/history — часовые
// агрегаты из Flash), а не на «Главной»: там их вес был бы мёртвым грузом.
// Формат точек: [uptime|hourIdx, raw*100, filt*100, setp*100, relay, mode] —
// целочисленные сотые градуса (соглашение проекта ради трафика).
(function () {
  const T = window.TH;
  let root = null;
  let graph = [];
  let graphInterval = 300;
  let hours = [];
  let range = '24h';
  let graphError = null;
  let hoursError = null;
  let timer = null;
  let lastDraw = 0;
  let resizeHandler = null;

  const q = (id) => root && root.querySelector('#' + id);

  // Ниже порога обрыва line() (-1000): «значения нет — линию рвать».
  // Пустой час приезжает нулями с hasData = 0, а маркер NO_DATA (-32768) в
  // JSON не отдаётся вовсе, так что маркер разрыва держим свой.
  const NO_TEMP = -2000;

  // Активный источник — BLE. В 24-часовом кольце слот raw хранит вход
  // регулятора (meassured_), то есть именно активный источник, а слот filt —
  // среднее DS18B20. Пока ведёт BLE, линия filt относится к другому датчику:
  // рисовать её нельзя, иначе на экране две разные температуры.
  function bleActiveNow() {
    const s = T.state.last;
    if (!s) return false;
    // sourceActiveBle приходит живым кадром и обновляется каждую секунду;
    // блок source остаётся от снимка /api/status и может быть устаревшим.
    if (s.sourceActiveBle !== undefined) return !!s.sourceActiveBle;
    return !!(s.source && s.source.active === 'ble');
  }

  function hoursLabel(t) {
    const nowSec = (T.state.last && T.state.last.system) ? (T.state.last.system.uptimeSeconds || 0) : 0;
    const hoursAgo = Math.round((nowSec - t) / 3600);
    if (hoursAgo <= 0) return 'сейчас';
    if (hoursAgo < 24) return `-${hoursAgo} ч`;
    return `-${Math.round(hoursAgo / 24)} дн`;
  }

  // Кольцо в ОЗУ перезаписывается: при переполнении uptime точки «переезжают»
  // через ноль. Отбрасываем старую часть, иначе ломаная прыгнет через экран.
  function dropWrapped(points) {
    for (let i = 1; i < points.length; i++) {
      if (points[i][0] < points[i - 1][0]) {
        console.warn('График: переполнение uptime, оставлено точек', points.length - i, 'из', points.length);
        return points.slice(i);
      }
    }
    return points;
  }

  function updateHint() {
    const el = q('graphHint');
    if (!el) return;
    const fail = (range === '6d') ? hoursError : graphError;
    if (fail) { T.setText(el, 'График не обновлён: не удалось получить данные — ' + fail); return; }
    if (range === '6d') {
      T.setText(el, `6 сут · агрегаты по часам из Flash · доступно ${(hours || []).length} ч`
        + ' · шаг 1 ч · разрыв = нет данных');
    } else if (!graph.length) {
      T.setText(el, '24 ч · шаг 5 мин, из памяти · данных пока нет '
        + '(кольцо живёт только в ОЗУ, после перезагрузки начинается заново)');
    } else {
      const h = graphInterval * graph.length / 3600;
      T.setText(el, `24 ч · шаг 5 мин, из памяти · доступно ${h.toFixed(1)} ч`);
    }
  }

  function draw() {
    const cv = q('chart');
    if (!cv) return;
    const dpr = window.devicePixelRatio || 1;
    const w = cv.clientWidth, h = cv.clientHeight;
    if (!w || !h) return;
    if (cv.width !== w * dpr || cv.height !== h * dpr) { cv.width = w * dpr; cv.height = h * dpr; }
    const g = cv.getContext('2d');
    g.setTransform(dpr, 0, 0, dpr, 0, 0);
    g.clearRect(0, 0, w, h);

    const css = getComputedStyle(document.documentElement);
    const C = (n) => css.getPropertyValue(n).trim();
    const bleActive = bleActiveNow();
    const padL = 38, padR = 34, padT = 12, padB = 18;
    const iw = w - padL - padR, ih = h - padT - padB;

    let pts, useEpoch = false;
    if (range === '6d') {
      // Час без единого достоверного замера отдаётся нулями с hasData = 0
      // (web.cpp) — ноль на шкале растянул бы её в пол. Отбрасываем его
      // наравне с пропущенными часами: и то и другое становится разрывом.
      const valid = (hours || []).filter((a) => a[5] !== 0);
      if (!valid.length) {
        g.fillStyle = C('--muted'); g.font = '12px system-ui'; g.textAlign = 'center';
        g.fillText('история ещё не накоплена (нужен 1 час работы)', w / 2, h / 2);
        return;
      }
      // Привязка к календарю живёт в блоке `clock` снимка, а не в его корне:
      // чтение с верхнего уровня оставляло useEpoch мёртвым ветвью, ось шла
      // по hourIdx*3600 и СЖИМАЛА дыры — ведра 1 и 21 вставали соседями,
      // и полоса через дыру растягивалась на десятки часов.
      const clk = (T.state.last && T.state.last.clock) || {};
      const baseHour = clk.graphBaseEpochHour || 0;
      useEpoch = !!(T.state.clock.valid && clk.graphTimeKnown && baseHour);
      // Геометрия — в локальных epoch-секундах (baseEpochHour + hourIdx —
      // час начала ведра по календарю); метки оси переводят её в UTC-эпоху,
      // которую timeStr/dateStr сами сдвигают на offsetMin.
      const toX = (idx) => (useEpoch ? (baseHour + idx) : idx) * 3600;
      pts = [];
      let prevIdx = null, prevX = null;
      for (const a of valid) {
        const idx = a[0];
        const x = toX(idx);
        // Разрыв — по КАЛЕНДАРНОМУ расстоянию, а не по индексу: якорь
        // пересчитывается при каждой загрузке, и соседние индексы могут
        // оказаться в 2+ часах друг от друга (час потерян при офлайне,
        // его индекс занят следующим часом). Индексный пропуск такого
        // скачка не заметил бы и соединил бы 11:00 → 13:00 как соседние.
        // Допуск 90 с: внутри сессии соседние ведра стоят ровно 3600 с
        // друг от друга. Без достоверного времени остаётся проверка по
        // индексу — календаря взять неоткуда.
        if (prevIdx !== null && (useEpoch ? x - prevX > 3600 + 90 : idx - prevIdx > 1)) {
          // Сентинел на середине дыры: line() рвёт полилинию на значениях
          // <= -1000, и несмежные часы больше не соединяются.
          pts.push([toX(Math.floor((prevIdx + idx) / 2)), NO_TEMP, NO_TEMP, NO_TEMP, 0, 0]);
        }
        // В агрегате часа есть только средняя сырая температура (и min/max):
        // уставки там нет, а relaySec — секунды нагрева за час, и превращать
        // их в «гре́л весь час» нельзя (котёл на .105 греет ~9 мин/час — на
        // прежних полосах это выглядело непрерывным нагревом на 6 суток).
        // Рисуем одну честную линию (слот raw = «температура»), уставка,
        // filtered и реле в этом виде не показываются.
        pts.push([x, a[1], NO_TEMP, NO_TEMP, 0, 0]);
        prevIdx = idx;
        prevX = x;
      }
      // Живая точка «сейчас» — паритет с «24 ч»: без неё график всегда
      // отстаёт от текущего момента до целого часа и заканчивается
      // одинокой точкой последнего закрытого ведра. Координаты — в той же
      // системе локальных epoch-секунд, что у ведёр (baseEpochHour —
      // локальный час). Метка 2 в слоте mode: line() такие точки пропускает
      // (линию к ним рисует соединитель ниже), но шкала температур и ось X
      // (правый край = «сейчас») их учитывают.
      if (useEpoch && T.state.last) {
        const xNow = T.state.clock.epoch + (T.state.clock.offsetMin || 0) * 60;
        const lastX = pts[pts.length - 1][0];
        if (xNow > lastX) {
          pts.push([xNow, T.state.last.temperature * 100, NO_TEMP, NO_TEMP, 0, 2]);
        }
      }
    } else {
      const up = (T.state.last && T.state.last.system) ? T.state.last.system.uptimeSeconds : 0;
      if (T.state.clock.valid && graph.length) {
        useEpoch = true;
        pts = graph.map((p) => [T.state.clock.epoch - (up - p[0]), p[1], p[2], p[3], p[4], p[5]]);
      } else {
        pts = graph.slice();
      }
      if (T.state.last) {
        const sp = T.activeSetpointOf(T.state.last);
        const x = useEpoch ? T.state.clock.epoch : up;
        pts.push([x, T.state.last.temperature * 100, T.state.last.filteredTemperature * 100,
                  (sp === null ? T.state.last.setpoint : sp) * 100,
                  T.state.last.relay ? 1 : 0, 1]);
      }
    }
    if (pts.length < 2) {
      g.fillStyle = C('--muted'); g.font = '12px system-ui'; g.textAlign = 'center';
      const fail = (range === '6d') ? hoursError : graphError;
      g.fillText(fail ? 'не удалось получить график' : 'накопление данных…', w / 2, h / 2);
      return;
    }

    let tmin = Infinity, tmax = -Infinity;
    for (const p of pts) {
      // Видимая линия температуры — всегда слот raw: это вход регулятора
      // (meassured_), то есть активный источник и его переход. Слот filt
      // относится только к DS18B20 и при BLE/переходе даёт вторую линию.
      if (p[1] > -1000) { tmin = Math.min(tmin, p[1]); tmax = Math.max(tmax, p[1]); }
      // Уставка в «6 сут» и сентинелы разрывов приходят <= -1000: без этой
      // проверки ось уезжала бы в -20 °C на первой же дыре. В «24 ч» слот
      // setp*100 всегда валиден — поведение не меняется.
      if (p[3] > -1000) { tmin = Math.min(tmin, p[3]); tmax = Math.max(tmax, p[3]); }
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
    g.fillStyle = C('--muted'); g.font = '10px system-ui'; g.textAlign = 'right'; g.textBaseline = 'middle';
    const stepC = ((tmax - tmin) / 4) / 100;
    const dec = stepC >= 0.1 ? 1 : 2;
    for (let i = 0; i <= 4; i++) {
      const v = tmin + (tmax - tmin) * i / 4;
      const y = Y(v);
      g.beginPath(); g.moveTo(padL, y); g.lineTo(w - padR, y); g.stroke();
      g.fillText((v / 100).toFixed(dec), padL - 5, y);
    }
    g.textAlign = 'center'; g.textBaseline = 'top';
    if (useEpoch) {
      // [BUG-065] Ось времени с привязкой к событиям: круглые метки HH:MM и
      // разделитель суток с подписью даты РОВНО на границе суток. Раньше дата
      // рисовалась в геометрическом центре окна («14.10» стояла над 08:00):
      // слева/справа было время, в центре — дата неизвестно чего, и привязать
      // событие ко времени было нельзя.
      const off = (T.state.clock.offsetMin || 0) * 60;
      // «24 ч» держит геометрию в UTC-эпохе, «6 сут» — в локальных
      // epoch-секундах (baseHour — локальный час ведра). Сетку считаем в
      // локальных секундах (tl), на экран — через geoOf, а dateStr/timeStr
      // получают UTC-эпоху и сами прибавляют offsetMin.
      const toLocal = (x) => (range === '6d' ? x : x + off);
      const geoOf = (tl) => (range === '6d' ? tl : tl - off);
      const fmtT = (tl) => T.timeStr(tl - off).slice(0, 5);
      const fmtD = (tl) => T.dateStr(tl - off).slice(0, 5);
      const DAY = 86400;
      const l0 = toLocal(t0), l1 = toLocal(t1);
      // Шаг метки — первый «круглый», что влезает в ширину графика (~54 px
      // на «HH:MM»). Все шаги делят сутки, поэтому полночь всегда попадает
      // в сетку и получает подпись даты.
      const STEPS = [900, 1800, 3600, 2 * 3600, 3 * 3600, 4 * 3600, 6 * 3600,
                     8 * 3600, 12 * 3600, 24 * 3600];
      const maxLabels = Math.max(2, Math.floor(iw / 54));
      let step = STEPS[STEPS.length - 1];
      for (const s of STEPS) if (span / s <= maxLabels) { step = s; break; }
      const marks = [];
      for (let tl = Math.ceil(l0 / step) * step; tl <= l1; tl += step) {
        const day = tl % DAY === 0;
        marks.push({ x: X(geoOf(tl)), text: day ? fmtD(tl) : fmtT(tl),
                     prio: day ? 3 : 1, line: true, day });
      }
      // Края окна — точные границы данных: слева время начала (у «6 сут» —
      // дата: начало там не круглый час), справа «сейчас».
      marks.push({ x: padL, text: range === '6d' ? fmtD(l0) : fmtT(l0), prio: 2, line: false, day: false });
      marks.push({ x: w - padR, text: fmtT(l1), prio: 2, line: false, day: false });
      // Вертикали: лёгкая сетка на метках, заметный разделитель на границе
      // суток — это и есть момент смены даты.
      for (const m of marks) {
        if (!m.line) continue;
        g.strokeStyle = m.day ? C('--muted') : C('--line');
        g.globalAlpha = m.day ? 0.4 : 0.8;
        g.beginPath(); g.moveTo(m.x, padT); g.lineTo(m.x, padT + ih); g.stroke();
      }
      g.globalAlpha = 1;
      // Подписи — в один ряд; при наложении выигрывает более точная метка
      // (дата > край окна > время), чтобы полночь у края не теряла дату.
      const yLab = h - padB + 4;
      const placed = [];
      marks.sort((a, b) => b.prio - a.prio);
      for (const m of marks) {
        g.font = m.day ? '600 10px system-ui' : '10px system-ui';
        g.fillStyle = m.day ? C('--fg') : C('--muted');
        const wLab = g.measureText(m.text).width + 6;
        const x0 = m.x - wLab / 2, x1 = m.x + wLab / 2;
        let ok = true;
        for (const r of placed) if (x0 < r[1] && x1 > r[0]) { ok = false; break; }
        if (!ok) continue;
        placed.push([x0, x1]);
        g.fillText(m.text, m.x, yLab);
      }
    } else {
      g.fillText(range === '6d' ? `${Math.round(span / 3600)} ч назад` : hoursLabel(t0), padL, h - padB + 4);
      g.fillText(range === '6d' ? 'сейчас' : hoursLabel(t1), w - padR, h - padB + 4);
    }

    // Полосы нагрева — под линиями, полупрозрачным тёплым.
    g.fillStyle = C('--heat'); g.globalAlpha = 0.14;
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
        // Живую точку «сейчас» (mode 2) линия не трогает: к ней ведёт
        // отдельный соединитель ниже — сплошной при обычном зазоре и
        // пунктирный, когда перед «сейчас» в истории дыра.
        if (p[5] === 2) continue;
        if (p[idx] <= -1000) { started = false; continue; }
        const x = X(p[0]), y = Y(p[idx]);
        if (!started) { g.moveTo(x, y); started = true; } else g.lineTo(x, y);
      }
      g.stroke();
    };
    line(3, C('--setp'), 1.5);
    // Одна линия температуры при любом источнике: raw — вход регулятора.
    // Толщина как у прежней DS18B20-линии (2.2 в «24 ч»); цвет различает
    // источник: filt — DS18B20, raw — BLE (в «6 сут» всегда raw).
    line(1, C((range === '6d' || bleActive) ? '--raw' : '--filt'),
         (range === '6d') ? 1.5 : 2.2);

    // Плашка легенды совпадает с реально нарисованной линией.
    const sw = q('legFiltSw');
    if (sw) sw.className = (range === '6d' || bleActive) ? 'l-raw' : 'l-filt';

    // Соединитель «последнее ведро → сейчас»: сплошной, если зазор ≤ 1 ч
    // (нормальный случай — последнее ведро соседнего часа), пунктирный,
    // если больше (честно показывает «между записями был перерыв»). Цвет и
    // толщина — как у линии температуры, к которой он примыкает.
    const liveP = pts[pts.length - 1];
    if (range === '6d' && liveP[5] === 2) {
      const prev = pts[pts.length - 2];
      if (prev && prev[1] > -1000) {
        g.strokeStyle = C('--raw'); g.lineWidth = 1.5;
        if (liveP[0] - prev[0] > 3600 + 90) g.setLineDash([4, 4]);
        g.beginPath();
        g.moveTo(X(prev[0]), Y(prev[1]));
        g.lineTo(X(liveP[0]), Y(liveP[1]));
        g.stroke();
        g.setLineDash([]);
      }
    }

    // Точку последнего ведра рисуем как раньше (в «24 ч» это и есть
    // последняя точка), живая точка «сейчас» — поверх, цветом линии.
    const lastP = liveP[5] === 2 ? pts[pts.length - 2] : liveP;
    const drawDot = (p) => {
      // Точка стоит на видимой линии raw (вход регулятора), а не на filt:
      // при смене источника filt относится к DS18B20 и уводит маркер вбок.
      g.fillStyle = p[4] ? C('--heat')
        : C((range === '6d' || bleActive) ? '--raw' : '--filt');
      g.beginPath(); g.arc(X(p[0]), Y(p[1]), 3.2, 0, Math.PI * 2); g.fill();
    };
    drawDot(lastP);
    if (liveP !== lastP) drawDot(liveP);
  }

  async function loadGraph() {
    try {
      const g = await T.getJSON('/api/graph');
      graphInterval = g.intervalSec || 300;
      graph = dropWrapped(g.points || []);
      graphError = null;
    } catch (e) {
      graphError = (e && e.message) ? e.message : String(e);
      console.warn('График: не удалось получить /api/graph —', graphError);
    }
    if (range === '6d') await loadGraphHistory();
    else { updateHint(); draw(); }
  }

  async function loadGraphHistory() {
    try {
      const h = await T.getJSON('/api/graph/history');
      hours = (h.hours || []).slice().sort((a, b) => a[0] - b[0]);
      hoursError = null;
    } catch (e) {
      hours = [];
      hoursError = (e && e.message) ? e.message : String(e);
      console.warn('График: не удалось получить /api/graph/history —', hoursError);
    }
    updateHint(); draw();
  }

  // Синхронизация кнопок и легенды с текущим range. range — переменная
  // модуля и переживает unmount, а разметка mount() всегда стартует с «24 ч»:
  // без вызова здесь повторный вход со страницы в состоянии «6 сут» показал
  // бы нажатую «24 ч» и полную легенду под нарисованным агрегатом.
  function syncRangeUI() {
    q('range24').classList.toggle('on', range === '24h');
    q('range24').setAttribute('aria-pressed', range === '24h' ? 'true' : 'false');
    q('range6d').classList.toggle('on', range === '6d');
    q('range6d').setAttribute('aria-pressed', range === '6d' ? 'true' : 'false');
    // Легенда перечисляет только то, что реально рисуется: агрегат часа несёт
    // одну среднюю температуру — уставки и реле в «6 сут» нет.
    for (const id of ['legSetp', 'legRel']) {
      const el = q(id);
      if (el) el.hidden = (range === '6d');
    }
    // [BUG-065] Плашка «температура» подписывает единственную линию raw:
    // цвет --raw при активном BLE и --filt при DS18B20; в «6 сут» — --raw.
    // Слот filt не рисуется: он относится только к DS18B20 и при BLE или
    // переходе источника давал вторую линию. raw всегда содержит вход
    // регулятора (meassured_) и заполнен уже на окне skipFilters.
    const sw = q('legFiltSw');
    if (sw) sw.className = (range === '6d' || bleActiveNow()) ? 'l-raw' : 'l-filt';
  }

  function setRange(r) {
    range = r;
    syncRangeUI();
    if (r === '6d') loadGraphHistory();
    else { updateHint(); draw(); }
  }

  function mount(el) {
    root = el;
    root.innerHTML = `
      <section class="card span2">
        <h2>График температуры</h2>
        <div class="seg" role="group" aria-label="Период графика">
          <button id="range24" class="segbtn on" type="button" aria-pressed="true">24 ч</button>
          <button id="range6d" class="segbtn" type="button" aria-pressed="false">6 сут</button>
        </div>
        <canvas id="chart" height="240" role="img" aria-label="График температуры за выбранный период"></canvas>
        <div class="legend">
          <span id="legFilt"><i id="legFiltSw" class="l-filt"></i>температура</span>
          <span id="legSetp"><i class="l-setp"></i>уставка</span>
          <span id="legRel"><i class="l-relay"></i>реле</span>
        </div>
        <div class="row small" id="graphHint">—</div>
      </section>`;
    q('range24').addEventListener('click', () => setRange('24h'));
    q('range6d').addEventListener('click', () => setRange('6d'));
    syncRangeUI();
    resizeHandler = () => { clearTimeout(root._rt); root._rt = setTimeout(draw, 120); };
    window.addEventListener('resize', resizeHandler);
    updateHint();
    loadGraph();
    timer = setInterval(loadGraph, 30000);
  }

  function live() {
    // Живой кадр двигает правую точку: перерисовываем не чаще раза в 5 с,
    // иначе canvas гонял бы полный рендер на каждый кадр WS.
    const now = Date.now();
    if (now - lastDraw > 5000) { lastDraw = now; draw(); }
  }

  function unmount() {
    clearInterval(timer); timer = null;
    if (resizeHandler) window.removeEventListener('resize', resizeHandler);
    root = null;
  }

  T.register('graph', { mount, unmount, live });
})();

// ---- history.js ----
'use strict';
// Страница «История» (UI 3.x): последние циклы, истории нагрева/остывания
// и общий журнал. Данные — GET /api/history; живые поля (текущий и последние
// циклы) приходят кадром WS через live(s), таблицы перечитываются раз в 60 с.
// Циклы без endEpoch — честные: устройство работало без часов, и даты нет,
// а не «01.01.1970» (прошивка такие поля просто не отдаёт).
(function () {
  const T = window.TH;
  let root = null;
  let timer = null;
  const q = (id) => root && root.querySelector('#' + id);

  function fillList(id, arr) {
    const body = q(id);
    if (!body) return;
    if (!arr.length) { body.innerHTML = '<tr class="empty"><td colspan="2">нет данных</td></tr>'; return; }
    body.innerHTML = arr.slice().reverse().map((c) => {
      const hasTime = !!c.endEpoch;
      const start = hasTime && c.startLocal ? c.startLocal.slice(11) : null;
      const title = hasTime && c.startLocal ? `${c.startLocal} — ${T.fmtDur(c.seconds)}` : 'время неизвестно';
      return `<tr title="${T.esc(title)}">
        <td${hasTime && start ? '' : ' class="no-time"'}>${start || '—'}</td>
        <td class="ta-r">${T.fmtDur(c.seconds)}</td>
      </tr>`;
    }).join('');
  }

  function fillCycleTable(h) {
    const body = q('cycTableBody');
    if (!body) return;
    const rows = [];
    const push = (c, type) => {
      if (!c) return;
      const hasTime = !!c.endEpoch;
      // [D-07] Начало берётся ТОЛЬКО из startEpoch. Подставлять сюда конец
      // нельзя: цикл охлаждения писался с началом, равным концу, и таблица
      // показывала бы «одно и то же время» у нагрева и остывания. Нет начала
      // (запись устаревшего образца, цикл начат до первой синхронизации) —
      // прочерк, как в списках выше.
      const startEpoch = c.startEpoch || 0;
      rows.push({
        epoch: c.endEpoch || 0,
        date: hasTime ? T.dateStr(startEpoch || c.endEpoch) : '—',
        start: hasTime && startEpoch ? T.timeStr(startEpoch).slice(0, 8) : '—',
        type,
        dur: c.seconds !== undefined ? T.fmtDur(c.seconds) : (c.duration || '—'),
        cls: type === 'НАГРЕВ' ? 'typ-heat' : 'typ-cool',
      });
    };
    (h.cooling || []).forEach((c) => push(c, 'ОСТЫВАНИЕ'));
    (h.heating || []).forEach((c) => push(c, 'НАГРЕВ'));
    rows.sort((a, b) => b.epoch - a.epoch);

    if (!rows.length) {
      body.innerHTML = '<tr class="empty"><td colspan="4">нет данных</td></tr>';
      q('cycTableNote').hidden = true;
      return;
    }
    body.innerHTML = rows.map((r) => `<tr>
        <td>${r.date}</td><td>${r.start}</td>
        <td class="${r.cls}">${r.type}</td><td>${r.dur}</td>
      </tr>`).join('');

    const noStart = rows.filter((r) => r.start === '—').length;
    const note = q('cycTableNote');
    if (noStart > 0) {
      note.hidden = false;
      T.setText(note, `${noStart} из ${rows.length} циклов без даты начала: устройство работало `
        + `без часов (ни RTC, ни сети) либо запись устаревшего образца. Длительность `
        + `сохранена полностью — на неё опирается резервный режим.`);
    } else note.hidden = true;
  }

  async function loadHistory() {
    try {
      const h = await T.getJSON('/api/history');
      fillList('heatingList', h.heating || []);
      fillList('coolingList', h.cooling || []);
      T.state.cyc.heating = h.counts ? h.counts.heating : 0;
      T.state.cyc.cooling = h.counts ? h.counts.cooling : 0;
      T.state.cyc.weights = h.weights ? `[${h.weights.join(', ')}]` : '—';
      T.state.clock.offsetMin = h.utcOffsetMin || T.state.clock.offsetMin;
      fillCycleTable(h);
      if (T.state.last) live(T.state.last);
    } catch (e) { }
  }

  function live(s) {
    if (!root) return;
    T.setText(q('lastHeating'), s.lastHeating ? `${s.lastHeating} (${T.fmtMin(s.lastHeatingSeconds)})` : '—');
    T.setText(q('lastCooling'), s.lastCooling ? `${s.lastCooling} (${T.fmtMin(s.lastCoolingSeconds)})` : '—');
    T.setText(q('curCycle'), s.currentCycle || '--');

    const intr = q('interrupted');
    if (s.interruptedCycleSeconds > 0) {
      intr.hidden = false;
      T.setText(intr, `Предыдущая сессия закончилась незавершённым циклом (${T.fmtDur(s.interruptedCycleSeconds)}). `
        + `В историю он не записан — только завершённые циклы попадают в статистику.`);
    } else intr.hidden = true;

    const lost = q('lostCycles');
    if (s.lostCycleSeconds > 0) {
      lost.hidden = false;
      T.setText(lost, `Аварийные отключения отняли у отопления ${T.fmtDur(s.lostCycleSeconds)} `
        + `за текущую сессию. В историю это не записано (только завершённые циклы), `
        + `но время показано, чтобы потери не были молчаливыми.`);
    } else lost.hidden = true;
  }

  function mount(el) {
    root = el;
    root.innerHTML = `
      <section class="card span2">
        <h2>Последние циклы</h2>
        <div class="grid2">
          <div><div class="label">Нагрев</div><div class="value sm" id="lastHeating">--</div></div>
          <div><div class="label">Остывание</div><div class="value sm" id="lastCooling">--</div></div>
        </div>
        <div class="stat-row"><span class="k">Текущий цикл</span><span class="v" id="curCycle">--</span></div>
        <div class="row small" id="interrupted" hidden></div>
        <div class="row small" id="lostCycles" hidden></div>
      </section>

      <section class="card span2">
        <h2>История циклов</h2>
        <div class="grid2">
          <div>
            <h3 class="label">Нагрев</h3>
            <div class="tbl-wrap"><table class="tbl">
              <thead><tr><th>Начало</th><th class="ta-r">Длит.</th></tr></thead>
              <tbody id="heatingList"><tr class="empty"><td colspan="2">нет данных</td></tr></tbody>
            </table></div>
          </div>
          <div>
            <h3 class="label">Остывание</h3>
            <div class="tbl-wrap"><table class="tbl">
              <thead><tr><th>Начало</th><th class="ta-r">Длит.</th></tr></thead>
              <tbody id="coolingList"><tr class="empty"><td colspan="2">нет данных</td></tr></tbody>
            </table></div>
          </div>
        </div>
      </section>

      <section class="card span2">
        <h2>Журнал циклов</h2>
        <div class="tbl-wrap">
          <table class="tbl">
            <thead><tr><th>Дата</th><th>Начало</th><th>Тип</th><th>Длительность</th></tr></thead>
            <tbody id="cycTableBody"><tr class="empty"><td colspan="4">нет данных</td></tr></tbody>
          </table>
        </div>
        <div class="row small" id="cycTableNote" hidden></div>
      </section>`;

    if (T.state.last) live(T.state.last);
    loadHistory();
    timer = setInterval(loadHistory, 60000);
  }

  function unmount() { clearInterval(timer); timer = null; root = null; }

  T.register('history', { mount, unmount, live });
})();

// ---- schedule.js ----
'use strict';
// Страница «Расписание» (UI 3.x). Точки правятся локально и уходят на
// устройство только по кнопке «Сохранить». Расписание меняет ТОЛЬКО уставку;
// реле не трогает.
//
// ЛОВУШКА КОНТРАКТА (оплачена дефектом 05.10.2026): GET /api/schedule отдаёт
// уставки в СОТЫХ градуса, а PUT /api/schedule принимает setpoints в ГРАДУСАХ.
// Храним сотые, перед отправкой делим на 100. Пустой массив точек — законная
// команда «очистить расписание», а не ошибка.
(function () {
  const T = window.TH;
  let root = null;
  const sched = { points: [], enabled: false, dirty: false, loaded: false };
  const q = (id) => root && root.querySelector('#' + id);

  function renderEditor() {
    const box = q('schedPoints');
    if (!box) return;
    if (!sched.points.length) {
      box.innerHTML = '<div class="small">Точек нет. Добавьте первую — расписание станет '
        + 'суточным: уставка между точками постоянна.</div>';
      return;
    }
    box.innerHTML = sched.points.map((p, i) => `
      <div class="sched-pt" data-i="${i}">
        <input type="time" class="sp-min" value="${T.minStr(p.minute)}" step="60"
               aria-label="Время точки ${i + 1}">
        <input type="number" class="sp-val" value="${(p.setpoint / 100).toFixed(2)}"
               step="0.01" min="10" max="30" aria-label="Уставка точки ${i + 1}">
        <span class="unit">°C</span>
        <button type="button" class="sched-x" data-del="${i}"
                aria-label="Удалить точку ${i + 1}">×</button>
      </div>`).join('');
  }

  function markDirty() {
    sched.dirty = true;
    if (q('schedSaveState')) T.setText(q('schedSaveState'), 'Есть несохранённые правки. Нажмите «Сохранить».');
  }

  function renderLive(s) {
    if (!root) return;
    const manual = (typeof s.setpoint === 'number') ? s.setpoint : null;
    const active = T.activeSetpointOf(s);
    if (q('schedManual')) T.setText(q('schedManual'), (manual === null ? '—' : manual.toFixed(2) + ' °C'));
    if (q('schedActive')) T.setText(q('schedActive'), (active === null ? '—' : active.toFixed(2) + ' °C'));
    const sc = s.schedule || {};
    if (q('schedState')) T.setText(q('schedState'), T.SCHED_STATE_TEXT[sc.state] || T.SCHED_STATE_TEXT.off);

    // Чекбокс «Расписание включено» следует за ЖИВЫМ состоянием: его могли
    // переключить извне (HA через MQTT, другая вкладка). Без этого страница
    // противоречила себе — текст «Расписание выключено», а галочка стоит, и
    // лечила это только перезагрузка. Пока есть несохранённые правки или поле в
    // фокусе — не трогаем (иначе затрём ввод пользователя).
    const en = q('schedEnabled');
    if (en && !sched.dirty && document.activeElement !== en) en.checked = !!sc.enabled;

    const next = q('schedNext');
    if (!next) return;
    if (sc.state === 'active' && sc.nextChange) {
      T.setText(next, `Следующая смена: ${T.dateTimeStr(sc.nextChange)} (${T.minStr(T.nextPointMinute(sc.nextChange))})`);
    } else if (sc.state === 'no-time') T.setText(next, 'Следующая смена неизвестна: нет времени.');
    else if (sc.state === 'unverified-time') T.setText(next, 'Следующая смена неизвестна: время не подтверждено.');
    else T.setText(next, 'Следующая смена: расписание выключено.');
  }

  async function load(keepCheckbox) {
    try {
      const r = await T.getJSON('/api/schedule');
      if (!sched.dirty) {
        sched.points = (r.points || []).map((p) => ({ minute: p.minute, setpoint: p.setpoint }));
        sched.enabled = !!r.enabled;
        const en = q('schedEnabled');
        // keepCheckbox — сразу после «Сохранить»: ответ PUT уходит ДО применения
        // команды, поэтому повторное чтение может вернуть СТАРОЕ enabled и
        // откатить только что поставленную галочку (владелец описал это как
        // «кнопка Сохранить работает странно»). Не трогаем её: живой кадр WS
        // (поле se) подтвердит истинное состояние за ~1 с.
        if (en && !keepCheckbox && document.activeElement !== en) en.checked = !!r.enabled;
      }
      sched.loaded = true;
      renderEditor();
    } catch (e) {
      console.warn('Расписание: не удалось получить /api/schedule —', e.message);
    }
  }

  async function save() {
    const minutes = [], setpoints = [];
    for (const p of sched.points) {
      if (p.minute === null || p.minute === undefined) { T.toast('У одной из точек не задано время', 'error'); return; }
      minutes.push(p.minute);
      setpoints.push(p.setpoint / 100);   // контракт: PUT принимает ГРАДУСЫ
    }
    try {
      const res = await T.putJSON('/api/schedule', {
        enabled: q('schedEnabled').checked, minutes, setpoints,
      });
      sched.dirty = false;
      await load(true);   // точки перечитываем, галочку НЕ трогаем (см. load)
      T.setText(q('schedSaveState'),
        `Принято: точек ${res.count}. Устройство запишет во Flash через 5 с без изменений.`);
      T.toast('Расписание сохранено', 'ok');
    } catch (e) {
      T.setText(q('schedSaveState'), 'Ошибка сохранения: ' + e.message);
      T.toast('Ошибка сохранения расписания: ' + e.message, 'error');
    }
  }

  function mount(el) {
    root = el;
    root.innerHTML = `
      <section class="card span2">
        <h2>Расписание</h2>
        <div class="ctrl switch">
          <label for="schedEnabled">Расписание включено</label>
          <input type="checkbox" id="schedEnabled" class="toggle" role="switch">
        </div>

        <div class="grid2">
          <div><div class="label">Ручная уставка</div><div class="value sm" id="schedManual">—</div></div>
          <div><div class="label">Действующая уставка</div><div class="value sm" id="schedActive">—</div></div>
        </div>

        <div class="row small" id="schedState">—</div>
        <div class="row small" id="schedNext">—</div>

        <h3 class="label">Точки расписания</h3>
        <div id="schedPoints" class="sched-pts"></div>

        <div class="btnrow">
          <button id="btnSchedAdd" class="btn" type="button">Добавить точку</button>
          <button id="btnSchedSave" class="btn primary" type="button">Сохранить</button>
        </div>
        <div class="row small" id="schedSaveState">
          Изменения применяются сразу и записываются во Flash через 5 с без изменений.
        </div>
      </section>`;

    q('schedPoints').addEventListener('input', (ev) => {
      const row = ev.target.closest('.sched-pt');
      if (!row) return;
      const i = parseInt(row.dataset.i, 10);
      if (isNaN(i) || !sched.points[i]) return;
      if (ev.target.classList.contains('sp-min')) sched.points[i].minute = T.parseMinStr(ev.target.value);
      else if (ev.target.classList.contains('sp-val')) sched.points[i].setpoint = Math.round(parseFloat(ev.target.value) * 100);
      markDirty();
    });

    q('schedPoints').addEventListener('click', async (ev) => {
      const btn = ev.target.closest('[data-del]');
      if (!btn) return;
      const i = parseInt(btn.dataset.del, 10);
      if (isNaN(i) || !sched.points[i]) return;
      const p = sched.points[i];
      const last = sched.points.length <= 1;
      const ok = await T.askConfirm({
        title: 'Удалить точку расписания?',
        text: `${T.minStr(p.minute)} — уставка ${(p.setpoint / 100).toFixed(2)} °C. `
          + (last
              ? 'Это последняя точка: расписание станет пустым, и до нового сохранения действует ручная уставка.'
              : 'Изменение попадёт на устройство только после нажатия «Сохранить».'),
        okText: 'Удалить',
      });
      if (!ok) return;
      sched.points.splice(i, 1);
      markDirty();
      renderEditor();
    });

    q('btnSchedAdd').addEventListener('click', () => {
      if (sched.points.length >= 8) { T.toast('Больше восьми точек устройство не хранит', 'warn'); return; }
      sched.points.push({ minute: 8 * 60, setpoint: 2100 });
      markDirty();
      renderEditor();
    });
    q('btnSchedSave').addEventListener('click', save);
    q('schedEnabled').addEventListener('change', markDirty);

    if (T.state.last) renderLive(T.state.last);
    load();
  }

  function unmount() { root = null; }

  T.register('schedule', { mount, unmount, live: renderLive });
})();

// ---- sensors.js ----
﻿'use strict';
// Страница «Датчики» (UI 3.x): оба DS18B20 подробно, карточки BLE и блок
// SENSOR BACKUP. Вердикт карточки DS строится на самых свежих полях: занятость
// канала (slot) приходит живым кадром (sl0/sl1), а ром-адрес — из 30-секундного
// снимка и может отставать, но на вердикт не влияет (BUG-043: не смешивать
// живое поле и поле снимка в одном выводе).
(function () {
  const T = window.TH;
  let root = null;
  let timer = null;
  const q = (id) => root && root.querySelector('#' + id);

  function paintSensor(idx, online, valid, raw, rom, fails, slot, absent, counts) {
    const box = q(`sensor${idx}Box`);
    if (!box) return;
    const freeChannel = slot === -1;
    const romKnown = rom !== undefined;
    const romOk = romKnown && !!rom && !freeChannel;

    box.classList.toggle('lost', !romOk || (!online && romOk));
    T.setText(q(`sensor${idx}Temp`), (valid ? Number(raw).toFixed(2) : '--.--') + ' °C');
    T.setText(q(`sensor${idx}Rom`), romOk ? T.esc(rom) : '—');

    const p = q(`sensor${idx}State`);
    if (!romKnown) { T.setText(p, 'нет связи'); p.className = 'pill'; }
    else if (freeChannel) { T.setText(p, 'Проверьте датчик'); p.className = 'pill warn'; }
    else if (!rom) { T.setText(p, 'нет адреса'); p.className = 'pill'; }
    else if (online && valid) { T.setText(p, 'OK'); p.className = 'pill ok'; }
    else if (absent > 0) { T.setText(p, `нет на шине, ждём (${absent})`); p.className = 'pill lost'; }
    else if (online) { T.setText(p, 'нет данных'); p.className = 'pill'; }
    else { T.setText(p, `ошибка (${fails || 0})`); p.className = 'pill lost'; }

    const slotEl = q(`sensor${idx}Slot`);
    if (slotEl) T.setText(slotEl, (slot === undefined) ? '—' : (freeChannel ? 'свободен' : String(slot + 1)));
    const failEl = q(`sensor${idx}Fails`);
    if (failEl) T.setText(failEl, (fails === undefined) ? '—' : String(fails));

    // «Подробно» карточки: те же поля снимка, что раньше показывала общая
    // таблица. CRC и обрывы — по каналу (crc0/loss0, crc1/loss1).
    const cnt = counts || {};
    const setD = (id, v) => { const el = q(`sensor${idx}${id}`); if (el) T.setText(el, v); };
    setD('RomD', romOk ? rom : '—');
    setD('SlotD', (slot === undefined) ? '—'
      : (freeChannel ? 'свободен — ждёт датчика' : String(slot + 1)));
    setD('AbsentD', absent !== undefined ? String(absent) : '—');
    setD('CrcD', cnt.crc !== undefined ? String(cnt.crc) : '—');
    setD('LossD', cnt.loss !== undefined ? String(cnt.loss) : '—');
    setD('FailsD', (fails === undefined) ? '—' : String(fails));
  }

  function live(s) {
    if (!root) return;
    const sen = s.sensors || {};
    // Счётчики по каналу приходят живым кадром (crc0/loss0/crc1/loss1) и
    // попадают в снимок через mergeLive; живые поля берутся из снимка, как
    // и остальные данные карточки (BUG-043: не смешивать источники).
    paintSensor(0, sen.online0, sen.valid0, sen.raw0, sen.rom0, sen.failures0, sen.slot0, sen.absentScans0,
      { crc: sen.crc0, loss: sen.loss0 });
    paintSensor(1, sen.online1, sen.valid1, sen.raw1, sen.rom1, sen.failures1, sen.slot1, sen.absentScans1,
      { crc: sen.crc1, loss: sen.loss1 });

    const avg = q('sensorsAvg');
    const bleActive = !!s.sourceActiveBle;
    T.setText(q('sensorsAvgLabel'), bleActive ? 'Регулятор (BLE)' : 'Средняя (регулятор)');
    if (avg) T.setText(avg, s.temperatureValid ? s.temperature.toFixed(2) + ' °C' : '--.-- °C');
    const dsRow = q('sensorsDsRow');
    if (dsRow) {
      dsRow.hidden = !bleActive;
      if (bleActive) {
        const dsValid = !!(s.sensor0 || s.sensor1);
        T.setText(q('sensorsDsAvg'), dsValid && s.filteredTemperature !== undefined
          ? Number(s.filteredTemperature).toFixed(2) + ' °C' : '—');
      }
    }

    const recSamples = s.recoverySamples !== undefined ? s.recoverySamples : sen.recoverySamples;
    const recLine = q('recoveryLine');
    if (recSamples !== undefined && recSamples > 0 && recSamples < 5) {
      recLine.hidden = false; T.setText(q('recoverySamples'), String(recSamples));
    } else if (recSamples >= 5 && (s.sensor0 || s.sensor1)) {
      recLine.hidden = false; T.setText(q('recoverySamples'), String(recSamples));
    } else recLine.hidden = true;

    const dv = q('sensorDivergence');
    if (dv) {
      const ch = s.outlierChannel;
      const excluded = ch === 0 || ch === 1;
      const has = s.divergenceSeconds > 0 || excluded;
      dv.hidden = !has;
      if (has) {
        T.setText(dv, ch === 0 ? 'датчик 1 отклонён'
          : (ch === 1 ? 'датчик 2 отклонён' : 'расхождение датчиков'));
        dv.className = 'pill warn';
      }
    }

    const backupOn = s.mode === 'SENSOR BACKUP' || s.mode === 'SAFE MODE';
    const card = q('backupCard');
    card.hidden = !backupOn;
    if (!backupOn) return;

    // Подпись плашки строится по РЕЖИМУ, а не по одному шаблону: «оба датчика
    // недоступны» неверно для залипших датчиков (они в сети, но показания
    // заморожены), а «управление по таймеру» — для SAFE MODE, где реле просто
    // выключено.
    const banner = q('backupBanner');
    if (banner) {
      T.setText(banner, s.mode === 'SAFE MODE'
        ? 'Датчиков нет, и надёжной истории циклов тоже. Реле выключено, управление отключено.'
        : 'Обратной связи нет: достоверных измерений нет — датчики недоступны или залипли. Реле управляется по таймеру фаз.');
    }

    const b = s.backup || {};
    T.setText(q('backupPhase'), b.phase || '—');
    if (b.suspended) {
      T.setText(q('backupElapsed'), 'нагрев приостановлен');
      T.setText(q('backupRemaining'), 'регулирование выключено');
      T.setText(q('backupDuration'), '');
    } else {
      T.setText(q('backupElapsed'), 'прошло ' + (b.phaseElapsed || '00:00:00'));
      T.setText(q('backupRemaining'), b.phaseRemaining || '—');
      T.setText(q('backupDuration'), 'из ' + (b.phaseDuration || '00:00:00'));
    }

    const reasonEl = q('backupReason');
    if (b.coldStart) {
      T.setText(reasonEl, 'Длительности фаз фиксированные: 30 мин нагрев, 30 мин остывание. '
        + 'История циклов не использовалась — после загрузки не было ни одного измерения.');
    } else if (b.lastTempValid) {
      // bl из живого кадра — в МИНУТАХ (в резерве растёт сутками), а
      // lastTempAgeSeconds из снимка — в секундах. Единицы разные осознанно.
      const age = b.lastTempAgeMinutes !== undefined ? T.fmtDur(b.lastTempAgeMinutes * 60) : T.fmtDur(b.lastTempAgeSeconds);
      T.setText(reasonEl, `Обратной связи нет. Последнее измерение ${b.lastTemperature !== undefined ? b.lastTemperature.toFixed(2) : '—'} °C `
        + `было ${age} назад; фазы идут по взвешенной оценке длительностей циклов из истории.`);
    } else {
      T.setText(reasonEl, 'Обратной связи нет: ни одного достоверного измерения с загрузки. '
        + 'Длительности фаз фиксированные.');
    }

    // «Расписание фаз» — это то, чем РЕАЛЬНО управляется реле: длительности с
    // потолком [BUG-008] (scheduleHeatingSeconds/scheduleCoolingSeconds с
    // устройства). Сырая оценка показывается рядом, только когда потолок её
    // срезал, — иначе строка «Расписание фаз» противоречила бы полю «из …» выше.
    //
    // Счётчики циклов и веса живут в T.state.cyc и заполняются ТОЛЬКО страницей
    // «История» (data32/history.js по /api/history). На свежей странице датчиков
    // их ещё нет, и «по 0 циклам, веса —» было бы прямой ложью о том, из чего
    // взято расписание. Поэтому суффикс со счётчиками добавляется, только когда
    // они действительно известны; иначе — честная общая формулировка.
    if (s.mode === 'SAFE MODE') {
      // В SAFE MODE фазы не используются вовсе: истории циклов нет, реле
      // выключено. Строка о расписании была бы утверждением о несуществующем.
      T.setText(q('backupCycles'), '');
      return;
    }
    const cyc = T.state.cyc || {};
    const byCycles = cyc.heating
      ? ` — взвешенная оценка по ${cyc.heating} циклам нагрева / ${cyc.cooling} остывания, веса ${cyc.weights}`
      : ' — взвешенная оценка по истории завершённых циклов';
    const schedH = b.scheduleHeatingSeconds !== undefined
      ? T.fmtDur(b.scheduleHeatingSeconds) : (b.estimatedHeating || '—');
    const schedC = b.scheduleCoolingSeconds !== undefined
      ? T.fmtDur(b.scheduleCoolingSeconds) : (b.estimatedCooling || '—');
    const cappedNote = (b.estimatedHeating && b.estimatedHeating !== schedH)
      ? ` (оценка истории ${b.estimatedHeating} / ${b.estimatedCooling} ограничена потолком)`
      : '';
    T.setText(q('backupCycles'),
      `Расписание фаз: нагрев ${schedH} · остывание ${schedC}${cappedNote}${byCycles}`);
  }

  // --- BLE-датчики LYWSD03MMC (только ESP32/C3) ---
  // ESP8266 отдаёт /api/ble {"supported":false}, и карточка просто скрыта.
  // Опрос отдельный от WS: список и имена меняются редко, а живой кадр
  // по-прежнему несёт только sa/sb/sr/sl. DOM карточек перестраивается
  // только при смене набора MAC, остальные поля обновляются точечно.
  let bleTimer = null;
  let blePolling = false;
  let blePollAgain = false;
  let blePollGen = 0;
  let bleAvailable = true;
  let bleBusy = false;
  let bleMacs = null;
  let renameDialog = null;
  const bleRows = new Map();

  function fmtBleTemp(v) {
    return (v === undefined || v === null) ? '—' : (Number(v) / 100).toFixed(2) + ' °C';
  }
  function fmtBleHum(v) {
    return (v === undefined || v === null) ? '—' : (Number(v) / 100).toFixed(1) + ' %';
  }
  function fmtBleBatt(v) {
    return (v === undefined || v === null || Number(v) < 0) ? '—' : Number(v) + ' %';
  }
  function fmtBleMv(v) {
    return !v ? '—' : (Number(v) / 1000).toFixed(3) + ' В';
  }
  function fmtBleRssi(v) {
    return (v === undefined || v === null) ? '—' : Number(v) + ' дБм';
  }
  function fmtBleAge(sec) {
    if (sec === undefined || sec === null) return '—';
    const s = Math.max(0, Math.floor(Number(sec) || 0));
    if (s < 5) return 'только что';
    if (s < 60) return s + ' с назад';
    if (s < 3600) return Math.floor(s / 60) + ' мин назад';
    const h = Math.floor(s / 3600);
    const m = Math.floor((s % 3600) / 60);
    return m ? h + ' ч ' + m + ' мин назад' : h + ' ч назад';
  }
  function bleStateText(st) {
    return st === 'live' ? 'доступен'
      : st === 'restoring' ? 'восстановление'
      : st === 'stale' ? 'нет связи' : 'нет данных';
  }
  function bleStateClass(st) {
    return st === 'live' ? 'pill ok'
      : st === 'restoring' ? 'pill warn'
      : st === 'stale' ? 'pill lost' : 'pill';
  }

  function bleEmptyHtml(title, note) {
    return `<div class="ble-empty"><b>${T.esc(title)}</b><span>${T.esc(note)}</span></div>`;
  }

  function rebuildBleRows(d) {
    const box = q('bleDevices');
    if (!box) return;
    const devs = d.devices || [];
    const macs = devs.map((x) => x.mac).join(',');
    if (macs === bleMacs) return;
    bleMacs = macs;
    bleRows.clear();
    if (!devs.length) {
      box.innerHTML = bleAvailable
        ? bleEmptyHtml('Рядом нет датчиков LYWSD03MMC',
          'Нужен датчик с прошивкой ATC (pvvx/atc1441) и включённым BLE.')
        : bleEmptyHtml('BLE недоступен',
          'Стек BLE не инициализирован; источник остаётся DS18B20.');
      return;
    }
    box.innerHTML = devs.map((x) => `
      <article class="sensor ble-card" data-mac="${T.esc(x.mac)}">
        <div class="ble-head">
          <div class="ble-id">
            <div class="ble-name"></div>
            <div class="ble-type">LYWSD03MMC</div>
          </div>
          <span class="pill ble-state">—</span>
        </div>
        <div class="ble-temp">—</div>
        <div class="ble-last" hidden></div>
        <div class="ble-metrics">
          <span class="ble-metric"><span class="ble-metric-k">Влажность</span><b class="ble-h">—</b></span>
          <span class="ble-metric"><span class="ble-metric-k">Батарея</span><b class="ble-b">—</b></span>
        </div>
        <div class="ble-mac"></div>
        <div class="ble-updated"></div>
        <div class="ble-actions">
          <button class="btn ble-select" type="button">Выбрать источником</button>
          <div class="ble-current" hidden><span class="dot"></span><span class="ble-current-text"></span></div>
          <button class="btn ghost ble-rename" type="button">Изменить имя</button>
        </div>
        <details class="ble-details">
          <summary>Подробно</summary>
          <div class="ble-detail-row"><span>MAC-адрес</span><b class="ble-d-mac"></b></div>
          <div class="ble-detail-row"><span>RSSI</span><b class="ble-d-rssi"></b></div>
          <div class="ble-detail-row"><span>Формат рекламы</span><b class="ble-d-fmt"></b></div>
          <div class="ble-detail-row"><span>Напряжение</span><b class="ble-d-mv"></b></div>
          <div class="ble-detail-row"><span>Последний пакет</span><b class="ble-d-age"></b></div>
          <div class="ble-detail-row ble-d-lastrow" hidden><span>Последние данные</span><b class="ble-d-last"></b></div>
        </details>
      </article>`).join('');
    box.querySelectorAll('.ble-card[data-mac]').forEach((el) => {
      const mac = el.dataset.mac;
      const rec = {
        el,
        device: null,
        name: el.querySelector('.ble-name'),
        state: el.querySelector('.ble-state'),
        temp: el.querySelector('.ble-temp'),
        last: el.querySelector('.ble-last'),
        h: el.querySelector('.ble-h'),
        b: el.querySelector('.ble-b'),
        mac: el.querySelector('.ble-mac'),
        updated: el.querySelector('.ble-updated'),
        select: el.querySelector('.ble-select'),
        current: el.querySelector('.ble-current'),
        currentText: el.querySelector('.ble-current-text'),
        rename: el.querySelector('.ble-rename'),
        dMac: el.querySelector('.ble-d-mac'),
        dRssi: el.querySelector('.ble-d-rssi'),
        dFmt: el.querySelector('.ble-d-fmt'),
        dMv: el.querySelector('.ble-d-mv'),
        dAge: el.querySelector('.ble-d-age'),
        dLastRow: el.querySelector('.ble-d-lastrow'),
        dLast: el.querySelector('.ble-d-last'),
      };
      bleRows.set(mac, rec);
      rec.select.addEventListener('click', () => chooseBleSource(mac));
      rec.rename.addEventListener('click', () => {
        const x = rec.device || {};
        openBleNameDialog(mac, x.name || rec.name.textContent, rec.rename);
      });
    });
  }

  function updateBleCard(rec, x, d) {
    rec.device = x;
    const live = x.state === 'live';
    const act = !!x.act;
    const pref = !!x.pref && !act;
    const name = x.name || x.mac;

    T.setText(rec.name, name);
    T.setText(rec.state, bleStateText(x.state));
    rec.state.className = bleStateClass(x.state) + ' ble-state';

    T.setText(rec.temp, live ? fmtBleTemp(x.t) : '—');
    rec.temp.classList.toggle('muted', !live);

    const showLast = !live && !!x.hasValue;
    rec.last.hidden = !showLast;
    if (showLast) T.setText(rec.last, 'Последнее значение: ' + fmtBleTemp(x.t));

    T.setText(rec.h, live ? fmtBleHum(x.h) : '—');
    T.setText(rec.b, live ? fmtBleBatt(x.b) : '—');
    rec.b.classList.toggle('bad', live && typeof x.b === 'number' && x.b >= 0 && x.b < 20);

    T.setText(rec.mac, x.mac);
    T.setText(rec.dMac, x.mac);
    T.setText(rec.dRssi, fmtBleRssi(x.rssi));
    T.setText(rec.dFmt, x.fmt === 'atc' ? 'ATC' : (x.fmt === 'custom' ? 'Custom' : '—'));
    T.setText(rec.dMv, fmtBleMv(x.mv));
    T.setText(rec.dAge, fmtBleAge(x.ageS));
    rec.dLastRow.hidden = !showLast;
    T.setText(rec.dLast, showLast
      ? fmtBleTemp(x.t) + ' · ' + fmtBleHum(x.h) + ' · ' + fmtBleBatt(x.b) : '');

    if (live) {
      T.setText(rec.updated, 'Обновлено ' + fmtBleAge(x.ageS));
    } else if (x.state === 'restoring') {
      T.setText(rec.updated, 'Ожидает восстановления · ' + fmtBleAge(x.ageS));
    } else if (x.state === 'stale') {
      T.setText(rec.updated, 'Нет связи · последний пакет ' + fmtBleAge(x.ageS));
    } else {
      T.setText(rec.updated, 'Измерений ещё нет · пакет ' + fmtBleAge(x.ageS));
    }

    rec.el.classList.toggle('is-active', act);
    rec.el.classList.toggle('is-pref', pref);
    rec.el.classList.toggle('is-lost', !live);

    const waiting = pref && (!live || x.state === 'restoring'
      || (d.active && d.active.kind === 'ds18b20'));
    // «Нет связи» безопасно выбрать нельзя: регулятору нужен актуальный BLE.
    // Кнопка остаётся на месте, но disabled — карточка не меняет состав.
    const canSelect = x.state === 'live';
    rec.select.hidden = act || pref;
    rec.current.hidden = !(act || pref);
    if (act || pref) {
      rec.current.classList.toggle('is-pref', pref);
      const dot = rec.current.querySelector('.dot');
      if (dot) dot.className = 'dot ' + (act ? 'on' : 'hb');
      T.setText(rec.currentText, act
        ? 'Используется регулятором'
        : (waiting ? 'Выбран · ожидает восстановления' : 'Выбран'));
    } else if (!canSelect && !rec.select.hidden) {
      rec.select.title = 'Нет связи — выбрать источником нельзя';
    } else {
      rec.select.title = '';
    }
    rec.select.disabled = bleBusy || !bleAvailable || !canSelect;
    rec.select.setAttribute('aria-label', 'Выбрать источником: ' + name);
    rec.rename.setAttribute('aria-label', 'Изменить имя датчика ' + name);
  }

  function updateBleSummary(d) {
    const devs = d.devices || [];
    T.setText(q('bleCount'), 'Обнаружено: ' + devs.length);

    const act = d.active || {};
    const pref = d.preferred || {};
    const actDev = act.kind === 'ble' ? devs.find((x) => x.mac === act.mac) : null;
    const prefDev = pref.kind === 'ble' ? devs.find((x) => x.mac === pref.mac) : null;

    let text;
    let dot = '';
    if (act.kind === 'ble') {
      text = 'Регулятор: ' + (actDev ? actDev.name : (act.mac || 'BLE')) + ' · BLE';
      dot = 'on';
    } else if (act.kind === 'ds18b20') {
      text = 'Регулятор: DS18B20';
      if (pref.kind === 'ble') {
        text += act.reason === 'ble_restoring'
          ? ' · BLE восстанавливается' : ' · BLE недоступен';
        dot = 'hb';
      }
    } else {
      text = 'Регулятор: нет источника';
      if (pref.kind === 'ble') text += ' · BLE недоступен';
    }
    if (pref.kind === 'ble' && !prefDev) {
      text += ' · ' + (pref.mac || 'датчик') + ' не обнаружен';
      dot = 'hb';
    }

    T.setText(q('bleSourceText'), text);
    const dotEl = q('bleSourceDot');
    if (dotEl) dotEl.className = 'dot' + (dot ? ' ' + dot : '');
    const dsBtn = q('bleDsBtn');
    if (dsBtn) dsBtn.hidden = pref.kind !== 'ble';
  }

  function applyBleBusy() {
    bleRows.forEach((r) => {
      const can = !!(r.device && !r.device.act && !r.device.pref
        && r.device.state === 'live');
      r.select.disabled = bleBusy || !bleAvailable || !can;
    });
    const ds = q('bleDsBtn');
    if (ds) ds.disabled = bleBusy;
  }

  async function chooseBleSource(mac) {
    if (bleBusy) return;
    const r = bleRows.get(mac);
    if (r && r.device && r.device.state !== 'live') return;
    const name = (r && r.device && r.device.name) || mac;
    bleBusy = true;
    applyBleBusy();
    try {
      await T.putJSON('/api/ble/source', { source: 'ble', mac });
      T.toast('Источник: ' + name, 'ok');
      setTimeout(pollBle, 400);
    } catch (e) {
      T.toast('Не удалось выбрать источник: ' + e.message, 'error');
    } finally {
      bleBusy = false;
      applyBleBusy();
    }
  }

  async function chooseDsSource() {
    if (bleBusy) return;
    bleBusy = true;
    applyBleBusy();
    try {
      await T.putJSON('/api/ble/source', { source: 'ds18b20' });
      T.toast('Источник: DS18B20', 'ok');
      setTimeout(pollBle, 400);
    } catch (e) {
      T.toast('Не удалось вернуть DS18B20: ' + e.message, 'error');
    } finally {
      bleBusy = false;
      applyBleBusy();
    }
  }

  function openBleNameDialog(mac, currentName, trigger) {
    if (renameDialog) return;
    const back = document.createElement('div');
    back.className = 'modal-back';
    const box = document.createElement('div');
    box.className = 'modal';
    box.setAttribute('role', 'dialog');
    box.setAttribute('aria-modal', 'true');
    box.setAttribute('aria-label', 'Имя BLE-датчика');

    const h = document.createElement('h3');
    h.textContent = 'Имя датчика';
    const hint = document.createElement('p');
    hint.className = 'modal-hint';
    hint.textContent = 'MAC ' + mac + '. Имя хранится на устройстве и привязано к этому адресу.';

    const form = document.createElement('form');
    form.className = 'ble-form';
    form.noValidate = true;
    const label = document.createElement('label');
    label.className = 'label';
    label.setAttribute('for', 'bleNameInput');
    label.textContent = 'Имя';
    const input = document.createElement('input');
    input.type = 'text';
    input.id = 'bleNameInput';
    input.maxLength = 24;
    input.value = currentName;
    input.autocomplete = 'off';
    input.setAttribute('enterkeyhint', 'done');
    const err = document.createElement('div');
    err.className = 'ble-form-error';
    err.setAttribute('role', 'alert');
    const row = document.createElement('div');
    row.className = 'row';
    const save = document.createElement('button');
    save.className = 'btn primary';
    save.type = 'submit';
    save.textContent = 'Сохранить';
    const cancel = document.createElement('button');
    cancel.className = 'btn ghost';
    cancel.type = 'button';
    cancel.textContent = 'Отмена';
    row.append(save, cancel);
    form.append(label, input, err, row);
    box.append(h, hint, form);
    back.append(box);
    document.body.appendChild(back);

    let saving = false;
    const close = () => {
      document.removeEventListener('keydown', onKey);
      back.remove();
      renameDialog = null;
      if (trigger && trigger.focus) {
        try { trigger.focus(); } catch (e) { }
      }
    };
    const onKey = (ev) => {
      if (ev.key !== 'Escape' || saving) return;
      ev.preventDefault();
      close();
    };
    document.addEventListener('keydown', onKey);
    back.addEventListener('click', (ev) => {
      if (ev.target === back && !saving) close();
    });
    cancel.addEventListener('click', () => { if (!saving) close(); });
    form.addEventListener('submit', async (ev) => {
      ev.preventDefault();
      if (saving) return;
      const name = input.value.trim();
      if (!name) {
        err.textContent = 'Имя не может быть пустым';
        err.classList.add('bad');
        input.focus();
        return;
      }
      saving = true;
      save.disabled = true;
      cancel.disabled = true;
      input.readOnly = true;
      err.classList.remove('bad');
      err.textContent = 'Сохранение…';
      try {
        await T.putJSON('/api/ble/name', { mac, name });
        T.toast('Имя сохранено', 'ok');
        close();
        setTimeout(pollBle, 200);
      } catch (e) {
        err.textContent = 'Не удалось сохранить имя: ' + e.message;
        err.classList.add('bad');
        saving = false;
        save.disabled = false;
        cancel.disabled = false;
        input.readOnly = false;
        input.focus();
      }
    });

    renameDialog = { back, close };
    input.focus();
    input.select();
  }

  async function pollBle() {
    if (!root) return;
    if (blePolling) { blePollAgain = true; return; }
    blePolling = true;
    const gen = blePollGen;
    const myRoot = root;
    try {
      const d = await T.getJSON('/api/ble');
      if (gen !== blePollGen || root !== myRoot) return;
      const card = q('bleCard');
      if (!card) return;
      card.hidden = !d.supported;
      if (!d.supported) return;
      bleAvailable = d.bleAvailable !== false;

      const hint = q('bleHint');
      if (hint) {
        hint.hidden = bleAvailable || !(d.devices || []).length;
        if (!bleAvailable) {
          T.setText(hint, 'BLE-стек не инициализирован: источник остаётся DS18B20.');
        }
      }
      rebuildBleRows(d);
      (d.devices || []).forEach((x) => {
        const r = bleRows.get(x.mac);
        if (r) updateBleCard(r, x, d);
      });
      updateBleSummary(d);
      const dropped = Number(d.dropped) || 0;
      const dropRow = q('bleDropped');
      if (dropRow) {
        dropRow.hidden = dropped <= 0;
        if (dropped > 0) T.setText(q('bleDroppedCount'), dropped);
      }
      applyBleBusy();
    } catch (e) {
      // Карточка не критична для управления: сетевую ошибку не показываем,
      // следующий опрос через 5 с сам всё поправит.
    } finally {
      if (gen === blePollGen) {
        blePolling = false;
        if (blePollAgain && root) {
          blePollAgain = false;
          setTimeout(pollBle, 0);
        }
      }
    }
  }

  function mount(el) {
    root = el;
    root.innerHTML = `
      <section class="card span2">
        <h2>Датчики DS18B20</h2>
        <div class="grid2 sensor-grid">
          <div class="sensor" id="sensor0Box">
            <div class="sname">Датчик 1</div>
            <div class="sval" id="sensor0Temp">--.-- °C</div>
            <div class="srom" id="sensor0Rom">—</div>
            <span class="pill" id="sensor0State">unknown</span>
            <details class="ble-details">
              <summary>Подробно</summary>
              <div class="ble-detail-row"><span>Ром-адрес</span><b id="sensor0RomD">—</b></div>
              <div class="ble-detail-row"><span>Канал</span><b id="sensor0SlotD">—</b></div>
              <div class="ble-detail-row"><span>Отсутствует, ресканов</span><b id="sensor0AbsentD">—</b></div>
              <div class="ble-detail-row"><span>Ошибок чтения</span><b id="sensor0FailsD">—</b></div>
              <div class="ble-detail-row"><span>CRC</span><b id="sensor0CrcD">—</b></div>
              <div class="ble-detail-row"><span>Обрыв</span><b id="sensor0LossD">—</b></div>
            </details>
          </div>
          <div class="sensor" id="sensor1Box">
            <div class="sname">Датчик 2</div>
            <div class="sval" id="sensor1Temp">--.-- °C</div>
            <div class="srom" id="sensor1Rom">—</div>
            <span class="pill" id="sensor1State">unknown</span>
            <details class="ble-details">
              <summary>Подробно</summary>
              <div class="ble-detail-row"><span>Ром-адрес</span><b id="sensor1RomD">—</b></div>
              <div class="ble-detail-row"><span>Канал</span><b id="sensor1SlotD">—</b></div>
              <div class="ble-detail-row"><span>Отсутствует, ресканов</span><b id="sensor1AbsentD">—</b></div>
              <div class="ble-detail-row"><span>Ошибок чтения</span><b id="sensor1FailsD">—</b></div>
              <div class="ble-detail-row"><span>CRC</span><b id="sensor1CrcD">—</b></div>
              <div class="ble-detail-row"><span>Обрыв</span><b id="sensor1LossD">—</b></div>
            </details>
          </div>
        </div>
        <div class="row small" id="recoveryLine" hidden>
          Восстановление: <b id="recoverySamples">0</b> / 5 валидных измерений
        </div>
        <div class="row"><span class="pill warn" id="sensorDivergence" hidden></span></div>
        <div class="stat-row"><span class="k" id="sensorsAvgLabel">Средняя (регулятор)</span><span class="v" id="sensorsAvg">—</span></div>
        <div class="stat-row" id="sensorsDsRow" hidden><span class="k">Среднее DS18B20</span><span class="v" id="sensorsDsAvg">—</span></div>
      </section>

      <section class="card span2" id="bleCard" hidden>
        <div class="card-head">
          <h2>Датчики BLE (LYWSD03MMC)</h2>
          <span class="pill" id="bleCount">—</span>
        </div>
        <div class="ble-summary">
          <div class="ble-source">
            <span class="dot" id="bleSourceDot"></span>
            <span id="bleSourceText">Регулятор: —</span>
          </div>
          <button class="btn ghost" id="bleDsBtn" type="button" hidden>Вернуться на DS18B20</button>
        </div>
        <div class="row small" id="bleHint" hidden></div>
        <div class="ble-grid" id="bleDevices">
          <div class="ble-empty"><b>Сканирование…</b><span>Ищем датчики с прошивкой ATC.</span></div>
        </div>
        <div class="row small" id="bleDropped" hidden>Пропущено пакетов BLE: <b id="bleDroppedCount">0</b></div>
        <div class="row small">Датчик должен быть прошит ATC (pvvx/atc1441), рекламировать UUID 0x181A и не использовать LE Long Range. Имена хранятся на устройстве.</div>
      </section>

      <section class="card backup span2" id="backupCard" hidden>
        <h2>Sensor backup</h2>
        <div class="banner warn" style="margin:0 0 12px" id="backupBanner"></div>
        <div class="grid2">
          <div>
            <div class="label">Текущая фаза</div>
            <div class="value sm" id="backupPhase">—</div>
            <div class="sub" id="backupElapsed">прошло 00:00:00</div>
          </div>
          <div>
            <div class="label">Осталось</div>
            <div class="value sm" id="backupRemaining">—</div>
            <div class="sub" id="backupDuration">из 00:00:00</div>
          </div>
        </div>
        <div class="row small" id="backupReason">—</div>
        <div class="row small" id="backupCycles"></div>
      </section>`;

    if (T.state.last) live(T.state.last);
    timer = setInterval(() => { if (T.state.last) live(T.state.last); }, 10000);

    const dsBtn = q('bleDsBtn');
    if (dsBtn) dsBtn.addEventListener('click', chooseDsSource);
    blePollGen++;
    bleMacs = null;
    bleRows.clear();
    bleBusy = false;
    blePolling = false;
    blePollAgain = false;
    bleAvailable = true;
    pollBle();
    bleTimer = setInterval(pollBle, 5000);
  }

  function unmount() {
    clearInterval(timer); timer = null;
    clearInterval(bleTimer); bleTimer = null;
    if (renameDialog) renameDialog.close();
    blePollGen++;
    bleMacs = null;
    bleRows.clear();
    bleBusy = false;
    blePolling = false;
    blePollAgain = false;
    bleAvailable = true;
    root = null;
  }

  T.register('sensors', { mount, unmount, live });
})();

// ---- system.js ----
'use strict';
// Страница «Система» (UI 3.x): время, сеть, прошивка, OTA, диагностика,
// опасная зона. Данные: /api/status (часы/система/сеть) и /api/wifi (форма).
//
// AP-флаг берём ТОЛЬКО из /api/wifi: снимок /api/status сообщает
// apActive=false, когда STA подключён, хотя точка доступа при этом поднята
// (проверено на стенде 07.10.2026). Карта настройки сети видна, только когда
// страница открыта через точку доступа — иначе уйти из домашней сети в
// настройку было бы нечем.
(function () {
  const T = window.TH;
  let root = null;
  let wifiPollTimer = null;
  let wifiInfo = null;               // авторитетный источник AP-флага (/api/wifi)
  const q = (id) => root && root.querySelector('#' + id);

  // ------------------------------------------------------------------ время
  function renderClock(s) {
    const c = s.clock || {};
    const liveValid = s.clockLiveValid;
    const liveEpoch = s.clockLiveEpoch;
    const valid = (liveValid !== undefined) ? liveValid : c.valid;
    const epoch = (liveEpoch !== undefined) ? liveEpoch : c.epochUtc;
    T.state.clock.valid = !!valid;
    T.state.clock.epoch = valid ? (epoch || 0) : 0;
    if (c.utcOffsetMin !== undefined) T.state.clock.offsetMin = c.utcOffsetMin || 0;

    T.setText(q('clockNow'), T.state.clock.epoch ? T.dateTimeStr(T.state.clock.epoch) : '— время неизвестно —');
    T.setText(q('clockSrcName'), T.CLOCK_SOURCE_NAME[c.source] || (c.source || '—'));
    T.setText(q('clockLastNtp'), c.lastNtpSyncUtc ? T.dateTimeStr(c.lastNtpSyncUtc) : (c.source === 'sntp' ? 'сейчас' : 'не было'));

    let rtc = 'модуль не отвечает';
    if (c.rtcPresent) {
      if (c.rtcBadData) rtc = 'отвечает, но дата негодна';
      else if (c.rtcOscStopped) rtc = 'отвечает, осциллятор останавливался';
      else rtc = 'отвечает, время достоверно';
      if (c.rtcDriftValid) rtc += `, расхождение ${c.rtcDriftSeconds > 0 ? '+' : ''}${c.rtcDriftSeconds} с`;
      if (c.lastRtcCheckUtc) rtc += `, проверка ${T.timeStr(c.lastRtcCheckUtc)}`;
    }
    T.setText(q('clockRtc'), rtc);
    T.setText(q('clockOffset'), T.offsetStr(c.utcOffsetMin || 0));

    const warn = q('clockWarn');
    if (!c.valid) {
      let why = '';
      if (c.rtcBadData) why = 'RTC отвечает, но держит негодную дату';
      else if (!c.rtcPresent) why = 'модуль RTC DS3231 не отвечает';
      else if (c.source === 'none') why = 'нет ни RTC, ни сети';
      else why = 'источник времени недоступен';
      warn.hidden = false;
      T.setText(warn, `Время неизвестно (${why}). Отопление и регулирование работают, но `
        + `расписание не действует: вместо него применяется ручная уставка. Даты в журнале `
        + `циклов и на графике недоступны.`);
    } else warn.hidden = true;
  }

  // --------------------------------------------------------------- система
  function renderSystem(s) {
    const sy = s.system || {};
    const wf = s.wifi || {};
    const wg = wifiInfo || wf;   // AP-флаг — только /api/wifi (см. шапку файла)
    T.setText(q('firmware'), sy.firmware || '—');
    T.setText(q('uptime'), T.fmtUptime(sy.uptimeSeconds || 0));

    const heapBytes = s.liveHeapBytes !== undefined ? s.liveHeapBytes : sy.freeHeap;
    T.setText(q('heap'), heapBytes ? `${(heapBytes / 1024).toFixed(1)} КБ` : '—');
    T.setText(q('nvsInfo'), sy.nvsHealthy
      ? `${sy.nvsWrites} записей / ${sy.nvsErases} стираний`
      : 'NVS недоступна');
    T.setText(q('buildTime'), sy.buildTime || '—');

    // [UI 3.3.4] Ссылка .local — ТОЛЬКО при реально включённом mDNS:
    // mdnsUrl пуст при TH_MDNS_USE=0 (ESP8266), и строка не должна
    // рекламировать адрес, который не резолвится. Поле имени скрыто
    // по тому же признаку (wifiHostRow ниже).
    const mdns = (wf.mdns && wf.mdnsUrl) ? wf.mdns : '';
    T.setText(q('wifiNet'), wf.connected
      ? `${wf.ip || '—'}${mdns ? ` · http://${mdns}.local` : ''}`
      : '—');

    const apRow = q('apRow');
    if (apRow) {
      apRow.hidden = !wg.apActive;
      if (wg.apActive) T.setText(q('apInfo'), wg.apSsid + ' ' + String.fromCharCode(0x2192) + ' ' + wg.apIp);
    }
    const wc = q('wifiCard');
    if (wc) wc.hidden = !(wg.apActive && location.hostname === wg.apIp);

    const ns = q('netStatus'), nsText = q('netStatusText');
    if (wf.connected) {
      ns.dataset.state = 'ok';
      T.setText(nsText, `подключено к «${wf.ssid}», IP ${wf.ip}` + (wg.apActive ? ' (точка доступа также доступна)' : ''));
    } else if (wf.ssid) {
      ns.dataset.state = 'bad';
      T.setText(nsText, wf.wlStatus && wf.wlStatus !== 'IDLE' && wf.wlStatus !== 'подключено'
        ? `не подключено к «${wf.ssid}»: ${wf.wlStatus}` + (wf.fails ? `, попыток: ${wf.fails}` : '')
          + (wg.apActive ? ' · настройка доступна через точку доступа' : '')
        : `не подключено к «${wf.ssid}»` + (wg.apActive ? ' · настройка доступна через точку доступа' : ''));
    } else {
      ns.dataset.state = 'warn';
      T.setText(nsText, 'сеть не настроена');
    }

    // Диагностика датчиков: единственный источник — system.diagnostics.
    const sen = s.sensors || {};
    const ds = (s.system && s.system.diagnostics) || s.diagnostics || {};
    const hasSen = typeof sen.online0 === 'boolean';
    const healthy = hasSen ? [0, 1].filter((i) => sen['online' + i] && sen['valid' + i]).length : null;
    // lossEvents — СОБЫТИЯ потери канала (online -> lost), по одному на канал;
    // readGlitches — одиночные неудачные чтения, которые канал пережил.
    const crc = ds.crcErrors ?? 0, bus = ds.lossEvents ?? 0, resets = ds.powerOnResets ?? 0, stuck = ds.stuckTrips ?? 0;
    const glitch = ds.readGlitches ?? 0;
    const faults = crc + bus + resets + stuck;
    let diagText;
    if (!hasSen) diagText = 'нет данных';
    else {
      diagText = `Исправно ${healthy}`;
      if (faults > 0) {
        diagText += ` · CRC: ${crc} · обрыв: ${bus} · перезапуск: ${resets} · залипаний: ${stuck} (с перезагрузки)`;
      }
      if (glitch > 0) diagText += ` · сбоев чтения: ${glitch}`;
      if ((ds.stuckFalseAlarms ?? 0) > 0) diagText += ` · ложных тревог: ${ds.stuckFalseAlarms}`;
    }
    const diagEl = q('sensorDiag');
    T.setText(diagEl, diagText);
    diagEl.className = hasSen ? (healthy < 2 ? 'diag-bad' : '') : 'diag-none';
  }

  // ------------------------------------------------------------------ Wi-Fi
  async function loadWifiForm() {
    try {
      const w = await T.getJSON('/api/wifi');
      wifiInfo = w;                       // AP-флаг и mDNS — авторитетно отсюда
      if (w.ssid) q('ssid').value = w.ssid;
      q('wifiHost').value = w.mdns || 'thermostat';
      // При TH_MDNS_USE=0 /api/wifi отдаёт пустой mdnsUrl — поле скрывается.
      q('wifiHostRow').hidden = !w.mdnsUrl;
      T.setText(q('passHint'), w.hasPassword
        ? 'Пароль сохранён. Оставьте поле пустым, чтобы не менять его.'
        : 'Пароль не задан. Введите его или отметьте «сеть без пароля».');
      if (T.state.last) live(T.state.last);
    } catch (e) { }
  }

  function fillNetworks(list) {
    const box = q('ssidList');
    const best = new Map();
    for (const n of list) {
      const prev = best.get(n.ssid);
      if (!prev || n.rssi > prev.rssi) best.set(n.ssid, n);
    }
    const items = [...best.values()].sort((a, b) => b.rssi - a.rssi);
    // Эмодзи замка и уровни сигнала — ТОЛЬКО по кодам (String.fromCodePoint /
    // fromCharCode): буквальный символ в JS уже переживал перекодировку.
    box.innerHTML = items.map((n) => {
      const lock = n.secure ? String.fromCodePoint(0x1F512) : '';
      const bars = n.rssi > -60 ? String.fromCharCode(0x2582, 0x2584, 0x2586) : (n.rssi > -75 ? String.fromCharCode(0x2582, 0x2584) : String.fromCharCode(0x2582));
      return `<option value="${T.esc(n.ssid)}">${lock} ${bars} ${n.rssi} dBm, канал ${n.channel}</option>`;
    }).join('');
    wifiChannels = {};
    for (const n of items) wifiChannels[n.ssid] = n.channel;
    T.setText(q('scanState'), items.length
      ? `Найдено сетей: ${items.length}. Имя можно ввести и вручную.`
      : 'Сети не найдены (точка доступа может мешать скану). Введите имя сети вручную.');
  }

  let wifiChannels = {};
  // Скан неблокирующий на устройстве: GET /api/wifi/scan отвечает
  // {scanning:true}, пока чип перебирает каналы (на это время точка доступа
  // почти не отвечает — отдельные таймауты опроса нормальны).
  async function scanWifi() {
    const box = q('scanState');
    T.setText(box, 'Сканирование…');
    let lastErr = '';
    for (let attempt = 0; attempt < 20; attempt++) {
      try {
        const r = await T.getJSON('/api/wifi/scan');
        if (!r.scanning) {
          fillNetworks(r.networks || []);
          T.setText(box, r.error === 'scan failed'
            ? 'Скан не удался (чип не ответил) — укажите имя сети вручную'
            : (r.error ? 'Сеть не найдена: ' + r.error + ' (укажите имя вручную)' : 'Найдено: ' + (r.networks || []).length));
          return;
        }
        lastErr = '';
        T.setText(box, 'Сканирование…');
      } catch (e) {
        lastErr = e.message;
        T.setText(box, 'Сканирование… (ожидание, сеть временно недоступна)');
      }
      await new Promise((res) => setTimeout(res, 1500));
    }
    T.setText(box, 'Сканирование не завершилось' + (lastErr ? ': ' + lastErr : '') + ' — укажите имя сети вручную');
  }

  function stopWifiPoll() { if (wifiPollTimer) { clearInterval(wifiPollTimer); wifiPollTimer = null; } }
  function startWifiPoll() {
    stopWifiPoll();
    let waited = 0;
    const box = q('wifiSaveState');
    wifiPollTimer = setInterval(async () => {
      waited += 2000;
      try {
        const w = await T.getJSON('/api/wifi');
        if (w.connected) {
          stopWifiPoll();
          // Адрес берётся из ответа устройства, а не из константы: имя mDNS
          // задаётся пользователем на этой же странице (BUG-061).
          const mdnsUrl = w.mdns ? '<b>http://' + T.esc(w.mdns) + '.local</b> или ' : '';
          box.innerHTML = '<b class="ok">Подключено.</b> IP: ' + w.ip
            + '. Откройте ' + mdnsUrl + '<b>http://' + w.ip + '</b>.'
            + (w.apActive ? ' Точка доступа ' + w.apSsid + ' остаётся доступна.' : '');
          T.toast('Устройство подключилось к сети', 'ok');
          loadWifiForm();
          return;
        }
        T.setText(box, `Подключение к «${w.ssid}»… ${Math.round(waited / 1000)} с (${(w.state || '').toLowerCase()})`
          + ((w.fails > 0 && w.wlStatus && w.wlStatus !== 'IDLE' && w.wlStatus !== 'скан завершён')
              ? ` — последняя ошибка: ${w.wlStatus} (попыток: ${w.fails})` : ''));
      } catch (e) {
        if (waited > 20000) {
          stopWifiPoll();
          // Имя из поля формы: устройство уже ушло в домашнюю сеть, и фактическое
          // имя у него прочитать нельзя — но в поле лежит сохранённое.
          const host = q('wifiHost').value.trim() || 'thermostat';
          box.innerHTML = 'Устройство перестало отвечать по адресу точки доступа. Скорее всего, оно '
            + 'уже подключилось к роутеру: подключитесь к домашней сети и откройте '
            + '<b>http://' + T.esc(host) + '.local</b> или найдите IP в списке клиентов роутера.';
        }
      }
    }, 2000);
  }

  async function saveWifi() {
    const ssid = q('ssid').value.trim();
    const pass = q('wifiPass').value;
    const host = q('wifiHost').value.trim() || 'thermostat';
    const st = q('wifiSaveState');
    if (!ssid) {
      T.setText(st, 'Укажите имя сети (SSID). Если сеть открытая, нажмите «Сохранить» с пустым паролем.');
      return;
    }
    const body = { ssid, hostname: host };
    if (wifiChannels && wifiChannels[ssid]) body.staChannel = wifiChannels[ssid];
    if (pass) body.password = pass;
    else if (q('wifiOpen').checked) body.password = '';
    T.setText(st, 'Сохранение…');
    try {
      await T.putJSON('/api/settings', body);
      st.innerHTML = '<b>Сохранено.</b> Подключение к сети… Состояние — в строке статуса выше.';
      T.toast('Настройки сети сохранены, подключаемся…', 'ok');
      startWifiPoll();
    } catch (e) { T.setText(st, 'Ошибка сохранения: ' + e.message); }
  }

  async function changeWifi() {
    const st = q('changeWifiState');
    st.hidden = false;
    T.setText(st, 'Поднимаем точку доступа…');
    try {
      const r = await T.post('/api/ap/enable');
      if (!r.apActive) { T.setText(st, 'Не удалось поднять точку доступа. Смотрите журнал в Serial.'); return; }
      st.innerHTML = 'Подключитесь к сети <b>' + r.apSsid + '</b> и откройте <b>' + r.apIp + '</b> '
        + '(пароль: <b>' + r.apPassword + '</b>). Карточка «Сеть» появится там сама.';
      T.toast('Точка доступа поднята: ' + r.apSsid, 'ok');
    } catch (e) { T.setText(st, 'Ошибка: ' + e.message); }
  }

  function togglePassVisibility() {
    const inp = q('wifiPass'), btn = q('btnShowPass');
    const show = inp.type === 'password';
    inp.type = show ? 'text' : 'password';
    T.setText(btn, show ? 'Скрыть' : 'Показать');
    btn.setAttribute('aria-pressed', show ? 'true' : 'false');
    inp.focus();
    try { const n = inp.value.length; inp.setSelectionRange(n, n); } catch (e) { }
  }

  // -------------------------------------------------------------------- MQTT
  // Карточка «MQTT / Home Assistant». Пароль брокера НИКОГДА не показывается:
  // устройство отдаёт только признак hasPassword, поле всегда пустое и означает
  // «не менять». Статус опрашивается отдельно (/api/mqtt) — в /api/status полей
  // MQTT нет намеренно, чтобы не раздувать самый большой документ.
  let mqttInfo = null;
  let mqttPollTimer = null;
  // Свёрнутая карточка оставляет на виду только статус, «включить MQTT» и
  // «Сохранить»; выбор состояния зоны настроек живёт в localStorage.
  const MQTT_DETAILS_KEY = 'th.mqttDetails';

  function renderMqttStatus(m) {
    const el = q('mqttStatus'), txt = q('mqttStatusText');
    if (!el) return;
    const host = m.host ? `${m.host}:${m.port}` : '—';
    if (!m.enabled) {
      el.dataset.state = 'idle';
      T.setText(txt, 'MQTT выключен');
    } else if (m.connected) {
      el.dataset.state = 'ok';
      T.setText(txt, `подключено к ${host}`);
    } else {
      el.dataset.state = 'warn';
      T.setText(txt, `не подключено (${m.state || 'idle'}) — ${host}`);
    }
  }

  async function loadMqttForm() {
    try {
      const m = await T.getJSON('/api/mqtt');
      mqttInfo = m;
      // Устройство без MQTT в сборке (ESP8266, TH_MQTT_USE=0): карточку убираем
      // целиком — настраивать нечего, а «выключено» вводило бы в заблуждение.
      if (m.supported === false) {
        const card = q('mqttCard');
        if (card) card.remove();
        stopMqttPoll();
        return;
      }
      q('mqttEnabled').checked = !!m.enabled;
      q('mqttHost').value = m.host || '';
      q('mqttPort').value = m.port || 1883;
      q('mqttUser').value = m.user || '';
      q('mqttPrefix').value = m.prefix || 'homeassistant';
      q('mqttPass').value = '';
      T.setText(q('mqttPassHint'), m.hasPassword
        ? 'Пароль сохранён. Оставьте поле пустым, чтобы не менять его.'
        : 'Пароль не задан.');
      renderMqttStatus(m);
    } catch (e) { }
  }

  function stopMqttPoll() { if (mqttPollTimer) { clearInterval(mqttPollTimer); mqttPollTimer = null; } }
  function startMqttPoll() {
    stopMqttPoll();
    mqttPollTimer = setInterval(async () => {
      try { renderMqttStatus(await T.getJSON('/api/mqtt')); } catch (e) { }
    }, 10000);
  }

  function toggleMqttPass() {
    const inp = q('mqttPass'), btn = q('btnMqttShowPass');
    const show = inp.type === 'password';
    inp.type = show ? 'text' : 'password';
    T.setText(btn, show ? 'Скрыть' : 'Показать');
    btn.setAttribute('aria-pressed', show ? 'true' : 'false');
    inp.focus();
    try { const n = inp.value.length; inp.setSelectionRange(n, n); } catch (e) { }
  }

  function applyMqttDetails(open) {
    const btn = q('btnMqttDetails'), box = q('mqttDetails');
    if (!btn || !box) return;
    box.hidden = !open;
    btn.setAttribute('aria-expanded', open ? 'true' : 'false');
  }

  function toggleMqttDetails() {
    const open = q('btnMqttDetails').getAttribute('aria-expanded') !== 'true';
    applyMqttDetails(open);
    try { open ? localStorage.setItem(MQTT_DETAILS_KEY, '1') : localStorage.removeItem(MQTT_DETAILS_KEY); } catch (e) { }
  }

  async function saveMqtt() {
    const st = q('mqttSaveState');
    const body = {
      host: q('mqttHost').value.trim(),
      port: parseInt(q('mqttPort').value, 10) || 1883,
      user: q('mqttUser').value.trim(),
      prefix: q('mqttPrefix').value.trim() || 'homeassistant',
      enabled: q('mqttEnabled').checked,
    };
    const pass = q('mqttPass').value;
    if (pass) body.password = pass;   // пустое поле = пароль не меняем
    T.setText(st, 'Сохранение…');
    try {
      await T.putJSON('/api/mqtt', body);
      st.innerHTML = '<b>Сохранено.</b> Реквизиты применяются сразу; запись в Flash — через 5 с.';
      T.toast('Настройки MQTT сохранены', 'ok');
      q('mqttPass').value = '';
      setTimeout(loadMqttForm, 1500);
    } catch (e) { T.setText(st, 'Ошибка сохранения: ' + e.message); }
  }

  // ------------------------------------------------------------------- OTA
  async function openOta() {
    if (!T.getToken()) {
      const v = await T.askToken();
      if (!v) return;
      T.setToken(v);
    }
    try {
      const r = await fetch('/update', { headers: T.authHeaders(), cache: 'no-store' });
      if (!r.ok) throw new Error(`HTTP ${r.status}`);
      T.openHtmlModal('', await r.text());
    } catch (e) { T.toast('Ошибка: ' + e.message, 'error'); }
  }

  function live(s) {
    if (!root) return;
    renderClock(s);
    renderSystem(s);
  }

  function mount(el) {
    root = el;
    root.innerHTML = `
      <section class="card span2">
        <h2>Прошивка</h2>
        <div class="kv"><span>Прошивка</span><b id="firmware">—</b></div>
        <div class="kv"><span>Web UI</span><b id="uiVersion">—</b></div>
        <div class="kv"><span>Сборка прошивки</span><b id="buildTime">—</b></div>
        <div class="kv"><span>Uptime</span><b id="uptime">—</b></div>
        <div class="kv"><span>Свободная память</span><b id="heap">—</b></div>
        <div class="kv"><span>Записи в Flash</span><b id="nvsInfo">—</b></div>
      </section>

      <section class="card span2">
        <h2>Сеть Wi-Fi</h2>
        <div class="netstatus" id="netStatus" data-state="idle">
          <span class="dot"></span><span id="netStatusText">состояние неизвестно</span>
        </div>
        <div class="kv"><span>IP / mDNS</span><b id="wifiNet">—</b></div>
        <div class="kv" id="apRow" hidden><span>Резервная точка</span><b id="apInfo">—</b></div>

        <div id="wifiCard" hidden>
          <div class="banner warn">Настройка сети доступна через точку доступа.
            Подключитесь к сети устройства и откройте её адрес.</div>
          <div class="ctrl">
            <label for="ssid">Сеть (SSID)</label>
            <div class="ctrl-row">
              <input type="text" id="ssid" class="netinput" list="ssidList" autocomplete="off"
                     placeholder="выберите или введите имя сети">
              <datalist id="ssidList"></datalist>
              <button id="btnScan" class="btn sm" type="button">Сканировать</button>
            </div>
            <div class="row small" id="scanState"></div>
          </div>
          <div class="ctrl">
            <label for="wifiPass">Пароль сети</label>
            <div class="ctrl-row">
              <input type="password" id="wifiPass" class="netinput" autocomplete="off"
                     placeholder="оставьте пустым, чтобы не менять">
              <button id="btnShowPass" class="btn sm" type="button" aria-pressed="false">Показать</button>
            </div>
            <label class="check"><input type="checkbox" id="wifiOpen"> сеть без пароля (стирает сохранённый)</label>
            <div class="row small" id="passHint"></div>
          </div>
          <div class="ctrl" id="wifiHostRow" hidden>
            <label for="wifiHost">Имя устройства (mDNS)</label>
            <input type="text" id="wifiHost" class="netinput" autocomplete="off" placeholder="thermostat">
          </div>
          <div class="btnrow"><button id="btnWifiSave" class="btn primary">Сохранить и подключиться</button></div>
          <div class="row small" id="wifiSaveState">Настройки сети сохраняются в NVS. Устройство продолжит работать автономно, пока подключается.</div>
        </div>

        <div class="btnrow"><button id="btnChangeWifi" class="btn">Изменить сеть</button></div>
        <div class="row small" id="changeWifiState" hidden></div>
      </section>

      <section class="card span2" id="mqttCard">
        <h2>MQTT / Home Assistant</h2>
        <div class="netstatus" id="mqttStatus" data-state="idle">
          <span class="dot"></span><span id="mqttStatusText">выключено</span>
        </div>
        <div class="ctrl">
          <label class="check"><input type="checkbox" id="mqttEnabled"> включить MQTT</label>
        </div>
        <div class="btnrow">
          <button id="btnMqttDetails" class="btn sm" type="button"
                  aria-expanded="false" aria-controls="mqttDetails"
                  title="Показать или скрыть настройки брокера">Настройки брокера<span class="chev" aria-hidden="true">▸</span></button>
        </div>
        <div id="mqttDetails" hidden>
          <div class="ctrl">
            <label for="mqttHost">Брокер (адрес)</label>
            <div class="ctrl-row">
              <input type="text" id="mqttHost" class="netinput" autocomplete="off" placeholder="192.168.1.10">
              <input type="number" id="mqttPort" class="netinput" min="1" max="65535" placeholder="1883">
            </div>
          </div>
          <div class="ctrl">
            <label for="mqttUser">Пользователь</label>
            <input type="text" id="mqttUser" class="netinput" autocomplete="off"
                   placeholder="оставьте пустым, если не нужно">
          </div>
          <div class="ctrl">
            <label for="mqttPass">Пароль брокера</label>
            <div class="ctrl-row">
              <input type="password" id="mqttPass" class="netinput" autocomplete="off"
                     placeholder="оставьте пустым, чтобы не менять">
              <button id="btnMqttShowPass" class="btn sm" type="button" aria-pressed="false">Показать</button>
            </div>
            <div class="row small" id="mqttPassHint"></div>
          </div>
          <div class="ctrl">
            <label for="mqttPrefix">Префикс discovery</label>
            <input type="text" id="mqttPrefix" class="netinput" autocomplete="off" placeholder="homeassistant">
          </div>
        </div>
        <div class="btnrow"><button id="btnMqttSave" class="btn primary">Сохранить</button></div>
        <div class="row small" id="mqttSaveState">MQTT выключен по умолчанию. Пароль
          не отдаётся браузеру: поле всегда пустое. Только локальный брокер, без TLS.</div>
      </section>

      <section class="card span2">
        <h2>Время</h2>
        <div class="value sm" id="clockNow">—</div>
        <div class="kv"><span>Источник времени</span><b id="clockSrcName">—</b></div>
        <div class="kv"><span>Последняя синхронизация NTP</span><b id="clockLastNtp">—</b></div>
        <div class="kv"><span>RTC DS3231</span><b id="clockRtc">—</b></div>
        <div class="kv"><span>Смещение относительно UTC</span><b id="clockOffset">—</b></div>
        <div class="banner warn" id="clockWarn" hidden></div>
      </section>

      <section class="card span2">
        <h2>Диагностика</h2>
        <div class="kv"><span>Датчики</span><b id="sensorDiag">—</b></div>
      </section>

      <section class="card span2">
        <h2>Обновление и сервис</h2>
        <div class="btnrow">
          <button id="btnUpdate" class="btn" type="button">Обновить прошивку (OTA)</button>
          <button id="btnExport" class="btn">Скачать данные (JSON)</button>
        </div>
        <div class="row small">Выгрузка содержит настройки, датчики, историю циклов и счётчики
          износа Flash. При прошивке реле принудительно выключается; после установки устройство
          перезагрузится и вернётся к работе само.</div>
      </section>

      <section class="card danger span2">
        <h2>Опасная зона</h2>
        <div class="btnrow">
          <button id="btnReboot" class="btn warn">Перезагрузить ESP</button>
          <button id="btnFactory" class="btn bad">Заводские настройки</button>
        </div>
        <div class="row small">Reboot и factory reset выполняются ядром в следующем проходе цикла, а не обработчиком HTTP.</div>
      </section>`;

    T.setText(q('uiVersion'), 'v' + T.UI_VERSION);

    q('btnScan').addEventListener('click', scanWifi);
    q('btnWifiSave').addEventListener('click', saveWifi);
    q('btnShowPass').addEventListener('click', togglePassVisibility);
    q('btnChangeWifi').addEventListener('click', changeWifi);
    q('btnMqttSave').addEventListener('click', saveMqtt);
    q('btnMqttShowPass').addEventListener('click', toggleMqttPass);
    q('btnMqttDetails').addEventListener('click', toggleMqttDetails);
    let mqttDetailsOpen = false;
    try { mqttDetailsOpen = localStorage.getItem(MQTT_DETAILS_KEY) === '1'; } catch (e) { }
    applyMqttDetails(mqttDetailsOpen);
    q('btnUpdate').addEventListener('click', openOta);
    q('btnReboot').addEventListener('click', reboot);
    q('btnFactory').addEventListener('click', factory);
    q('btnExport').addEventListener('click', () => {
      const a = document.createElement('a');
      a.href = '/api/export'; a.download = 'thermostat-export.json';
      document.body.appendChild(a); a.click(); document.body.removeChild(a);
      T.toast('Выгрузка началась');
    });

    if (T.state.last) live(T.state.last);
    loadWifiForm();
    loadMqttForm();
    startMqttPoll();
  }

  async function reboot() {
    const ok = await T.askConfirm({
      title: 'Перезагрузить ESP?',
      text: 'Нагрев продолжится по логике прошивки сразу после загрузки; страница отстанет секунд на 20.',
      okText: 'Перезагрузить',
    });
    if (!ok) return;
    try { await T.post('/api/reboot'); T.toast('Перезагрузка…', 'warn'); }
    catch (e) { T.toast('Ошибка: ' + e.message, 'error'); }
  }
  async function factory() {
    const ok = await T.askConfirm({
      title: 'Заводские настройки?',
      text: 'Будут стёрты ВСЕ настройки, адреса датчиков и история циклов. Действие необратимо.',
      okText: 'Сбросить всё',
    });
    if (!ok) return;
    const sure = await T.askConfirm({
      title: 'Точно сбросить?',
      text: 'Восстановить настройки после сброса будет нельзя.',
      okText: 'Да, сбросить',
    });
    if (!sure) return;
    try { await T.post('/api/factory-reset'); T.toast('Сброс выполнен, ожидается перезагрузка…', 'warn'); }
    catch (e) { T.toast('Ошибка: ' + e.message, 'error'); }
  }

  function unmount() { stopWifiPoll(); stopMqttPoll(); root = null; }

  T.register('system', { mount, unmount, live });
})();
